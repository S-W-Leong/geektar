"""Load a local guitar arrangement and turn voice selections into timed synth events."""

from dataclasses import dataclass
import json
import math
from pathlib import Path
import re


CHORDS = frozenset(
    "Em E Emaj Am A Amaj C Cmaj G Gmaj D Dmaj Dm F Fmaj Bm E7 A7 G7 D7 C7 open".split()
)
NOTE = re.compile(r"([A-Ga-g])([#bs]?)([1-6])")
PITCH_CLASSES = {"C": 0, "D": 2, "E": 4, "F": 5, "G": 7, "A": 9, "B": 11}
ACCIDENTALS = {"#": 1, "b": -1, "s": 1, "": 0}


def pitch_number(note):
    """Return the MIDI pitch for an octave-qualified note name, if present."""
    if not isinstance(note, str):
        return None
    match = NOTE.fullmatch(note)
    if match is None:
        return None
    pitch, accidental, octave = match.groups()
    return (int(octave) + 1) * 12 + PITCH_CLASSES[pitch.upper()] + ACCIDENTALS[accidental]


@dataclass(frozen=True)
class ScoreEvent:
    start: float
    end: float
    sound: str


def number(value, label, minimum, maximum):
    if type(value) not in (int, float) or not minimum <= value <= maximum:
        raise ValueError(f"{label} must be a number from {minimum} through {maximum}")
    return float(value)


def integer(value, label, minimum, maximum):
    if type(value) is not int or not minimum <= value <= maximum:
        raise ValueError(f"{label} must be an integer from {minimum} through {maximum}")
    return value


def inclusive_range(value, label, maximum):
    if not isinstance(value, (list, tuple)) or len(value) != 2:
        raise ValueError(f"{label} needs two endpoints, such as [1, 2]")
    first = integer(value[0], label, 1, maximum)
    last = integer(value[1], label, 1, maximum)
    if last < first:
        raise ValueError(f"{label} must be in ascending order")
    return first, last


def load_track(events, name, total_beats):
    if not isinstance(events, list):
        raise ValueError(f"{name} must be a list of events")
    track = []
    for index, event in enumerate(events, 1):
        label = f"{name} event {index}"
        if not isinstance(event, dict) or not isinstance(event.get("sound"), str):
            raise ValueError(f"{label} must include a sound")
        start = number(event.get("start_beat"), f"{label} start_beat", 0, total_beats)
        duration = number(event.get("duration_beats"), f"{label} duration_beats", 0.001, total_beats)
        end = start + duration
        if end > total_beats + 1e-9:
            raise ValueError(f"{label} extends beyond the passage")
        sound = event["sound"]
        if name.endswith("melody"):
            pitch = pitch_number(sound)
            if pitch is None or not 40 <= pitch <= 84:
                raise ValueError(f"{label} requires a guitar note from E2 through C6")
        elif sound not in CHORDS:
            raise ValueError(f"{label} has an unsupported guitar chord {sound!r}")
        if track and (start < track[-1].start or (name.endswith("chords") and start < track[-1].end - 1e-9)):
            raise ValueError(f"{label} is out of order or overlaps the previous chord")
        track.append(ScoreEvent(start, min(end, total_beats), sound))
    return track


class Score:
    """One arrangement loaded from the schema in fixtures/geektar-score.example.json."""

    def __init__(self, title, bpm, beats_per_bar, passages):
        self.title = title
        self.bpm = bpm
        self.beats_per_bar = beats_per_bar
        self.passages = passages

    @classmethod
    def load(cls, path):
        """Validate the score and its playable pitches before any tool calls."""
        data = json.loads(Path(path).read_text(encoding="utf-8"))
        if not isinstance(data, dict) or not isinstance(data.get("title"), str) or not data["title"].strip():
            raise ValueError("The score needs a title")
        bpm = number(data.get("bpm"), "bpm", 1, 1000)
        beats_per_bar = integer(data.get("beats_per_bar"), "beats_per_bar", 1, 24)
        raw_passages = data.get("passages")
        if not isinstance(raw_passages, dict) or not raw_passages:
            raise ValueError("The score needs at least one passage")

        passages = {}
        for passage_id, passage in raw_passages.items():
            if not passage_id.strip() or not isinstance(passage, dict):
                raise ValueError("Each passage needs a name and a definition")
            bars = integer(passage.get("bars"), f"{passage_id} bars", 1, 10000)
            tempo = number(passage.get("bpm", bpm), f"{passage_id} bpm", 1, 1000)
            meter = integer(passage.get("beats_per_bar", beats_per_bar), f"{passage_id} beats_per_bar", 1, 24)
            melody = load_track(passage.get("melody", []), f"{passage_id} melody", bars * meter)
            chords = load_track(passage.get("chords", []), f"{passage_id} chords", bars * meter)
            if not melody and not chords:
                raise ValueError(f"{passage_id} needs at least one melody note or chord")
            passages[passage_id] = {
                "bars": bars,
                "bpm": tempo,
                "beats_per_bar": meter,
                "melody": melody,
                "chords": chords,
            }
        return cls(data["title"], bpm, beats_per_bar, passages)

    def sections(self):
        """Return section-relative bounds for one-based bar and note selection."""
        return [
            {
                "passage_id": passage_id,
                "bars": passage["bars"],
                "melody_notes": len(passage["melody"]),
                "chord_events": len(passage["chords"]),
            }
            for passage_id, passage in self.passages.items()
        ]

    def select(self, passage_id, note_range=None, bar_range=None, speed=1, repeats=1, practice=False):
        """Return a timed playback plan with section-relative bars and millisecond offsets."""
        if not isinstance(passage_id, str) or passage_id not in self.passages:
            raise ValueError(f"Choose a passage from {', '.join(self.passages)}")
        if note_range is not None and bar_range is not None:
            raise ValueError("Pass either note_range or bar_range")
        speed = number(speed, "speed", 0.25, 4)
        repeats = integer(repeats, "repeats", 1, 16)
        passage = self.passages[passage_id]
        meter = passage["beats_per_bar"]
        melody = passage["melody"]
        track = "chords" if practice or not melody else "melody"
        events = passage[track]
        if not events:
            raise ValueError(f"{passage_id} has no {track} track")
        if note_range is not None and not melody:
            raise ValueError(f"{passage_id} has no melody to select by note. Choose a bar.")

        first_bar, last_bar = 1, passage["bars"]
        if bar_range is not None:
            first_bar, last_bar = inclusive_range(bar_range, "bar_range", passage["bars"])
        if note_range is not None:
            first_note, last_note = inclusive_range(note_range, "note_range", len(melody))
            selected_notes = melody[first_note - 1:last_note]
            first_bar = math.floor(selected_notes[0].start / meter) + 1
            last_bar = math.floor(selected_notes[-1].start / meter) + 1

        start = (first_bar - 1) * meter
        end = last_bar * meter
        if note_range is not None and not practice:
            events = selected_notes
            start = selected_notes[0].start
            end = max(event.end for event in selected_notes)
        elif track == "chords":
            events = [event for event in events if event.start < end and event.end > start]
        else:
            events = [event for event in events if start <= event.start < end]
        if not events:
            raise ValueError(f"Selected bars have no events in the {track} track")

        ms_per_beat = 60000 / (passage["bpm"] * speed)
        span = end - start
        timed = []
        for repeat in range(repeats):
            for event in events:
                onset = max(event.start, start)
                offset = repeat * span + onset - start
                at_ms = round(offset * ms_per_beat)
                end_ms = round((repeat * span + min(event.end, end) - start) * ms_per_beat)
                timed.append({
                    "at_ms": at_ms,
                    "duration_ms": max(1, end_ms - at_ms),
                    "chord": event.sound,
                    "bar": math.floor(onset / meter) + 1,
                })
        return {
            "passage_id": passage_id,
            "bar_range": [first_bar, last_bar],
            "track": track,
            "beat_ms": round(ms_per_beat),
            "beats_per_bar": meter,
            "duration_ms": max(1, round(span * repeats * ms_per_beat)),
            "events": timed,
        }
