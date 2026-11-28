"""Expose the Geektar score and synth history to the Agora voice agent."""

import argparse
import asyncio
from contextlib import asynccontextmanager
from dataclasses import dataclass
import logging
import os
from pathlib import Path
import re
import secrets
from typing import Literal
from uuid import uuid4

import httpx
from mcp.server.fastmcp import FastMCP
from starlette.responses import JSONResponse
import uvicorn

from geektar_score import PITCH_CLASSES, Score, pitch_number


DEFAULT_SCORE = Path(__file__).resolve().parents[1] / "fixtures/geektar-score.example.json"
HISTORY_LIMIT = 32
MAX_PLAYBACK_MS = 90_000
SYNTH_TIMEOUT = 3.0
LOGGER = logging.getLogger("geektar")


@dataclass
class Take:
    selection: dict
    status: str = "cueing"
    since_seq: int = 0
    start_ms: int = 0
    result: dict | None = None


class VoiceCoach:
    def __init__(self, score, synth):
        self.score = score
        self.synth = synth
        self.takes = {}
        self.playback = None
        self.lock = asyncio.Lock()

    async def request_synth(self, method, path, **kwargs):
        response = await self.synth.request(method, path, **kwargs)
        response.raise_for_status()
        try:
            data = response.json()
        except ValueError as exc:
            raise RuntimeError(f"Synth returned invalid JSON for {path}") from exc
        if not isinstance(data, dict) or not data.get("ok"):
            raise RuntimeError(f"Synth declined {path}")
        return data

    async def history(self, since_seq=0):
        return await self.request_synth("GET", "history", params={
            "source": "all", "limit": HISTORY_LIMIT, "since_seq": since_seq,
        })

    async def play(self, chord, **options):
        return await self.request_synth("POST", "play", json={"chord": chord, **options})

    async def start(self, passage_id, mode, note_range, bar_range, speed, repeats):
        if mode == "catalog":
            return {"status": "ready", "sections": self.score.sections()}
        if mode == "practice" and repeats != 1:
            raise ValueError("Use repeats only in listen mode.")

        plan = self.score.select(passage_id, note_range, bar_range, speed, repeats,
                                 practice=mode == "practice")
        if plan["duration_ms"] > MAX_PLAYBACK_MS:
            raise ValueError("Select a shorter range or fewer repeats.")
        if not plan["events"]:
            raise ValueError("There are no playable events in the selected range.")
        selection = {key: value for key, value in plan.items() if key != "events"}
        selection.update(note_range=note_range, speed=speed, repeats=repeats)

        async with self.lock:
            if self.playback and not self.playback.done():
                return {"status": "busy", "message": "Playback or practice is already in progress."}
            # Confirm the synth endpoint before returning a queued playback.
            await self.history()
            take_id = uuid4().hex if mode == "practice" else None
            take = Take(selection) if take_id else None
            if take:
                self.takes[take_id] = take
                if len(self.takes) > 20:
                    self.takes.pop(next(iter(self.takes)))
            self.playback = asyncio.create_task(self.run_playback(plan, take))

        result = {"status": "queued", "selection": selection}
        if take:
            result["take_id"] = take_id
            result["instruction"] = "Play after the three high count-in notes."
        return result

    async def run_playback(self, plan, take):
        loop = asyncio.get_running_loop()
        # Give the agent a moment to acknowledge the request before the first sound.
        start = loop.time() + 0.7
        try:
            for event in plan["events"]:
                await asyncio.sleep(max(0, start + event["at_ms"] / 1000 - loop.time()))
                await self.play(event["chord"])
            await asyncio.sleep(max(0, start + plan["duration_ms"] / 1000 - loop.time()))
            if not take:
                return

            beat_ms = plan["beat_ms"]
            for index in range(3):
                if index:
                    await asyncio.sleep(beat_ms / 1000)
                tick = await self.play("E5", volume=45)
            take.since_seq = tick["seq"]
            take.start_ms = tick["t_synth_ms"] + beat_ms
            take.status = "recording"
            await asyncio.sleep((beat_ms + plan["duration_ms"]) / 1000)
            take.result = await self.capture(plan, take)
            take.status = take.result["status"]
        except (httpx.HTTPError, KeyError, RuntimeError, TypeError, ValueError) as exc:
            LOGGER.warning("Synth playback or capture failed: %s", exc)
            if take:
                take.status = "synth_error"
                take.result = {"status": take.status, "message": "The synth could not finish the take."}

    async def capture(self, plan, take):
        history = await self.history(take.since_seq)
        end_ms = take.start_ms + plan["duration_ms"]
        raw_events = history["events"]
        if history["latest_seq"] < take.since_seq or history["uptime_ms"] < end_ms - 250:
            return {"status": "synth_error", "message": "The synth clock or history reset."}
        partial = bool(raw_events and raw_events[0]["seq"] > take.since_seq + 1)
        player_events = [
            event for event in raw_events
            if event["source"] == "player" and event["seq"] > take.since_seq
            and take.start_ms - 180 <= event["t_synth_ms"] < end_ms
        ]
        strokes = []
        targets = plan["events"]
        for played in player_events:
            at_ms = played["t_synth_ms"] - take.start_ms
            target = next((event for event in reversed(targets)
                           if event["at_ms"] <= max(0, at_ms)
                           < event["at_ms"] + event["duration_ms"]), None)
            fields = ("seq", "notes", "frets", "strings", "fret", "calibrated")
            stroke = {field: played[field] for field in fields
                      if field in played}
            stroke["at_ms"] = at_ms
            if target and played.get("notes") and played.get("calibrated", True):
                expected = target["chord"]
                pitch_classes = chord_classes(expected)
                pitches = [pitch_number(note) for note in played["notes"]]
                if pitch_classes is not None and all(pitch is not None for pitch in pitches):
                    actual = {pitch % 12 for pitch in pitches}
                    stroke.update(
                        bar=target["bar"], expected_chord=expected,
                        matches_expected_chord=actual == pitch_classes,
                    )
            strokes.append(stroke)
        status = "partial" if partial else ("complete" if strokes else "no_input")
        return {"status": status, "comparison": "chord_at_strum_time", "strokes": strokes}

    async def review(self, take_id):
        take = self.takes.get(take_id)
        if not take:
            return {"status": "unknown_take", "message": "Start a new practice take first."}
        result = take.result or {"status": take.status}
        return {"take_id": take_id, "selection": take.selection, **result}


def chord_classes(chord):
    match = re.fullmatch(r"([A-G])(maj|m|7)?", chord)
    if not match:
        return None
    letter, quality = match.groups()
    intervals = (0, 3, 7) if quality == "m" else (0, 4, 7)
    if quality == "7":
        intervals += (10,)
    return {(PITCH_CLASSES[letter] + offset) % 12 for offset in intervals}


def create_app(score, synth_url, token):
    server = FastMCP("Geektar", stateless_http=True, json_response=True)
    transport = server.streamable_http_app()
    coach = None

    @asynccontextmanager
    async def lifespan():
        async with httpx.AsyncClient(base_url=synth_url.rstrip("/") + "/",
                                     timeout=SYNTH_TIMEOUT, trust_env=False) as synth:
            state = VoiceCoach(score, synth)
            try:
                yield state
            finally:
                if state.playback and not state.playback.done():
                    state.playback.cancel()
                    await asyncio.gather(state.playback, return_exceptions=True)

    @server.tool()
    async def start_practice(
        passage_id: str = "chorus",
        mode: Literal["catalog", "listen", "practice"] = "practice",
        note_range: tuple[int, int] | None = None,
        bar_range: tuple[int, int] | None = None,
        speed: float = 1,
        repeats: int = 1,
    ) -> dict:
        """List the available sections, play an inclusive range, or start a scored chord take."""
        try:
            return await coach.start(passage_id, mode, note_range, bar_range, speed, repeats)
        except ValueError as exc:
            return {"status": "invalid_selection", "message": str(exc), "sections": score.sections()}
        except (httpx.HTTPError, RuntimeError) as exc:
            LOGGER.warning("Synth unavailable: %s", exc)
            return {"status": "synth_error", "message": "The Mac synth is unavailable."}

    @server.tool()
    async def review_take(take_id: str) -> dict:
        """Read a practice take by ID, including the learner's notes and chord comparisons."""
        return await coach.review(take_id)

    async def app(scope, receive, send):
        nonlocal coach
        if scope["type"] == "lifespan":
            async with lifespan() as state:
                coach = state
                await transport(scope, receive, send)
            return
        if scope["type"] == "http":
            supplied = dict(scope["headers"]).get(b"authorization", b"")
            if not secrets.compare_digest(supplied, f"Bearer {token}".encode()):
                response = JSONResponse({"error": "Bearer token required."}, status_code=401,
                                        headers={"WWW-Authenticate": "Bearer"})
                await response(scope, receive, send)
                return
        await transport(scope, receive, send)

    return app


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--score", type=Path, default=DEFAULT_SCORE)
    parser.add_argument("--synth-url", default="http://127.0.0.1:17001",
                        help="Synth pod URL whose /history and /play routes are reachable.")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    token = os.environ.get("GEEKTAR_MCP_TOKEN")
    if not token:
        parser.error("Set GEEKTAR_MCP_TOKEN before launching the coach.")
    try:
        score = Score.load(args.score)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    logging.basicConfig(level=logging.INFO)
    uvicorn.run(create_app(score, args.synth_url, token), host="127.0.0.1", port=args.port)


if __name__ == "__main__":
    main()
