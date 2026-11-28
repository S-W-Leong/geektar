#!/usr/bin/env python3
"""Unified single-port Geektar Gemini 3.8 Live Voice Coach + MCP + SSE Bridge.

Runs on http://127.0.0.1:8785 (full CORS + Chrome Private Network Access headers,
64 KiB header limits, real-time flushed terminal logs) and exposes:
  - WS   /live         Full-duplex Gemini 3.8 Live Extended Thinking voice coach
                       (16 kHz Int16 PCM in, 24 kHz Int16 PCM out, barge-in,
                       NON_BLOCKING async tool calls against the Geektar MCP contract)
  - POST /mcp          Streamable HTTP JSON-RPC 2.0 MCP endpoint (all 6 tools)
  - GET  /api/health   Server health, model, hardware status, discovered MCP tools
  - GET  /api/state    Live fretboard state, connected pods, active take, take history
  - GET  /api/stream   SSE live updates (state, strum, take, tool, log events)
  - POST /api/strum    Browser/simulated strum injected into synth + active take
  - GET  /             Serves local web/dist/ Practice Studio if built (zero-mixed-content fallback)
"""

from __future__ import annotations

import argparse
import asyncio
import base64
from datetime import datetime
import json
import logging
import mimetypes
import os
from pathlib import Path
import ssl
import subprocess
import sys
import time
import urllib.parse
from typing import Any

from aiohttp import web
import websockets

from geektar_coach import (
    DEFAULT_KUBE32_MCP_URL,
    DEFAULT_SCORE,
    DEFAULT_SYNTH_URL,
    GeektarCoach,
    HardwareBridge,
    MCP_TOOL_NAMES,
    gemini_tool_declarations,
    handle_mcp_jsonrpc,
)
from geektar_score import Score


LIVE_MODEL = os.environ.get("GEEKTAR_LIVE_MODEL", "models/gemini-3.8-live-extended-thinking")
LIVE_WS_BASE = (
    "wss://generativelanguage.googleapis.com/ws/"
    "google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent"
)
DEFAULT_PORT = int(os.environ.get("GEEKTAR_BRIDGE_PORT", "8785"))
DEFAULT_VOICE = os.environ.get("GEEKTAR_VOICE", "Aoede")
REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_WEB_DIST = REPO_ROOT / "web" / "dist"

LOGGER = logging.getLogger("geektar.bridge")
_GEMINI_KEY_CACHE = ""
_LOG_FILE_HANDLE = None


GEEKTAR_VOICE_SYSTEM_PROMPT = """You are Geektar's warm, encouraging guitar coach. You help a beginner listen to the prepared arrangement of "Perfect" (and warmups / G-to-C drills) and practice its chords on their air guitar.

LANGUAGE RULE: Always speak and respond strictly in English only, regardless of accent, background noise, or phrasing. Never switch to any other language.

SPEAKING STYLE (CRITICAL):
- Speak like a friendly musician sitting next to the learner: 1 to 2 short, plain spoken sentences per turn.
- Give only ONE thing to try at a time.
- NEVER mention technical terms such as MCP, JSON, tools, APIs, endpoints, sequence numbers, pods, ports, milliseconds, or hardware IDs.
- While starting a demo or checking a take, keep any brief bridge phrase completely natural (like "Sure, here's bar two" or "Let me listen back to that").

HOW TO USE YOUR ACTIONS:
- When the learner asks what they can practice, call list_passages and mention the available parts naturally (Perfect chorus, Warmup, G to C Drill).
- For "play", "show me", or "let me hear", call start_practice with mode="listen". Use passage_id, optional bar_range OR note_range (never both), speed (0.5 is half speed), and repeats. Acknowledge briefly and leave quiet space so they can hear the guitar.
- Remember the learner's last listen selection (passage, range, speed, repeats). For "again" or "slower", reuse that selection and change only what they asked.
- When the learner wants to play or strum, call start_practice with mode="practice" using the requested bars (or the bars from the last listen selection). Tell them: "Play after the three high count-in notes."
- When they ask "how did I do?" or "how was that?", call review_take (you can omit take_id to check the latest take, or pass the take_id).
  - If status is "cueing", tell them to wait for the count-in notes.
  - If status is "recording", tell them the take is still running.
  - If status is "no_input", say you didn't catch any strums and invite them to try again.
  - Otherwise, use the measured chord comparison as evidence: name ONE specific difference (or celebrate a clean take), give ONE clear fingering or timing cue, and if they improved from the previous take, point out what got better!
- If they ask to hear a single chord, arpeggio, or short chord progression directly (e.g. "play an E minor" or "arpeggiate C"), call airguitar_play_example.

EASY ONE-FRET AIR GUITAR SHAPES (share when teaching or correcting a chord):
- G: fret 0, strings 4, 3, and 2 (D, G, B).
- E minor (Em): fret 0, strings 3, 2, and 1 (G, B, high E).
- C: fret 5, strings 4, 3, and 2.
- D: fret 7, strings 4, 3, and 2.
- A minor (Am): fret 5, strings 3, 2, and 1.
(String 1 is the high E string.)
"""


def _compact(obj: Any, limit: int = 160) -> str:
    try:
        s = json.dumps(obj, ensure_ascii=False, separators=(",", ":"))
    except Exception:
        s = str(obj)
    return s if len(s) <= limit else s[: limit - 3] + "..."


def live_log(tag: str, message: str, bus: AsyncBroadcaster | None = None) -> None:
    """Print an immediately flushed timestamped log line and optionally emit SSE `log`."""
    ts = datetime.now().strftime("%H:%M:%S")
    line = f"[{ts}] [{tag}] {message}"
    print(line, flush=True)
    if _LOG_FILE_HANDLE is not None:
        try:
            _LOG_FILE_HANDLE.write(line + "\n")
            _LOG_FILE_HANDLE.flush()
        except Exception:
            pass
    if bus is not None:
        bus.publish("log", {"ts": ts, "tag": tag, "message": message, "line": line})


def load_gemini_key() -> str:
    global _GEMINI_KEY_CACHE
    if _GEMINI_KEY_CACHE:
        return _GEMINI_KEY_CACHE
    env_key = os.environ.get("GEMINI_API_KEY", "").strip()
    if env_key:
        _GEMINI_KEY_CACHE = env_key
        return _GEMINI_KEY_CACHE
    try:
        out = subprocess.check_output(
            ["zsh", "-lc", 'printf "%s" "$GEMINI_API_KEY"'],
            text=True,
            timeout=5,
        ).strip()
        if out:
            _GEMINI_KEY_CACHE = out
            return _GEMINI_KEY_CACHE
    except Exception:
        pass
    return ""


def make_ssl_context() -> ssl.SSLContext:
    for ca in ("/etc/ssl/cert.pem", "/opt/homebrew/etc/openssl@3/cert.pem", "/usr/local/etc/openssl@3/cert.pem"):
        if os.path.isfile(ca):
            try:
                return ssl.create_default_context(cafile=ca)
            except Exception:
                continue
    return ssl.create_default_context()


def _cors_headers(request: web.Request | None = None) -> dict[str, str]:
    origin = request.headers.get("Origin") if request is not None else None
    return {
        "Access-Control-Allow-Origin": origin or "*",
        "Access-Control-Allow-Methods": "GET, POST, OPTIONS",
        "Access-Control-Allow-Headers": (
            "Content-Type, Authorization, Accept, Mcp-Session-Id, "
            "X-Geektar-Upstream, X-Requested-With"
        ),
        "Access-Control-Allow-Private-Network": "true",
        "Vary": "Origin, Access-Control-Request-Private-Network",
    }


# ---------------------------------------------------------------------------
# Async SSE Broadcaster
# ---------------------------------------------------------------------------

class AsyncBroadcaster:
    def __init__(self) -> None:
        self._subs: set[asyncio.Queue[str]] = set()

    @property
    def count(self) -> int:
        return len(self._subs)

    def subscribe(self) -> asyncio.Queue[str]:
        q: asyncio.Queue[str] = asyncio.Queue(maxsize=128)
        self._subs.add(q)
        return q

    def unsubscribe(self, q: asyncio.Queue[str]) -> None:
        self._subs.discard(q)

    def publish(self, event_name: str, data: dict[str, Any]) -> None:
        frame = f"event: {event_name}\ndata: {json.dumps(data, ensure_ascii=False)}\n\n"
        dead: list[asyncio.Queue[str]] = []
        for q in list(self._subs):
            try:
                q.put_nowait(frame)
            except asyncio.QueueFull:
                dead.append(q)
        for q in dead:
            self._subs.discard(q)


# ---------------------------------------------------------------------------
# Gemini 3.8 Live Full-Duplex WebSocket Handler
# ---------------------------------------------------------------------------

async def handle_live_ws(request: web.Request, coach: GeektarCoach, bus: AsyncBroadcaster) -> web.WebSocketResponse:
    ws = web.WebSocketResponse(max_msg_size=8 * 1024 * 1024, heartbeat=20.0)
    await ws.prepare(request)

    voice_name = request.query.get("voice") or DEFAULT_VOICE
    remote = request.remote or "local"
    origin = request.headers.get("Origin") or "direct"
    live_log("LIVE", f"connected voice={voice_name} remote={remote} origin={origin}", bus)

    api_key = load_gemini_key()
    if not api_key:
        live_log("LIVE", "error: GEMINI_API_KEY missing", bus)
        await ws.send_json({"type": "error", "message": "GEMINI_API_KEY is not configured on the local bridge."})
        await ws.close()
        return ws

    live_tools = gemini_tool_declarations()
    upstream_url = f"{LIVE_WS_BASE}?key={urllib.parse.quote(api_key)}"
    ssl_ctx = make_ssl_context()
    send_lock = asyncio.Lock()

    try:
        upstream_ws = await websockets.connect(
            upstream_url,
            ssl=ssl_ctx,
            open_timeout=12,
            max_size=8 * 1024 * 1024,
        )
    except Exception as exc:
        live_log("LIVE", f"connect failed: {exc}", bus)
        await ws.send_json({"type": "error", "message": f"Gemini Live connect failed: {exc}"})
        await ws.close()
        return ws

    async def send_upstream(obj: dict[str, Any]) -> None:
        async with send_lock:
            await upstream_ws.send(json.dumps(obj))

    setup_msg = {
        "setup": {
            "model": LIVE_MODEL,
            "generationConfig": {
                "responseModalities": ["AUDIO"],
                "thinkingConfig": {"thinkingLevel": "low"},
                "speechConfig": {
                    "voiceConfig": {
                        "prebuiltVoiceConfig": {"voiceName": voice_name}
                    }
                },
            },
            "systemInstruction": {"parts": [{"text": GEEKTAR_VOICE_SYSTEM_PROMPT}]},
            "tools": [{"functionDeclarations": live_tools}],
            "inputAudioTranscription": {},
            "outputAudioTranscription": {},
        }
    }
    await send_upstream(setup_msg)

    try:
        first_raw = await asyncio.wait_for(upstream_ws.recv(), timeout=12.0)
        first_msg = json.loads(first_raw)
        if "setupComplete" not in first_msg:
            live_log("LIVE", f"unexpected setup response: {_compact(first_msg)}", bus)
            await ws.send_json({"type": "error", "message": f"Unexpected Gemini setup response: {first_msg}"})
            await upstream_ws.close()
            await ws.close()
            return ws
    except Exception as exc:
        live_log("LIVE", f"setup failed: {exc}", bus)
        await ws.send_json({"type": "error", "message": f"Gemini Live setup failed: {exc}"})
        await upstream_ws.close()
        await ws.close()
        return ws

    await ws.send_json({"type": "ready", "model": LIVE_MODEL, "voice": voice_name})
    live_log("LIVE", f"ready model={LIVE_MODEL} voice={voice_name}", bus)

    user_buf: list[str] = []
    coach_buf: list[str] = []
    disconnect_reason = "client closed"

    def flush_user_transcript() -> None:
        if user_buf:
            text = "".join(user_buf).strip()
            user_buf.clear()
            if text:
                live_log("LIVE", f'user: "{text}"', bus)

    def flush_coach_transcript() -> None:
        if coach_buf:
            text = "".join(coach_buf).strip()
            coach_buf.clear()
            if text:
                live_log("LIVE", f'coach: "{text}"', bus)

    async def send_browser_json(payload: dict[str, Any]) -> None:
        if not ws.closed:
            await ws.send_json(payload)

    async def run_tool_async(call: dict[str, Any]) -> None:
        cid = str(call.get("id", ""))
        cname = str(call.get("name", ""))
        cargs = call.get("args") if isinstance(call.get("args"), dict) else {}
        t0 = time.monotonic()
        flush_user_transcript()
        live_log("LIVE", f"tool_start name={cname} args={_compact(cargs)}", bus)
        try:
            await send_browser_json({"type": "tool_start", "id": cid, "name": cname, "args": cargs})
        except Exception:
            pass
        ok_flag = True
        try:
            result = await coach.call_tool(cname, cargs)
            ok_flag = bool(result.get("ok", True)) if isinstance(result, dict) else True
        except Exception as exc:
            ok_flag = False
            result = {"ok": False, "error": str(exc)}
        dt_ms = int((time.monotonic() - t0) * 1000)
        backend_info = f", backend={result.get('backend')}" if isinstance(result, dict) and result.get("backend") else ""
        live_log("LIVE", f"tool_done name={cname} -> {'ok' if ok_flag else 'err'} ({dt_ms} ms{backend_info})", bus)
        try:
            await send_browser_json({
                "type": "tool_done",
                "id": cid,
                "name": cname,
                "args": cargs,
                "result": result,
                "ms": dt_ms,
            })
        except Exception:
            pass
        resp_obj = result if isinstance(result, dict) else {"value": result}
        try:
            await send_upstream({
                "toolResponse": {
                    "functionResponses": [
                        {
                            "id": cid,
                            "name": cname,
                            "response": resp_obj,
                        }
                    ]
                }
            })
        except Exception as exc:
            live_log("LIVE", f"toolResponse send error: {exc}", bus)

    async def browser_to_gemini() -> None:
        try:
            async for msg in ws:
                if msg.type == web.WSMsgType.BINARY:
                    b64 = base64.b64encode(msg.data).decode("ascii")
                    await send_upstream({
                        "realtimeInput": {
                            "audio": {
                                "mimeType": "audio/pcm;rate=16000",
                                "data": b64,
                            }
                        }
                    })
                elif msg.type == web.WSMsgType.TEXT:
                    try:
                        data = json.loads(msg.data)
                    except ValueError:
                        continue
                    mtype = data.get("type")
                    if mtype == "text" and data.get("text"):
                        text = str(data["text"]).strip()
                        live_log("LIVE", f'user: "{text}"', bus)
                        await send_upstream({"realtimeInput": {"text": text}})
                    elif mtype == "audio_end":
                        flush_user_transcript()
                        await send_upstream({"realtimeInput": {"audioStreamEnd": True}})
                elif msg.type in (web.WSMsgType.CLOSE, web.WSMsgType.ERROR):
                    break
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            LOGGER.debug("[live] browser->gemini ended: %s", exc)

    async def gemini_to_browser() -> None:
        nonlocal disconnect_reason
        try:
            async for raw in upstream_ws:
                msg = json.loads(raw)

                sc = msg.get("serverContent")
                if sc:
                    if sc.get("interrupted"):
                        flush_coach_transcript()
                        live_log("LIVE", "barge-in (interrupted)", bus)
                        await send_browser_json({"type": "interrupted"})
                    mt = sc.get("modelTurn")
                    if mt and mt.get("parts"):
                        flush_user_transcript()
                        for part in mt["parts"]:
                            inline = part.get("inlineData")
                            if inline and inline.get("data") and not ws.closed:
                                await ws.send_bytes(base64.b64decode(inline["data"]))
                    it = sc.get("inputTranscription")
                    if it and it.get("text"):
                        user_buf.append(it["text"])
                        await send_browser_json({"type": "input_transcript", "text": it["text"]})
                    ot = sc.get("outputTranscription")
                    if ot and ot.get("text"):
                        coach_buf.append(ot["text"])
                        await send_browser_json({"type": "output_transcript", "text": ot["text"]})
                    if sc.get("turnComplete"):
                        flush_user_transcript()
                        flush_coach_transcript()
                        await send_browser_json({"type": "turn_complete"})

                istatus = msg.get("interactionStatus")
                if istatus:
                    await send_browser_json({"type": "interaction_status", "status": istatus})

                tc = msg.get("toolCall")
                if tc and tc.get("functionCalls"):
                    for call in tc["functionCalls"]:
                        asyncio.create_task(run_tool_async(call))
        except websockets.ConnectionClosed as exc:
            disconnect_reason = f"Gemini closed ({exc.code}): {exc.reason}"
            try:
                await send_browser_json({"type": "closed", "reason": disconnect_reason})
            except Exception:
                pass
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            disconnect_reason = f"error: {exc}"
            LOGGER.warning("[live] gemini->browser error: %s", exc)

    t1 = asyncio.create_task(browser_to_gemini())
    t2 = asyncio.create_task(gemini_to_browser())
    try:
        _done, pending = await asyncio.wait([t1, t2], return_when=asyncio.FIRST_COMPLETED)
        for p in pending:
            p.cancel()
        await asyncio.gather(*pending, return_exceptions=True)
    finally:
        flush_user_transcript()
        flush_coach_transcript()
        try:
            await upstream_ws.close()
        except Exception:
            pass
        if not ws.closed:
            await ws.close()
        live_log("LIVE", f"disconnected ({disconnect_reason})", bus)
    return ws


# ---------------------------------------------------------------------------
# Background Hardware Poller (Live Fretboard + Strums -> SSE & Live Logs)
# ---------------------------------------------------------------------------

async def hardware_poller(coach: GeektarCoach, bus: AsyncBroadcaster) -> None:
    last_seq: int | None = None
    last_state_key: tuple[Any, ...] | None = None
    # Delay first list_workloads call slightly so startup/interactive kube32 MCP calls don't contend
    last_pods_check = time.monotonic() - 45.0

    while True:
        try:
            hist = await coach.hardware.read_notes(source="all", limit=12, prefer_mcp=False)
            live = hist.get("live_state") or {}
            coach.last_live_state = live
            latest_seq = int(hist.get("latest_seq", 0))

            if last_seq is None:
                last_seq = latest_seq
            elif latest_seq > last_seq:
                for ev in hist.get("events") or []:
                    ev_seq = int(ev.get("seq", 0))
                    if ev_seq > last_seq:
                        live_log(
                            "STRUM",
                            f"seq={ev_seq} source={ev.get('source')} origin={ev.get('origin', '')} "
                            f"fret={ev.get('fret')} notes={ev.get('notes', [])} chord={ev.get('played_chord') or ev.get('chord') or '-'}",
                            bus,
                        )
                        bus.publish("strum", ev)
                last_seq = latest_seq
                bus.publish("state", await coach.get_live_state())

            state_key = (
                live.get("calibrated"),
                live.get("fret"),
                live.get("strings_mask"),
                live.get("detected_chord"),
                coach.hardware.hardware_connected,
            )
            if state_key != last_state_key:
                if last_state_key is not None:
                    live_log(
                        "NECK",
                        f"calibrated={live.get('calibrated')} fret={live.get('fret')} "
                        f"strings={live.get('strings', [])} chord={live.get('detected_chord') or '-'} x_mm={live.get('x_mm', 0)}",
                        bus,
                    )
                last_state_key = state_key
                bus.publish("state", await coach.get_live_state())
        except asyncio.CancelledError:
            raise
        except Exception:
            pass

        # Periodically refresh pod list via kube32 mcp in background without blocking fast polling
        now = time.monotonic()
        if now - last_pods_check > 60.0:
            last_pods_check = now
            asyncio.create_task(coach.hardware.refresh_pods())

        await asyncio.sleep(0.25)


# ---------------------------------------------------------------------------
# Unified aiohttp Application
# ---------------------------------------------------------------------------

def make_app(
    score: Score,
    mcp_url: str = DEFAULT_KUBE32_MCP_URL,
    synth_url: str = DEFAULT_SYNTH_URL,
    web_dist: Path | None = DEFAULT_WEB_DIST,
) -> web.Application:
    bus = AsyncBroadcaster()
    hardware = HardwareBridge(mcp_url=mcp_url, synth_url=synth_url)

    def on_coach_event(event_name: str, payload: dict[str, Any]) -> None:
        bus.publish(event_name, payload)

    coach = GeektarCoach(score, hardware, on_event=on_coach_event)
    app = web.Application()
    app["coach"] = coach
    app["hardware"] = hardware
    app["bus"] = bus
    poller_task: asyncio.Task | None = None
    has_web_dist = bool(web_dist and (web_dist / "index.html").is_file())

    async def probe_mcp_background() -> None:
        if not hardware.mcp_url:
            return
        try:
            await hardware._ensure_mcp_init(timeout=8.0)
            tools_cnt = len(getattr(hardware, "_remote_tools", set()))
            live_log("BOOT", f"kube32-mcp=OK ({hardware.mcp_url}, remote_tools={tools_cnt})", bus)
        except Exception as exc:
            live_log("BOOT", f"kube32-mcp=FALLBACK ({hardware.mcp_url}: {exc})", bus)

    async def on_startup(_app: web.Application) -> None:
        nonlocal poller_task
        await hardware.start()
        try:
            hist = await hardware.read_notes(source="all", limit=4, prefer_mcp=False)
            live = hist.get("live_state") or {}
            coach.last_live_state = live
            live_log(
                "BOOT",
                f"direct-synth=OK ({hardware.synth_url}) | calibrated={live.get('calibrated')} "
                f"fret={live.get('fret')} strings={live.get('strings', [])} latest_seq={hist.get('latest_seq', 0)}",
                bus,
            )
        except Exception as exc:
            live_log("BOOT", f"direct-synth=OFFLINE ({hardware.synth_url}: {exc})", bus)

        asyncio.create_task(probe_mcp_background())
        poller_task = asyncio.create_task(hardware_poller(coach, bus))

    async def on_cleanup(_app: web.Application) -> None:
        if poller_task and not poller_task.done():
            poller_task.cancel()
            await asyncio.gather(poller_task, return_exceptions=True)
        if coach.playback_task and not coach.playback_task.done():
            coach.playback_task.cancel()
            await asyncio.gather(coach.playback_task, return_exceptions=True)
        await hardware.close()

    app.on_startup.append(on_startup)
    app.on_cleanup.append(on_cleanup)

    async def handle_options(request: web.Request) -> web.Response:
        return web.Response(status=204, headers=_cors_headers(request))

    async def handle_health(request: web.Request) -> web.Response:
        payload = {
            "ok": True,
            "mode": "local-bridge",
            "model": LIVE_MODEL,
            "voice": DEFAULT_VOICE,
            "hasGeminiKey": bool(load_gemini_key()),
            "mcpUrl": hardware.mcp_url,
            "synthUrl": hardware.synth_url,
            "hardwareConnected": hardware.hardware_connected,
            "mcpConnected": hardware.mcp_connected,
            "mcpTools": MCP_TOOL_NAMES,
            "servesWebDist": has_web_dist,
        }
        live_log(
            "API",
            f"GET {request.path} origin={request.headers.get('Origin') or 'direct'} -> ok "
            f"(hw={hardware.hardware_connected}, mcp={hardware.mcp_connected})",
        )
        return web.json_response(payload, headers=_cors_headers(request))

    async def handle_state(request: web.Request) -> web.Response:
        t0 = time.monotonic()
        state = await coach.get_live_state()
        dt_ms = int((time.monotonic() - t0) * 1000)
        live = state.get("live_state") or {}
        live_log(
            "API",
            f"GET /api/state -> ok ({dt_ms} ms, fret={live.get('fret')}, calibrated={live.get('calibrated')}, takes={len(state.get('takes') or [])})",
        )
        return web.json_response(state, headers=_cors_headers(request))

    async def handle_stream(request: web.Request) -> web.StreamResponse:
        resp = web.StreamResponse(
            status=200,
            headers={
                "Content-Type": "text/event-stream",
                "Cache-Control": "no-cache",
                "Connection": "keep-alive",
                "X-Accel-Buffering": "no",
                **_cors_headers(request),
            },
        )
        await resp.prepare(request)
        q = bus.subscribe()
        remote = request.remote or "local"
        origin = request.headers.get("Origin") or "direct"
        live_log("SSE", f"client connected ({bus.count} active, remote={remote}, origin={origin})")
        try:
            initial_state = await coach.get_live_state()
            await resp.write(f"event: state\ndata: {json.dumps(initial_state, ensure_ascii=False)}\n\n".encode("utf-8"))
            while True:
                try:
                    frame = await asyncio.wait_for(q.get(), timeout=15.0)
                    await resp.write(frame.encode("utf-8"))
                except asyncio.TimeoutError:
                    await resp.write(b": keepalive\n\n")
        except (ConnectionResetError, BrokenPipeError, asyncio.CancelledError, OSError):
            pass
        finally:
            bus.unsubscribe(q)
            live_log("SSE", f"client disconnected ({bus.count} active, remote={remote})")
        return resp

    async def handle_strum(request: web.Request) -> web.Response:
        t0 = time.monotonic()
        try:
            body = await request.json()
        except Exception:
            body = {}
        if not isinstance(body, dict):
            return web.json_response({"ok": False, "error": "Expected JSON object"}, status=400, headers=_cors_headers(request))
        res = await coach.simulate_strum(
            chord=body.get("chord"),
            fret=body.get("fret"),
            frets=body.get("frets"),
            strings_mask=body.get("strings_mask"),
            strength=body.get("strength", 0.75),
            play_audio=bool(body.get("play_audio", True)),
        )
        dt_ms = int((time.monotonic() - t0) * 1000)
        strum = res.get("strum") or {}
        live_log(
            "STRUM",
            f"seq={strum.get('seq')} source=browser chord={strum.get('played_chord')} "
            f"fret={strum.get('fret')} notes={strum.get('notes', [])} take={res.get('attached_take_id') or '-'} ({dt_ms} ms)",
            bus,
        )
        bus.publish("state", await coach.get_live_state())
        return web.json_response(res, headers=_cors_headers(request))

    async def handle_mcp(request: web.Request) -> web.Response:
        t0 = time.monotonic()
        try:
            body = await request.json()
        except Exception as exc:
            live_log("MCP", f"POST {request.path} parse_error: {exc}", bus)
            return web.json_response(
                {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": f"Parse error: {exc}"}},
                status=400,
                headers=_cors_headers(request),
            )
        method = body.get("method") if isinstance(body, dict) else "?"
        params = body.get("params") if isinstance(body, dict) and isinstance(body.get("params"), dict) else {}
        resp_obj, status = await handle_mcp_jsonrpc(coach, body)
        dt_ms = int((time.monotonic() - t0) * 1000)

        if method == "tools/call":
            tname = params.get("name", "?")
            targs = params.get("arguments") or {}
            outcome = "ok"
            backend_str = ""
            if isinstance(resp_obj, dict):
                if "error" in resp_obj:
                    outcome = f"err({resp_obj['error'].get('message', '')})"
                else:
                    rres = resp_obj.get("result") or {}
                    if rres.get("isError"):
                        outcome = "err"
                    try:
                        parsed = json.loads((rres.get("content") or [{}])[0].get("text", "{}"))
                        if isinstance(parsed, dict):
                            if parsed.get("ok") is False:
                                outcome = f"err({parsed.get('status') or parsed.get('error') or 'false'})"
                            if parsed.get("backend"):
                                backend_str = f", backend={parsed['backend']}"
                            elif parsed.get("take_id"):
                                backend_str = f", take={parsed['take_id']}"
                    except Exception:
                        pass
            live_log("MCP", f"POST {request.path} tools/call name={tname} args={_compact(targs)} -> {outcome} ({dt_ms} ms{backend_str})", bus)
        else:
            outcome = "err" if isinstance(resp_obj, dict) and "error" in resp_obj else "ok"
            live_log("MCP", f"POST {request.path} {method} -> {outcome} ({dt_ms} ms)", bus)

        if resp_obj is None:
            return web.Response(status=status, headers=_cors_headers(request))
        return web.json_response(resp_obj, status=status, headers=_cors_headers(request))

    async def handle_ws(request: web.Request) -> web.WebSocketResponse:
        return await handle_live_ws(request, coach, bus)

    async def handle_web_dist(request: web.Request) -> web.StreamResponse:
        if not has_web_dist or web_dist is None:
            return web.json_response(
                {
                    "ok": True,
                    "service": "geektar-live-bridge",
                    "endpoints": ["/api/health", "/api/state", "/api/stream", "/api/strum", "/mcp", "/live"],
                },
                headers=_cors_headers(request),
            )
        rel = request.match_info.get("path", "").lstrip("/")
        target = (web_dist / rel).resolve() if rel else (web_dist / "index.html").resolve()
        dist_root = web_dist.resolve()
        if not str(target).startswith(str(dist_root)) or not target.is_file():
            target = (web_dist / "index.html").resolve()
        ctype, _ = mimetypes.guess_type(str(target))
        return web.FileResponse(
            target,
            headers={
                "Cache-Control": "no-cache" if target.name == "index.html" else "public, max-age=3600",
                **_cors_headers(request),
            },
        )

    app.router.add_get("/api/health", handle_health)
    app.router.add_get("/health", handle_health)
    app.router.add_get("/api/state", handle_state)
    app.router.add_get("/api/stream", handle_stream)
    app.router.add_post("/api/strum", handle_strum)
    app.router.add_post("/mcp", handle_mcp)
    app.router.add_post("/api/mcp", handle_mcp)
    app.router.add_get("/live", handle_ws)
    app.router.add_route("OPTIONS", "/{tail:.*}", handle_options)

    # Local zero-mixed-content fallback serving built web/dist/ if present
    app.router.add_get("/", handle_web_dist)
    app.router.add_get("/{path:(?:assets|fonts)/.+}", handle_web_dist)
    return app


async def _run_server(args: argparse.Namespace) -> None:
    global _LOG_FILE_HANDLE
    if args.log_file:
        args.log_file.parent.mkdir(parents=True, exist_ok=True)
        _LOG_FILE_HANDLE = open(args.log_file, "a", encoding="utf-8", buffering=1)

    score = Score.load(args.score, enrich_defaults=True) if args.score.is_file() else Score.default()
    web_dist = args.web_dist if args.web_dist and (args.web_dist / "index.html").is_file() else None
    app = make_app(score, mcp_url=args.mcp_url, synth_url=args.synth_url, web_dist=web_dist)
    # Allow large localhost browser Cookie headers (> 8 KiB)
    runner = web.AppRunner(app, max_line_size=65536, max_field_size=65536)
    await runner.setup()

    hosts = [args.host] if args.host != "127.0.0.1" else ["127.0.0.1", "::1"]
    started = 0
    for host in hosts:
        try:
            site = web.TCPSite(runner, host, args.port)
            await site.start()
            started += 1
        except OSError as exc:
            LOGGER.warning("Bind %s:%d skipped: %s", host, args.port, exc)
    if started == 0:
        raise RuntimeError(f"Failed to bind any interface on port {args.port}")

    key_status = "OK" if load_gemini_key() else "MISSING"
    live_log(
        "BOOT",
        f"Listening on http://{args.host}:{args.port} | WS ws://{args.host}:{args.port}/live | "
        f"MCP http://{args.host}:{args.port}/mcp | web/dist={'ENABLED' if web_dist else 'NONE'}",
    )
    live_log(
        "BOOT",
        f"LIVE={LIVE_MODEL} | voice={DEFAULT_VOICE} | GEMINI_API_KEY={key_status} | "
        f"KUBE32_MCP={args.mcp_url} | SYNTH={args.synth_url}",
    )
    try:
        await asyncio.Future()
    finally:
        await runner.cleanup()
        if _LOG_FILE_HANDLE is not None:
            _LOG_FILE_HANDLE.close()
            _LOG_FILE_HANDLE = None


def main() -> None:
    parser = argparse.ArgumentParser(description="Geektar Gemini 3.8 Live + MCP + SSE Local Bridge")
    parser.add_argument("--score", type=Path, default=DEFAULT_SCORE)
    parser.add_argument("--mcp-url", default=DEFAULT_KUBE32_MCP_URL)
    parser.add_argument("--synth-url", default=DEFAULT_SYNTH_URL)
    parser.add_argument("--web-dist", type=Path, default=DEFAULT_WEB_DIST)
    parser.add_argument("--log-file", type=Path, default=None, help="Optional file to mirror real-time bridge logs.")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    args = parser.parse_args()

    logging.basicConfig(level=logging.WARNING, format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    try:
        asyncio.run(_run_server(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
