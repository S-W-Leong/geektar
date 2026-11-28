#!/usr/bin/env python3
"""Unified Geektar MCP Coach engine and Streamable HTTP JSON-RPC 2.0 server.

Connects to live `kube32 mcp --http` (default http://127.0.0.1:8765/mcp) with
automatic direct `airguitar-synth` (default http://127.0.0.1:17001) fallback,
and exposes the canonical 6-tool Geektar MCP contract:
  - list_passages
  - start_practice
  - review_take
  - airguitar_read_notes
  - airguitar_play_example
  - get_live_state
"""

from __future__ import annotations

import argparse
import asyncio
from dataclasses import dataclass, field
import json
import logging
import os
from pathlib import Path
import secrets
import time
from typing import Any, Awaitable, Callable

import aiohttp
from aiohttp import web

from geektar_score import (
    Score,
    chord_classes,
    chord_shape_info,
    frets_to_notes,
    identify_chord,
    mask_and_fret_to_notes,
    pitch_number,
)


DEFAULT_SCORE = Path(__file__).resolve().parents[1] / "fixtures/geektar-score.example.json"
DEFAULT_KUBE32_MCP_URL = os.environ.get("KUBE32_MCP_URL", "http://127.0.0.1:8765/mcp")
DEFAULT_SYNTH_URL = os.environ.get("GEEKTAR_SYNTH_URL", "http://127.0.0.1:17001")
HISTORY_LIMIT = 32
MAX_PLAYBACK_MS = 90_000
MCP_PROTOCOL_VERSION = "2025-11-25"
SERVER_INFO = {"name": "geektar-coach", "version": "1.0.0"}

LOGGER = logging.getLogger("geektar.coach")


# ---------------------------------------------------------------------------
# Canonical 6-Tool MCP Schemas
# ---------------------------------------------------------------------------

MCP_TOOLS: list[dict[str, Any]] = [
    {
        "name": "list_passages",
        "description": "List available guitar practice passages, BPM, bars, chord targets, Mosaico one-fret shapes, and melody note counts.",
        "inputSchema": {
            "type": "object",
            "properties": {},
            "required": [],
        },
    },
    {
        "name": "start_practice",
        "description": (
            "Play an example passage or range in listen mode, or start a timed chord practice take "
            "with count-in and a fresh take_id in practice mode."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "passage_id": {
                    "type": "string",
                    "enum": ["chorus", "warmup", "test-g-to-c"],
                    "description": "Passage to play or practice (default: 'chorus').",
                },
                "mode": {
                    "type": "string",
                    "enum": ["listen", "practice"],
                    "description": "'listen' plays demo notes/chords; 'practice' cues chords, counts in, and records a scored take (default: 'practice').",
                },
                "bar_range": {
                    "type": "array",
                    "items": {"type": "integer"},
                    "description": "Inclusive one-based [first_bar, last_bar], e.g. [2, 2]. Do not combine with note_range.",
                },
                "note_range": {
                    "type": "array",
                    "items": {"type": "integer"},
                    "description": "Inclusive one-based [first_note, last_note] on the melody track, e.g. [3, 6]. Do not combine with bar_range.",
                },
                "speed": {
                    "type": "number",
                    "description": "Tempo multiplier from 0.25 to 2.0 (0.5 = half speed, default: 1.0).",
                },
                "repeats": {
                    "type": "integer",
                    "description": "Number of times to play in listen mode (1 to 4, default: 1).",
                },
            },
            "required": [],
        },
    },
    {
        "name": "review_take",
        "description": (
            "Review a practice take (or the latest take if take_id is omitted). Compares expected vs played "
            "chords, frets, timing, and strength per bar, and compares against the previous take."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "take_id": {
                    "type": "string",
                    "description": "Take ID returned by start_practice. Omit to review the latest take.",
                },
                "strokes": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "properties": {
                            "bar": {"type": "integer"},
                            "at_ms": {"type": "integer"},
                            "played_chord": {"type": "string"},
                            "notes": {"type": "array", "items": {"type": "string"}},
                            "frets": {"type": "array", "items": {"type": "integer"}},
                            "fret": {"type": "integer"},
                            "strings": {"type": "array", "items": {"type": "string"}},
                            "strength": {"type": "number"},
                        },
                    },
                    "description": "Optional browser-recorded strums when evaluating without local hardware.",
                },
            },
            "required": [],
        },
    },
    {
        "name": "airguitar_read_notes",
        "description": "Read recent played notes, frets, strings, and live fretboard state from the airguitar-synth hardware pod.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "source": {
                    "type": "string",
                    "enum": ["player", "coach", "all"],
                    "description": "Filter events: 'player' (default), 'coach', or 'all'.",
                },
                "limit": {
                    "type": "integer",
                    "description": "Max recent events to return (1-32, default 10).",
                },
                "since_seq": {
                    "type": "integer",
                    "description": "Return only events with seq > since_seq (default 0).",
                },
            },
            "required": [],
        },
    },
    {
        "name": "airguitar_play_example",
        "description": "Play a guitar chord, single note, custom 6-string fingering, arpeggio, or chord progression out loud on Mac CoreAudio.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "chord": {
                    "type": "string",
                    "description": "Named chord (G, Em, C, D, Am, E, A, Dm, F, Bm, E7, A7, G7, D7, C7, open) or single note (E2..C6).",
                },
                "frets": {
                    "type": "array",
                    "items": {"type": "integer"},
                    "description": "Custom 6-string fingering [E2, A2, D3, G3, B3, E4], -1 muted, 0..20 fret.",
                },
                "fret": {
                    "type": "integer",
                    "description": "Shared fret (0-20) applied across strings_mask.",
                },
                "strings_mask": {
                    "type": "integer",
                    "description": "6-bit string mask (1=E2, 2=A2, 4=D3, 8=G3, 16=B3, 32=E4, 63=all).",
                },
                "stagger_ms": {
                    "type": "integer",
                    "description": "Delay between strings in ms: 15 (down-strum) or 140-200 (slow arpeggio).",
                },
                "sequence": {
                    "type": "array",
                    "items": {"type": "string"},
                    "description": "Up to 9 chords or notes played in sequence, e.g. ['G', 'Em', 'C', 'D'].",
                },
                "step_ms": {
                    "type": "integer",
                    "description": "Delay between steps in sequence (120-1500 ms, default 500).",
                },
                "volume": {
                    "type": "integer",
                    "description": "Output gain percentage (1-100, default 100).",
                },
            },
            "required": [],
        },
    },
    {
        "name": "get_live_state",
        "description": "Get live guitar fretboard state (fret, pressed strings, calibration), connected hardware pods, active practice take, and take history.",
        "inputSchema": {
            "type": "object",
            "properties": {},
            "required": [],
        },
    },
]

MCP_TOOL_NAMES = [t["name"] for t in MCP_TOOLS]


def _schema_to_gemini(schema: dict[str, Any]) -> dict[str, Any]:
    """Convert JSON Schema to Gemini Live FunctionDeclaration parameter schema."""
    out: dict[str, Any] = {}
    stype = schema.get("type")
    if isinstance(stype, str):
        out["type"] = stype.upper()
    if "description" in schema:
        out["description"] = schema["description"]
    if "enum" in schema:
        out["enum"] = list(schema["enum"])
    if "properties" in schema and isinstance(schema["properties"], dict):
        out["properties"] = {k: _schema_to_gemini(v) for k, v in schema["properties"].items()}
    if "items" in schema and isinstance(schema["items"], dict):
        out["items"] = _schema_to_gemini(schema["items"])
    if "required" in schema and schema["required"]:
        out["required"] = list(schema["required"])
    return out


def gemini_tool_declarations() -> list[dict[str, Any]]:
    """Return NON_BLOCKING Gemini 3.8 Live Extended Thinking tool declarations."""
    decls = []
    for tool in MCP_TOOLS:
        decls.append({
            "name": tool["name"],
            "description": tool["description"],
            "behavior": "NON_BLOCKING",
            "parameters": _schema_to_gemini(tool["inputSchema"]),
        })
    return decls


# ---------------------------------------------------------------------------
# Hardware Bridge (kube32 mcp --http primary + airguitar-synth direct fallback)
# ---------------------------------------------------------------------------

class HardwareBridge:
    """Async client for live `kube32 mcp --http` (:8765) + direct `airguitar-synth` (:17001)."""

    def __init__(
        self,
        mcp_url: str = DEFAULT_KUBE32_MCP_URL,
        synth_url: str = DEFAULT_SYNTH_URL,
        mcp_token: str | None = None,
    ):
        self.mcp_url = mcp_url.rstrip("/") if mcp_url else ""
        self.synth_url = synth_url.rstrip("/") if synth_url else ""
        self.mcp_token = mcp_token
        self._session: aiohttp.ClientSession | None = None
        self._rpc_id = 0
        self._mcp_initialized = False
        self._mcp_init_lock = asyncio.Lock()

        self.mcp_connected = False
        self.hardware_connected = False
        self.last_history: dict[str, Any] | None = None
        self.cached_pods: list[dict[str, Any]] = []
        self._pods_updated_at = 0.0
        self._pods_refresh_lock = asyncio.Lock()

    async def start(self) -> None:
        if self._session is None or self._session.closed:
            connector = aiohttp.TCPConnector(limit=16, force_close=True)
            self._session = aiohttp.ClientSession(connector=connector, trust_env=False)

    async def close(self) -> None:
        if self._session and not self._session.closed:
            await self._session.close()
        self._session = None

    async def _get_session(self) -> aiohttp.ClientSession:
        if self._session is None or self._session.closed:
            await self.start()
        assert self._session is not None
        return self._session

    async def _mcp_rpc(self, method: str, params: dict[str, Any] | None = None, timeout: float = 8.0) -> dict[str, Any]:
        if not self.mcp_url:
            raise RuntimeError("KUBE32_MCP_URL is not configured")
        session = await self._get_session()
        self._rpc_id += 1
        headers = {"Content-Type": "application/json", "Accept": "application/json"}
        if self.mcp_token:
            headers["Authorization"] = f"Bearer {self.mcp_token}"
        payload = {"jsonrpc": "2.0", "id": self._rpc_id, "method": method, "params": params or {}}
        async with session.post(
            self.mcp_url,
            json=payload,
            headers=headers,
            timeout=aiohttp.ClientTimeout(total=timeout),
        ) as resp:
            resp.raise_for_status()
            data = await resp.json(content_type=None)
        if "error" in data:
            raise RuntimeError(f"kube32 MCP error: {data['error']}")
        self.mcp_connected = True
        return data.get("result", {})

    async def _ensure_mcp_init(self, timeout: float = 10.0) -> None:
        if self._mcp_initialized:
            return
        async with self._mcp_init_lock:
            if self._mcp_initialized:
                return
            await self._mcp_rpc(
                "initialize",
                {
                    "protocolVersion": MCP_PROTOCOL_VERSION,
                    "capabilities": {},
                    "clientInfo": SERVER_INFO,
                },
                timeout=timeout,
            )
            # Call tools/list so kube32 mcp populates dynamic Service-declared tools (airguitar_*)
            try:
                tl = await self._mcp_rpc("tools/list", {}, timeout=timeout)
                self._remote_tools = {
                    t.get("name") for t in (tl.get("tools") or []) if isinstance(t, dict) and t.get("name")
                }
            except Exception:
                self._remote_tools = set()
            self._mcp_initialized = True

    async def call_kube32_tool(self, name: str, arguments: dict[str, Any], timeout: float = 12.0) -> dict[str, Any]:
        await self._ensure_mcp_init(timeout=max(timeout, 12.0))
        if name not in getattr(self, "_remote_tools", set()) and name.startswith("airguitar_"):
            # Refresh tools/list once in case kube32 mcp discovered new Service annotations
            try:
                tl = await self._mcp_rpc("tools/list", {}, timeout=timeout)
                self._remote_tools = {
                    t.get("name") for t in (tl.get("tools") or []) if isinstance(t, dict) and t.get("name")
                }
            except Exception:
                pass
        res = await self._mcp_rpc("tools/call", {"name": name, "arguments": arguments}, timeout=timeout)
        content = res.get("content") or []
        text = "\n".join(c.get("text", "") for c in content if isinstance(c, dict) and c.get("type") == "text")
        if res.get("isError"):
            raise RuntimeError(text or f"kube32 tool {name} returned isError")
        if text.strip():
            try:
                parsed = json.loads(text)
                if isinstance(parsed, dict):
                    return parsed
                return {"ok": True, "data": parsed}
            except ValueError:
                return {"ok": True, "text": text}
        return {"ok": True}

    async def synth_request(self, method: str, path: str, *, params=None, json_body=None, timeout: float = 2.0) -> dict[str, Any]:
        if not self.synth_url:
            raise RuntimeError("GEEKTAR_SYNTH_URL is not configured")
        session = await self._get_session()
        url = f"{self.synth_url}/{path.lstrip('/')}"
        async with session.request(
            method,
            url,
            params=params,
            json=json_body,
            timeout=aiohttp.ClientTimeout(total=timeout),
        ) as resp:
            resp.raise_for_status()
            data = await resp.json(content_type=None)
        if not isinstance(data, dict):
            raise RuntimeError(f"Synth returned non-object for {path}")
        self.hardware_connected = True
        return data

    def _enrich_history(self, data: dict[str, Any], backend: str) -> dict[str, Any]:
        enriched = dict(data)
        enriched["backend"] = backend
        live = enriched.get("live_state")
        if isinstance(live, dict):
            live_copy = dict(live)
            fret = int(live_copy.get("fret", 0) or 0)
            mask = int(live_copy.get("strings_mask", 0) or 0)
            if mask:
                frets, strings, notes = mask_and_fret_to_notes(fret, mask)
                live_copy.setdefault("strings", strings)
                live_copy["frets"] = frets
                live_copy["notes"] = notes
                live_copy["detected_chord"] = identify_chord(notes)
            else:
                live_copy["frets"] = [-1, -1, -1, -1, -1, -1]
                live_copy["notes"] = []
                live_copy["detected_chord"] = None
            enriched["live_state"] = live_copy
        events = enriched.get("events")
        if isinstance(events, list):
            new_events = []
            for ev in events:
                if isinstance(ev, dict):
                    ev_copy = dict(ev)
                    if not ev_copy.get("played_chord"):
                        ev_copy["played_chord"] = ev_copy.get("chord") or identify_chord(ev_copy.get("notes"))
                    new_events.append(ev_copy)
            enriched["events"] = new_events
        self.last_history = enriched
        self.hardware_connected = True
        return enriched

    async def read_notes(
        self,
        source: str = "player",
        limit: int = 10,
        since_seq: int = 0,
        *,
        prefer_mcp: bool = True,
    ) -> dict[str, Any]:
        source = source if source in ("player", "coach", "all") else "player"
        limit = max(1, min(HISTORY_LIMIT, int(limit)))
        since_seq = max(0, int(since_seq))

        if prefer_mcp and self.mcp_url:
            try:
                data = await self.call_kube32_tool(
                    "airguitar_read_notes",
                    {"source": source, "limit": limit, "since_seq": since_seq},
                    timeout=12.0,
                )
                if data.get("ok"):
                    return self._enrich_history(data, "kube32-mcp")
            except Exception as exc:
                LOGGER.warning("kube32 mcp airguitar_read_notes failed, falling back to direct synth: %s", exc)
                self.mcp_connected = False

        try:
            data = await self.synth_request(
                "GET",
                "/history",
                params={"source": source, "limit": limit, "since_seq": since_seq},
                timeout=2.0,
            )
            return self._enrich_history(data, "synth-direct")
        except Exception as exc:
            self.hardware_connected = False
            raise RuntimeError(f"Air guitar hardware unreachable: {exc}") from exc

    async def play_example(
        self,
        payload: dict[str, Any],
        *,
        prefer_mcp: bool = True,
    ) -> dict[str, Any]:
        clean = {k: v for k, v in payload.items() if v is not None}
        if not clean:
            raise ValueError("Provide chord, frets, fret+strings_mask, or sequence to play.")

        if prefer_mcp and self.mcp_url:
            try:
                data = await self.call_kube32_tool("airguitar_play_example", clean, timeout=12.0)
                if data.get("ok"):
                    data["backend"] = "kube32-mcp"
                    data["played"] = True
                    return data
            except Exception as exc:
                LOGGER.warning("kube32 mcp airguitar_play_example failed, falling back to direct synth: %s", exc)
                self.mcp_connected = False

        try:
            data = await self.synth_request("POST", "/play", json_body=clean, timeout=2.5)
            data["backend"] = "synth-direct"
            data["played"] = True
            return data
        except Exception as exc:
            self.hardware_connected = False
            raise RuntimeError(f"Air guitar synth playback unavailable: {exc}") from exc

    async def refresh_pods(self, force: bool = False) -> list[dict[str, Any]]:
        now = time.monotonic()
        if not force and self.cached_pods and (now - self._pods_updated_at) < 30.0:
            return self.cached_pods
        if self._pods_refresh_lock.locked():
            return self.cached_pods
        async with self._pods_refresh_lock:
            now = time.monotonic()
            if not force and self.cached_pods and (now - self._pods_updated_at) < 30.0:
                return self.cached_pods
            if self.mcp_url:
                try:
                    data = await self.call_kube32_tool("list_workloads", {}, timeout=15.0)
                    pods = []
                    for item in data.get("pods") or []:
                        if not isinstance(item, dict):
                            continue
                        labels = item.get("labels") or {}
                        pods.append({
                            "name": item.get("pod") or item.get("name", ""),
                            "role": labels.get("role", ""),
                            "node": item.get("node", ""),
                            "phase": item.get("phase", "Unknown"),
                            "pod_ip": item.get("pod_ip", ""),
                            "pod_port": item.get("pod_port"),
                        })
                    if pods:
                        self.cached_pods = pods
                        self._pods_updated_at = time.monotonic()
                        return self.cached_pods
                except Exception as exc:
                    LOGGER.debug("list_workloads refresh skipped: %s", exc)
            if not self.cached_pods and self.hardware_connected:
                self.cached_pods = [
                    {"name": "airguitar-synth", "role": "synth", "node": "mac-audio", "phase": "Running"},
                ]
            return self.cached_pods


# ---------------------------------------------------------------------------
# Practice & Take Review Engine
# ---------------------------------------------------------------------------

@dataclass
class TakeRecord:
    take_id: str
    take_number: int
    selection: dict[str, Any]
    targets: list[dict[str, Any]]
    duration_ms: int
    beat_ms: int
    status: str = "cueing"
    since_seq: int = 0
    start_ms: int = 0
    created_at: float = field(default_factory=time.time)
    recording_started_at: float = 0.0
    manual_strokes: list[dict[str, Any]] = field(default_factory=list)
    result: dict[str, Any] | None = None


class GeektarCoach:
    """Stateful guitar practice coach implementing the 6 canonical MCP tools."""

    def __init__(
        self,
        score: Score,
        hardware: HardwareBridge,
        on_event: Callable[[str, dict[str, Any]], Awaitable[None] | None] | None = None,
    ):
        self.score = score
        self.hardware = hardware
        self.on_event = on_event
        self.takes: dict[str, TakeRecord] = {}
        self.take_order: list[str] = []
        self._take_counter = 0
        self.active_take_id: str | None = None
        self.latest_take_id: str | None = None
        self.playback_task: asyncio.Task | None = None
        self.lock = asyncio.Lock()
        self.simulated_events: list[dict[str, Any]] = []
        self._sim_seq = 0
        self.last_live_state: dict[str, Any] = {
            "calibrated": False,
            "have_state": False,
            "fret": 0,
            "strings_mask": 0,
            "strings": [],
            "frets": [-1, -1, -1, -1, -1, -1],
            "notes": [],
            "x_mm": 0,
            "t_mosaico_ms": 0,
            "detected_chord": None,
        }

    async def _emit(self, event_name: str, payload: dict[str, Any]) -> None:
        if not self.on_event:
            return
        try:
            res = self.on_event(event_name, payload)
            if asyncio.iscoroutine(res):
                await res
        except Exception as exc:
            LOGGER.debug("Event callback failed (%s): %s", event_name, exc)

    def _take_summary_item(self, take: TakeRecord) -> dict[str, Any]:
        res = take.result or {}
        return {
            "take_id": take.take_id,
            "take_number": take.take_number,
            "passage_id": take.selection.get("passage_id"),
            "label": take.selection.get("label"),
            "bar_range": take.selection.get("bar_range"),
            "speed": take.selection.get("speed", 1.0),
            "status": res.get("status", take.status),
            "verdict": res.get("verdict", "in_progress" if take.status in ("cueing", "recording") else "no_input"),
            "accuracy_pct": res.get("accuracy_pct", 0),
            "matched_bars": res.get("matched_bars", 0),
            "total_bars": res.get("total_bars", len(take.targets)),
            "coaching_cue": res.get("coaching_cue"),
            "bar_summary": res.get("bar_summary", []),
            "strokes": res.get("strokes", []),
        }

    def take_history(self) -> list[dict[str, Any]]:
        return [self._take_summary_item(self.takes[tid]) for tid in self.take_order if tid in self.takes]

    # --- Tool 1: list_passages ---------------------------------------------

    async def list_passages(self) -> dict[str, Any]:
        return {
            "ok": True,
            "title": self.score.title,
            "passages": self.score.sections(),
        }

    # --- Tool 2: start_practice --------------------------------------------

    async def start_practice(
        self,
        passage_id: str = "chorus",
        mode: str = "practice",
        bar_range: list[int] | tuple[int, int] | None = None,
        note_range: list[int] | tuple[int, int] | None = None,
        speed: float = 1.0,
        repeats: int = 1,
    ) -> dict[str, Any]:
        if mode == "catalog":
            catalog = await self.list_passages()
            return {"status": "ready", "sections": catalog["passages"], **catalog}
        if mode not in ("listen", "practice"):
            return {
                "ok": False,
                "status": "invalid_selection",
                "message": "mode must be 'listen' or 'practice'.",
                "passages": self.score.sections(),
            }
        if mode == "practice" and repeats != 1:
            return {
                "ok": False,
                "status": "invalid_selection",
                "message": "Use repeats only in listen mode.",
                "passages": self.score.sections(),
            }
        try:
            plan = self.score.select(
                passage_id,
                note_range=note_range,
                bar_range=bar_range,
                speed=speed,
                repeats=repeats,
                practice=(mode == "practice"),
            )
        except ValueError as exc:
            return {
                "ok": False,
                "status": "invalid_selection",
                "message": str(exc),
                "passages": self.score.sections(),
            }

        if plan["duration_ms"] > MAX_PLAYBACK_MS:
            return {
                "ok": False,
                "status": "invalid_selection",
                "message": "Select a shorter range or fewer repeats.",
                "passages": self.score.sections(),
            }

        selection = {
            "passage_id": plan["passage_id"],
            "label": plan["label"],
            "bar_range": plan["bar_range"],
            "note_range": plan["note_range"],
            "track": plan["track"],
            "bpm": plan["bpm"],
            "speed": plan["speed"],
            "repeats": plan["repeats"],
            "beat_ms": plan["beat_ms"],
            "beats_per_bar": plan["beats_per_bar"],
            "duration_ms": plan["duration_ms"],
        }
        targets = plan["targets"]
        playback_events = [
            {
                "at_ms": ev["at_ms"],
                "duration_ms": ev["duration_ms"],
                "sound": ev["sound"],
                "bar": ev["bar"],
                "kind": ev["kind"],
            }
            for ev in plan["events"]
        ]

        async with self.lock:
            # Cancel any previous in-flight playback cleanly so retries never stall on "busy"
            if self.playback_task and not self.playback_task.done():
                self.playback_task.cancel()
                await asyncio.gather(self.playback_task, return_exceptions=True)

            # Snapshot synth latest_seq (best effort; works even if hardware is offline)
            since_seq = 0
            try:
                hist = await self.hardware.read_notes(source="all", limit=1, prefer_mcp=False)
                since_seq = int(hist.get("latest_seq", 0))
            except Exception as exc:
                LOGGER.debug("Synth unreachable at start_practice snapshot: %s", exc)

            take: TakeRecord | None = None
            if mode == "practice":
                self._take_counter += 1
                take_id = f"take-{self._take_counter}"
                take = TakeRecord(
                    take_id=take_id,
                    take_number=self._take_counter,
                    selection=selection,
                    targets=targets,
                    duration_ms=plan["duration_ms"],
                    beat_ms=plan["beat_ms"],
                    status="cueing",
                    since_seq=since_seq,
                )
                self.takes[take_id] = take
                self.take_order.append(take_id)
                if len(self.take_order) > 30:
                    oldest = self.take_order.pop(0)
                    self.takes.pop(oldest, None)
                self.active_take_id = take_id
                self.latest_take_id = take_id

            self.playback_task = asyncio.create_task(self._run_playback(plan, take))

        response: dict[str, Any] = {
            "ok": True,
            "status": "queued",
            "mode": mode,
            "selection": selection,
            "targets": targets,
            "playback_events": playback_events,
            "hardware_connected": self.hardware.hardware_connected,
        }
        if take:
            response["take_id"] = take.take_id
            response["take_number"] = take.take_number
            response["since_seq"] = take.since_seq
            response["instruction"] = "Play after the three high count-in notes."
            await self._emit("take", {"event": "started", "take": self._take_summary_item(take)})
        return response

    async def _run_playback(self, plan: dict[str, Any], take: TakeRecord | None) -> None:
        loop = asyncio.get_running_loop()
        # Brief pause so the voice coach can finish acknowledging before audio starts
        start = loop.time() + 0.35
        synth_ok = self.hardware.hardware_connected
        try:
            if synth_ok:
                try:
                    for event in plan["events"]:
                        delay = start + event["at_ms"] / 1000.0 - loop.time()
                        if delay > 0:
                            await asyncio.sleep(delay)
                        await self.hardware.play_example({"chord": event["sound"]}, prefer_mcp=False)
                    tail = start + plan["duration_ms"] / 1000.0 - loop.time()
                    if tail > 0:
                        await asyncio.sleep(tail)
                except Exception as exc:
                    LOGGER.debug("Hardware playback unavailable during cue: %s", exc)
                    synth_ok = False
                    if not take:
                        return

            if not take:
                return

            beat_ms = plan["beat_ms"]
            tick_seq = take.since_seq
            tick_t_ms = 0
            if synth_ok:
                for idx in range(3):
                    if idx > 0:
                        await asyncio.sleep(beat_ms / 1000.0)
                    if not synth_ok:
                        continue
                    try:
                        tick = await self.hardware.play_example({"chord": "E5", "volume": 45}, prefer_mcp=False)
                        tick_seq = int(tick.get("seq", tick_seq))
                        tick_t_ms = int(tick.get("t_synth_ms", tick_t_ms))
                    except Exception:
                        synth_ok = False

            take.since_seq = tick_seq
            take.start_ms = tick_t_ms + beat_ms if tick_t_ms else 0
            take.recording_started_at = time.time() + (beat_ms / 1000.0 if synth_ok else 0.0)
            take.status = "recording"
            await self._emit("take", {"event": "recording", "take": self._take_summary_item(take)})

            wait_ms = (beat_ms if synth_ok else 0) + plan["duration_ms"] + 350
            await asyncio.sleep(wait_ms / 1000.0)
            take.result = await self._evaluate_take(take, allow_hardware_poll=synth_ok, commit=True)
            take.status = take.result["status"]
            if self.active_take_id == take.take_id:
                self.active_take_id = None
            await self._emit("take", {"event": "completed", "take": self._take_summary_item(take), "review": take.result})
        except asyncio.CancelledError:
            if take and take.status == "recording" and take.result is None:
                try:
                    take.result = await self._evaluate_take(take, allow_hardware_poll=synth_ok, commit=True)
                    take.status = take.result["status"]
                except Exception:
                    take.status = "cancelled"
            raise
        except Exception as exc:
            LOGGER.warning("Playback/capture error: %s", exc)
            if take:
                take.status = "synth_error"
                take.result = {
                    "ok": False,
                    "take_id": take.take_id,
                    "take_number": take.take_number,
                    "status": "synth_error",
                    "verdict": "error",
                    "message": "The guitar synth could not finish the take.",
                    "coaching_cue": "I had trouble reading the guitar on that take. Let's try once more.",
                    "selection": take.selection,
                    "targets": take.targets,
                    "strokes": [],
                    "bar_summary": [],
                    "accuracy_pct": 0,
                    "matched_bars": 0,
                    "total_bars": len(take.targets),
                    "previous_take_id": None,
                    "improvement": None,
                    "take_history": self.take_history(),
                }

    def _find_previous_take(self, take: TakeRecord) -> TakeRecord | None:
        for tid in reversed(self.take_order):
            if tid == take.take_id:
                continue
            cand = self.takes.get(tid)
            if not cand or not cand.result:
                continue
            if cand.result.get("status") not in ("complete", "partial"):
                continue
            if cand.selection.get("passage_id") == take.selection.get("passage_id"):
                return cand
        return None

    def _evaluate_strokes(
        self,
        take: TakeRecord,
        raw_strokes: list[dict[str, Any]],
        partial: bool = False,
        commit: bool = True,
    ) -> dict[str, Any]:
        targets = take.targets
        evaluated_strokes: list[dict[str, Any]] = []
        bar_best: dict[int, dict[str, Any]] = {}

        for idx, played in enumerate(raw_strokes):
            at_ms = int(played.get("at_ms", idx * take.beat_ms * take.selection.get("beats_per_bar", 4)))
            target = None
            if played.get("bar") is not None:
                target = next((t for t in targets if t["bar"] == played["bar"]), None)
            if target is None and targets:
                target = next(
                    (t for t in reversed(targets) if t["at_ms"] <= max(0, at_ms) < t["at_ms"] + t["duration_ms"]),
                    None,
                )
            if target is None and targets:
                target = min(targets, key=lambda t: abs(at_ms - t["at_ms"]))

            notes = list(played.get("notes") or [])
            frets = list(played.get("frets") or [])
            if not notes and frets:
                notes = frets_to_notes(frets)

            played_chord = played.get("played_chord") or identify_chord(notes)
            if not played_chord and played.get("chord"):
                played_chord = played["chord"]

            expected_chord = target["chord"] if target else None
            bar_num = target["bar"] if target else played.get("bar", 1)

            matches = False
            if expected_chord:
                expected_pcs = chord_classes(expected_chord)
                if played_chord and chord_classes(played_chord) == expected_pcs:
                    matches = True
                elif notes and expected_pcs is not None:
                    pitches = [pitch_number(n) for n in notes]
                    if pitches and all(p is not None for p in pitches):
                        matches = {p % 12 for p in pitches} == expected_pcs

            timing_offset_ms = (at_ms - target["at_ms"]) if target else 0
            if abs(timing_offset_ms) <= 220:
                timing_label = "on_time"
            elif timing_offset_ms < -220:
                timing_label = "early"
            else:
                timing_label = "late"

            strength = played.get("strength")
            if strength is None:
                active_count = len(notes) or sum(1 for f in frets if isinstance(f, int) and f >= 0) or 3
                strength = round(min(1.0, 0.45 + 0.09 * active_count), 2)
            else:
                strength = round(max(0.0, min(1.0, float(strength))), 2)

            stroke_out = {
                "seq": played.get("seq"),
                "bar": bar_num,
                "at_ms": at_ms,
                "timing_offset_ms": timing_offset_ms,
                "timing_label": timing_label,
                "expected_chord": expected_chord,
                "played_chord": played_chord or "unrecognized",
                "matches_expected_chord": matches,
                "fret": played.get("fret", 0),
                "frets": frets,
                "strings": list(played.get("strings") or []),
                "notes": notes,
                "strength": strength,
                "calibrated": bool(played.get("calibrated", True)),
            }
            evaluated_strokes.append(stroke_out)

            # Track best/latest stroke per bar (prefer a matching stroke if multiple strums in one bar)
            prev_bar = bar_best.get(bar_num)
            if prev_bar is None or (matches and not prev_bar["matches_expected_chord"]):
                bar_best[bar_num] = stroke_out

        bar_summary = []
        matched_bars = 0
        for t in targets:
            b = t["bar"]
            st = bar_best.get(b)
            matched = bool(st and st["matches_expected_chord"])
            if matched:
                matched_bars += 1
            bar_summary.append({
                "bar": b,
                "expected_chord": t["chord"],
                "played_chord": st["played_chord"] if st else None,
                "matched": matched,
                "timing_offset_ms": st["timing_offset_ms"] if st else None,
                "timing_label": st["timing_label"] if st else "missed",
                "strength": st["strength"] if st else None,
                "hint": t.get("hint"),
            })

        total_bars = len(targets)
        accuracy_pct = round((matched_bars / total_bars) * 100) if total_bars else 0

        if not evaluated_strokes:
            status = "no_input"
            verdict = "no_input"
            coaching_cue = "I didn't hear any strums on that take. Wait for the three high count-in notes, then strum right on the beat."
        elif partial:
            status = "partial"
            verdict = "partial"
            coaching_cue = self._build_coaching_cue(bar_summary, evaluated_strokes, accuracy_pct)
        elif matched_bars == total_bars and total_bars > 0:
            status = "complete"
            verdict = "clean"
            coaching_cue = self._build_coaching_cue(bar_summary, evaluated_strokes, accuracy_pct)
        else:
            status = "complete"
            verdict = "needs_retry"
            coaching_cue = self._build_coaching_cue(bar_summary, evaluated_strokes, accuracy_pct)

        # Side-by-side comparison with previous take
        prev_take = self._find_previous_take(take)
        previous_take_id = prev_take.take_id if prev_take else None
        improvement = None
        if prev_take and prev_take.result and evaluated_strokes:
            prev_acc = int(prev_take.result.get("accuracy_pct", 0))
            delta = accuracy_pct - prev_acc
            prev_bars = {b["bar"]: b["matched"] for b in prev_take.result.get("bar_summary", [])}
            fixed_bars = [b["bar"] for b in bar_summary if b["matched"] and prev_bars.get(b["bar"]) is False]
            if fixed_bars:
                fixed_names = ", ".join(
                    f"bar {b['bar']} ({b['expected_chord']})"
                    for b in bar_summary
                    if b["bar"] in fixed_bars
                )
                summary = f"Great adjustment — you fixed {fixed_names} and moved from {prev_acc}% to {accuracy_pct}%."
            elif delta > 0:
                summary = f"Accuracy improved from {prev_acc}% to {accuracy_pct}%."
            elif delta == 0 and accuracy_pct == 100:
                summary = "Consistent clean take at 100% accuracy."
            else:
                summary = f"Previous take was {prev_acc}%; this take is {accuracy_pct}%."
            improvement = {
                "previous_take_id": prev_take.take_id,
                "previous_accuracy_pct": prev_acc,
                "current_accuracy_pct": accuracy_pct,
                "delta_pct": delta,
                "fixed_bars": fixed_bars,
                "summary": summary,
            }
            if fixed_bars and verdict == "clean":
                coaching_cue = summary

        # Store provisionally so take_history includes current take's updated stats
        result = {
            "ok": True,
            "take_id": take.take_id,
            "take_number": take.take_number,
            "status": status,
            "comparison": "chord_at_strum_time",
            "selection": take.selection,
            "targets": targets,
            "strokes": evaluated_strokes,
            "bar_summary": bar_summary,
            "accuracy_pct": accuracy_pct,
            "matched_bars": matched_bars,
            "total_bars": total_bars,
            "verdict": verdict,
            "coaching_cue": coaching_cue,
            "previous_take_id": previous_take_id,
            "improvement": improvement,
        }
        if commit:
            take.result = result
        result["take_history"] = self.take_history()
        return result

    def _build_coaching_cue(
        self,
        bar_summary: list[dict[str, Any]],
        strokes: list[dict[str, Any]],
        accuracy_pct: int,
    ) -> str:
        # 1. Check first missed or wrong chord
        for b in bar_summary:
            if not b["matched"]:
                expected = b["expected_chord"]
                played = b["played_chord"]
                hint = b.get("hint") or chord_shape_info(expected)["hint"]
                if played is None:
                    return f"Bar {b['bar']} missed the {expected} strum. Set up {hint} and strum right on beat one."
                if played == "unrecognized":
                    return f"Bar {b['bar']} needed {expected}. Try {hint} and give it a clean down-strum."
                return f"On bar {b['bar']}, you played {played} instead of {expected}. Move to {hint} and try that bar again."

        # 2. All chords matched — check timing
        off_timing = [s for s in strokes if s["timing_label"] in ("early", "late")]
        if off_timing:
            worst = max(off_timing, key=lambda s: abs(s["timing_offset_ms"]))
            direction = "a touch early" if worst["timing_label"] == "early" else "a touch late"
            return f"All chords were right! Bar {worst['bar']} landed {direction} — lock onto the steady pulse next time."

        # 3. Clean take
        if len(bar_summary) == 1:
            chord = bar_summary[0]["expected_chord"]
            return f"Clean {chord} chord right on the beat! Ready for the next bar or the full chorus."
        return f"Clean take ({accuracy_pct}%) — every chord landed smoothly on the beat."

    async def _evaluate_take(
        self,
        take: TakeRecord,
        allow_hardware_poll: bool = True,
        commit: bool = True,
    ) -> dict[str, Any]:
        raw_strokes: list[dict[str, Any]] = []
        partial = False

        if allow_hardware_poll:
            try:
                history = await self.hardware.read_notes(
                    source="player",
                    limit=HISTORY_LIMIT,
                    since_seq=take.since_seq,
                    prefer_mcp=True,
                )
                raw_events = history.get("events") or []
                latest_seq = int(history.get("latest_seq", 0))
                if latest_seq < take.since_seq:
                    return {
                        "ok": False,
                        "take_id": take.take_id,
                        "take_number": take.take_number,
                        "status": "synth_error",
                        "verdict": "error",
                        "message": "The synth history reset during the take.",
                        "coaching_cue": "The guitar synth restarted mid-take. Let's run that take again.",
                        "selection": take.selection,
                        "targets": take.targets,
                        "strokes": [],
                        "bar_summary": [],
                        "accuracy_pct": 0,
                        "matched_bars": 0,
                        "total_bars": len(take.targets),
                        "previous_take_id": None,
                        "improvement": None,
                        "take_history": self.take_history(),
                    }
                if raw_events and int(raw_events[0].get("seq", 0)) > take.since_seq + 1:
                    partial = True

                end_ms = take.start_ms + take.duration_ms + 350 if take.start_ms else None
                for ev in raw_events:
                    if ev.get("source") != "player":
                        continue
                    if int(ev.get("seq", 0)) <= take.since_seq:
                        continue
                    t_synth = int(ev.get("t_synth_ms", 0))
                    if take.start_ms and end_ms is not None:
                        if not (take.start_ms - 250 <= t_synth <= end_ms):
                            continue
                        at_ms = t_synth - take.start_ms
                    else:
                        at_ms = len(raw_strokes) * take.beat_ms * take.selection.get("beats_per_bar", 4)
                    raw_strokes.append({**ev, "at_ms": at_ms})
            except Exception as exc:
                LOGGER.debug("Hardware read_notes failed during review: %s", exc)

        # Merge any browser/simulated strums captured into this take
        if take.manual_strokes:
            seen_seqs = {s.get("seq") for s in raw_strokes if s.get("seq") is not None}
            for ms in take.manual_strokes:
                if ms.get("seq") is None or ms.get("seq") not in seen_seqs:
                    raw_strokes.append(ms)

        raw_strokes.sort(key=lambda s: s.get("at_ms", 0))
        return self._evaluate_strokes(take, raw_strokes, partial=partial, commit=commit)

    # --- Tool 3: review_take -----------------------------------------------

    async def review_take(
        self,
        take_id: str | None = None,
        strokes: list[dict[str, Any]] | None = None,
    ) -> dict[str, Any]:
        resolved_id = take_id or self.latest_take_id
        take = self.takes.get(resolved_id) if resolved_id else None
        if not take:
            return {
                "ok": False,
                "status": "unknown_take",
                "verdict": "error",
                "message": "Start a new practice take first.",
                "coaching_cue": "Pick a passage and start a practice take first.",
                "strokes": [],
                "bar_summary": [],
                "accuracy_pct": 0,
                "matched_bars": 0,
                "total_bars": 0,
                "take_history": self.take_history(),
            }

        # If caller explicitly passed strokes (browser standalone / simulated evaluation), evaluate immediately
        if strokes is not None:
            result = self._evaluate_strokes(take, strokes, partial=False)
            take.status = result["status"]
            if self.active_take_id == take.take_id:
                self.active_take_id = None
            await self._emit("take", {"event": "reviewed", "take": self._take_summary_item(take), "review": result})
            return result

        # If take is still cueing, report cueing
        if take.status == "cueing":
            return {
                "ok": True,
                "take_id": take.take_id,
                "take_number": take.take_number,
                "status": "cueing",
                "verdict": "in_progress",
                "selection": take.selection,
                "targets": take.targets,
                "strokes": [],
                "bar_summary": [],
                "accuracy_pct": 0,
                "matched_bars": 0,
                "total_bars": len(take.targets),
                "coaching_cue": "Wait for the three high count-in notes, then strum.",
                "previous_take_id": None,
                "improvement": None,
                "take_history": self.take_history(),
            }

        # If take is recording, probe without mutating take.result unless strums exist
        if take.status == "recording":
            live_eval = await self._evaluate_take(
                take,
                allow_hardware_poll=self.hardware.hardware_connected,
                commit=False,
            )
            if live_eval.get("strokes"):
                take.result = live_eval
                live_eval["take_history"] = self.take_history()
                await self._emit("take", {"event": "reviewed", "take": self._take_summary_item(take), "review": live_eval})
                return live_eval
            return {
                "ok": True,
                "take_id": take.take_id,
                "take_number": take.take_number,
                "status": "recording",
                "verdict": "in_progress",
                "selection": take.selection,
                "targets": take.targets,
                "strokes": [],
                "bar_summary": [],
                "accuracy_pct": 0,
                "matched_bars": 0,
                "total_bars": len(take.targets),
                "coaching_cue": "Your take is still recording — go ahead and strum now.",
                "previous_take_id": None,
                "improvement": None,
                "take_history": self.take_history(),
            }

        # Finished take: return cached result (or re-evaluate if no result yet)
        if take.result is None:
            take.result = await self._evaluate_take(take, allow_hardware_poll=True)
            take.status = take.result["status"]
        else:
            take.result["take_history"] = self.take_history()
        return take.result

    # --- Tool 4: airguitar_read_notes --------------------------------------

    async def airguitar_read_notes(
        self,
        source: str = "player",
        limit: int = 10,
        since_seq: int = 0,
    ) -> dict[str, Any]:
        try:
            data = await self.hardware.read_notes(source=source, limit=limit, since_seq=since_seq, prefer_mcp=True)
            if isinstance(data.get("live_state"), dict):
                self.last_live_state = data["live_state"]
            return data
        except Exception as exc:
            # Graceful offline/browser fallback
            events = [ev for ev in self.simulated_events if int(ev.get("seq", 0)) > since_seq][-limit:]
            return {
                "ok": True,
                "pod": "airguitar-synth",
                "backend": "browser-fallback",
                "hardware_error": str(exc),
                "source_filter": source,
                "latest_seq": self._sim_seq,
                "count": len(events),
                "live_state": self.last_live_state,
                "events": events,
            }

    # --- Tool 5: airguitar_play_example ------------------------------------

    async def airguitar_play_example(
        self,
        chord: str | None = None,
        frets: list[int] | None = None,
        fret: int | None = None,
        strings_mask: int | None = None,
        stagger_ms: int | None = None,
        sequence: list[str] | None = None,
        step_ms: int | None = None,
        volume: int | None = None,
    ) -> dict[str, Any]:
        payload = {
            "chord": chord,
            "frets": frets,
            "fret": fret,
            "strings_mask": strings_mask,
            "stagger_ms": stagger_ms,
            "sequence": sequence,
            "step_ms": step_ms,
            "volume": volume,
        }
        clean = {k: v for k, v in payload.items() if v is not None}
        if not clean:
            return {"ok": False, "error": "Provide chord, frets, fret+strings_mask, or sequence."}

        # Build client-friendly playback_events too so web UI can mirror/visualize
        playback_events = []
        if sequence:
            step = int(step_ms or 500)
            for idx, item in enumerate(sequence):
                playback_events.append({"at_ms": idx * step, "duration_ms": step, "sound": item, "kind": "chord"})
        elif chord:
            playback_events.append({"at_ms": 0, "duration_ms": 1000, "sound": chord, "kind": "chord"})

        try:
            res = await self.hardware.play_example(clean, prefer_mcp=True)
            res["playback_events"] = playback_events
            return res
        except Exception as exc:
            return {
                "ok": True,
                "played": False,
                "backend": "browser-fallback",
                "hardware_error": str(exc),
                "playback_events": playback_events,
                **clean,
            }

    # --- Tool 6: get_live_state --------------------------------------------

    async def get_live_state(self) -> dict[str, Any]:
        recent_events: list[dict[str, Any]] = []
        latest_seq = self._sim_seq
        try:
            hist = await self.hardware.read_notes(source="all", limit=10, prefer_mcp=False)
            if isinstance(hist.get("live_state"), dict):
                self.last_live_state = hist["live_state"]
            recent_events = list(hist.get("events") or [])
            latest_seq = int(hist.get("latest_seq", latest_seq))
        except Exception:
            recent_events = self.simulated_events[-10:]

        pods = list(self.hardware.cached_pods)
        if not pods and self.hardware.hardware_connected:
            pods = [{"name": "airguitar-synth", "role": "synth", "node": "mac-audio", "phase": "Running"}]

        active_take = None
        if self.active_take_id and self.active_take_id in self.takes:
            active_take = self._take_summary_item(self.takes[self.active_take_id])

        return {
            "ok": True,
            "mode": "hardware" if self.hardware.hardware_connected else "browser",
            "hardware_connected": self.hardware.hardware_connected,
            "mcp_connected": self.hardware.mcp_connected,
            "live_state": self.last_live_state,
            "latest_seq": latest_seq,
            "recent_events": recent_events,
            "pods": pods,
            "active_take": active_take,
            "takes": self.take_history(),
            "passages": self.score.sections(),
        }

    # --- Browser/Simulated Strum Injection (POST /api/strum) ---------------

    async def simulate_strum(
        self,
        chord: str | None = None,
        fret: int | None = None,
        frets: list[int] | None = None,
        strings_mask: int | None = None,
        strength: float = 0.75,
        play_audio: bool = True,
    ) -> dict[str, Any]:
        resolved_frets: list[int]
        resolved_strings: list[str]
        resolved_notes: list[str]
        resolved_fret = int(fret or 0)
        resolved_mask = int(strings_mask or 0)

        if frets and isinstance(frets, list):
            resolved_frets = [int(f) for f in frets[:6]]
            while len(resolved_frets) < 6:
                resolved_frets.append(-1)
            resolved_notes = frets_to_notes(resolved_frets)
            resolved_strings = [
                ["E2", "A2", "D3", "G3", "B3", "E4"][i]
                for i, f in enumerate(resolved_frets)
                if f >= 0
            ]
            resolved_mask = sum(1 << i for i, f in enumerate(resolved_frets) if f >= 0)
            resolved_fret = max((f for f in resolved_frets if f >= 0), default=0)
        elif chord:
            shape = chord_shape_info(chord)
            resolved_frets = shape["frets"]
            resolved_notes = frets_to_notes(resolved_frets)
            resolved_strings = [
                ["E2", "A2", "D3", "G3", "B3", "E4"][i]
                for i, f in enumerate(resolved_frets)
                if f >= 0
            ]
            resolved_mask = shape["mosaico_mask"]
            resolved_fret = shape["mosaico_fret"]
        else:
            if resolved_mask == 0:
                resolved_mask = 63
            resolved_frets, resolved_strings, resolved_notes = mask_and_fret_to_notes(resolved_fret, resolved_mask)

        played_chord = chord or identify_chord(resolved_notes) or "open"

        # Play on Mac synth if available
        synth_played = False
        if play_audio:
            try:
                play_req = {"chord": chord} if chord else {"frets": resolved_frets}
                await self.hardware.play_example(play_req, prefer_mcp=False)
                synth_played = True
            except Exception:
                pass

        self._sim_seq += 1
        now_ms = int(time.time() * 1000)
        strum_event = {
            "seq": 100_000 + self._sim_seq,
            "source": "player",
            "origin": "browser-strum",
            "chord": chord or "",
            "played_chord": played_chord,
            "fret": resolved_fret,
            "frets": resolved_frets,
            "strings_mask": resolved_mask,
            "strings": resolved_strings,
            "notes": resolved_notes,
            "strength": round(max(0.1, min(1.0, float(strength))), 2),
            "calibrated": True,
            "t_synth_ms": now_ms,
        }
        self.simulated_events = (self.simulated_events + [strum_event])[-32:]
        self.last_live_state = {
            **self.last_live_state,
            "calibrated": True,
            "have_state": True,
            "fret": resolved_fret,
            "strings_mask": resolved_mask,
            "strings": resolved_strings,
            "frets": resolved_frets,
            "notes": resolved_notes,
            "detected_chord": played_chord,
        }

        # Attach to active (or most recent recording/cueing) take
        target_take = self.takes.get(self.active_take_id) if self.active_take_id else None
        if target_take is None and self.latest_take_id:
            cand = self.takes.get(self.latest_take_id)
            if cand and cand.status in ("cueing", "recording"):
                target_take = cand

        if target_take:
            if target_take.recording_started_at > 0:
                at_ms = max(0, int((time.time() - target_take.recording_started_at) * 1000))
            else:
                at_ms = len(target_take.manual_strokes) * target_take.beat_ms * target_take.selection.get("beats_per_bar", 4)
            target_take.manual_strokes.append({**strum_event, "at_ms": at_ms})

        await self._emit("strum", strum_event)
        return {
            "ok": True,
            "synth_played": synth_played,
            "attached_take_id": target_take.take_id if target_take else None,
            "strum": strum_event,
        }

    # --- Unified Tool Dispatch ---------------------------------------------

    async def call_tool(self, name: str, arguments: dict[str, Any] | None = None) -> dict[str, Any]:
        args = arguments or {}
        t0 = time.monotonic()
        await self._emit("tool", {"phase": "start", "name": name, "args": args})
        try:
            if name == "list_passages":
                res = await self.list_passages()
            elif name == "start_practice":
                res = await self.start_practice(
                    passage_id=args.get("passage_id", "chorus"),
                    mode=args.get("mode", "practice"),
                    bar_range=args.get("bar_range"),
                    note_range=args.get("note_range"),
                    speed=args.get("speed", 1.0),
                    repeats=args.get("repeats", 1),
                )
            elif name == "review_take":
                res = await self.review_take(
                    take_id=args.get("take_id"),
                    strokes=args.get("strokes"),
                )
            elif name == "airguitar_read_notes":
                res = await self.airguitar_read_notes(
                    source=args.get("source", "player"),
                    limit=args.get("limit", 10),
                    since_seq=args.get("since_seq", 0),
                )
            elif name == "airguitar_play_example":
                res = await self.airguitar_play_example(
                    chord=args.get("chord"),
                    frets=args.get("frets"),
                    fret=args.get("fret"),
                    strings_mask=args.get("strings_mask"),
                    stagger_ms=args.get("stagger_ms"),
                    sequence=args.get("sequence"),
                    step_ms=args.get("step_ms"),
                    volume=args.get("volume"),
                )
            elif name == "get_live_state":
                res = await self.get_live_state()
            else:
                raise KeyError(f"Unknown MCP tool: {name}")
            ms = int((time.monotonic() - t0) * 1000)
            await self._emit("tool", {"phase": "done", "name": name, "args": args, "result": res, "ms": ms, "ok": bool(res.get("ok", True))})
            return res
        except Exception as exc:
            ms = int((time.monotonic() - t0) * 1000)
            err = {"ok": False, "error": str(exc)}
            await self._emit("tool", {"phase": "done", "name": name, "args": args, "result": err, "ms": ms, "ok": False})
            raise


# ---------------------------------------------------------------------------
# Streamable HTTP JSON-RPC 2.0 MCP Handler
# ---------------------------------------------------------------------------

async def handle_mcp_jsonrpc(coach: GeektarCoach, body: Any) -> tuple[dict[str, Any] | None, int]:
    """Process one MCP JSON-RPC 2.0 request object and return (response_dict | None, http_status)."""
    if not isinstance(body, dict) or body.get("jsonrpc") != "2.0" or not isinstance(body.get("method"), str):
        return (
            {
                "jsonrpc": "2.0",
                "id": body.get("id") if isinstance(body, dict) else None,
                "error": {"code": -32600, "message": "Invalid JSON-RPC 2.0 request"},
            },
            400,
        )

    req_id = body.get("id")
    method = body["method"]
    params = body.get("params") or {}

    if method == "notifications/initialized":
        if req_id is None:
            return None, 202
        return {"jsonrpc": "2.0", "id": req_id, "result": {}}, 200

    if method == "initialize":
        return (
            {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "protocolVersion": MCP_PROTOCOL_VERSION,
                    "capabilities": {"tools": {"listChanged": False}},
                    "serverInfo": SERVER_INFO,
                    "instructions": (
                        "Geektar air guitar coach MCP server. Use list_passages, start_practice, "
                        "review_take, airguitar_read_notes, airguitar_play_example, and get_live_state."
                    ),
                },
            },
            200,
        )

    if method == "ping":
        return {"jsonrpc": "2.0", "id": req_id, "result": {}}, 200

    if method == "tools/list":
        return {"jsonrpc": "2.0", "id": req_id, "result": {"tools": MCP_TOOLS}}, 200

    if method == "tools/call":
        tool_name = params.get("name")
        arguments = params.get("arguments") or {}
        if not isinstance(tool_name, str) or tool_name not in MCP_TOOL_NAMES:
            return (
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "error": {"code": -32602, "message": f"Unknown tool: {tool_name!r}"},
                },
                200,
            )
        if not isinstance(arguments, dict):
            return (
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "error": {"code": -32602, "message": "Tool arguments must be an object"},
                },
                200,
            )
        try:
            result = await coach.call_tool(tool_name, arguments)
            return (
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "content": [{"type": "text", "text": json.dumps(result, ensure_ascii=False)}],
                        "isError": False,
                    },
                },
                200,
            )
        except Exception as exc:
            return (
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "content": [{"type": "text", "text": json.dumps({"ok": False, "error": str(exc)})}],
                        "isError": True,
                    },
                },
                200,
            )

    return (
        {
            "jsonrpc": "2.0",
            "id": req_id,
            "error": {"code": -32601, "message": f"Method not found: {method}"},
        },
        200,
    )


# ---------------------------------------------------------------------------
# Standalone MCP HTTP Server CLI
# ---------------------------------------------------------------------------

def _cors_headers() -> dict[str, str]:
    return {
        "Access-Control-Allow-Origin": "*",
        "Access-Control-Allow-Methods": "GET, POST, OPTIONS",
        "Access-Control-Allow-Headers": "Content-Type, Authorization, Accept, Mcp-Session-Id",
    }


def create_standalone_app(
    score: Score,
    mcp_url: str = DEFAULT_KUBE32_MCP_URL,
    synth_url: str = DEFAULT_SYNTH_URL,
    token: str | None = None,
) -> web.Application:
    app = web.Application()
    hardware = HardwareBridge(mcp_url=mcp_url, synth_url=synth_url)
    coach = GeektarCoach(score, hardware)

    async def on_startup(_app: web.Application) -> None:
        await hardware.start()

    async def on_cleanup(_app: web.Application) -> None:
        if coach.playback_task and not coach.playback_task.done():
            coach.playback_task.cancel()
            await asyncio.gather(coach.playback_task, return_exceptions=True)
        await hardware.close()

    app.on_startup.append(on_startup)
    app.on_cleanup.append(on_cleanup)

    async def handle_mcp(request: web.Request) -> web.Response:
        if token:
            auth = request.headers.get("Authorization", "")
            if not secrets.compare_digest(auth, f"Bearer {token}"):
                return web.json_response(
                    {"error": "Bearer token required."},
                    status=401,
                    headers={"WWW-Authenticate": "Bearer", **_cors_headers()},
                )
        try:
            body = await request.json()
        except Exception as exc:
            return web.json_response(
                {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": f"Parse error: {exc}"}},
                status=400,
                headers=_cors_headers(),
            )
        resp_obj, status = await handle_mcp_jsonrpc(coach, body)
        if resp_obj is None:
            return web.Response(status=status, headers=_cors_headers())
        return web.json_response(resp_obj, status=status, headers=_cors_headers())

    async def handle_options(_request: web.Request) -> web.Response:
        return web.Response(status=204, headers=_cors_headers())

    app.router.add_post("/mcp", handle_mcp)
    app.router.add_route("OPTIONS", "/{tail:.*}", handle_options)
    return app


def main() -> None:
    parser = argparse.ArgumentParser(description="Standalone Geektar Streamable HTTP MCP Coach Server")
    parser.add_argument("--score", type=Path, default=DEFAULT_SCORE)
    parser.add_argument("--mcp-url", default=DEFAULT_KUBE32_MCP_URL, help="Upstream kube32 mcp --http URL.")
    parser.add_argument("--synth-url", default=DEFAULT_SYNTH_URL, help="Direct airguitar-synth fallback URL.")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8766)
    parser.add_argument("--token", default=os.environ.get("GEEKTAR_MCP_TOKEN"))
    args = parser.parse_args()

    score = Score.load(args.score, enrich_defaults=True) if args.score.is_file() else Score.default()
    logging.basicConfig(level=logging.INFO)
    app = create_standalone_app(score, mcp_url=args.mcp_url, synth_url=args.synth_url, token=args.token)
    web.run_app(app, host=args.host, port=args.port)


if __name__ == "__main__":
    main()
