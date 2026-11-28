"""Load Geektar guitar arrangements, chord voicings, and turn selections into timed events."""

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
NOTE_NAMES = ("C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B")

# Standard 6-string tuning (low E2 to high E4, bit 0..5)
STANDARD_TUNING_NAMES = ("E2", "A2", "D3", "G3", "B3", "E4")
STANDARD_TUNING_MIDI = (40, 45, 50, 55, 59, 64)

# Standard acoustic voicings [E2, A2, D3, G3, B3, E4], -1 = muted
CHORD_VOICINGS: dict[str, list[int]] = {
    "G": [3, 2, 0, 0, 0, 3],
    "Gmaj": [3, 2, 0, 0, 0, 3],
    "Em": [0, 2, 2, 0, 0, 0],
    "E": [0, 2, 2, 1, 0, 0],
    "Emaj": [0, 2, 2, 1, 0, 0],
    "C": [-1, 3, 2, 0, 1, 0],
    "Cmaj": [-1, 3, 2, 0, 1, 0],
    "D": [-1, -1, 0, 2, 3, 2],
    "Dmaj": [-1, -1, 0, 2, 3, 2],
    "Dm": [-1, -1, 0, 2, 3, 1],
    "Am": [-1, 0, 2, 2, 1, 0],
    "A": [-1, 0, 2, 2, 2, 0],
    "Amaj": [-1, 0, 2, 2, 2, 0],
    "F": [1, 3, 3, 2, 1, 1],
    "Fmaj": [1, 3, 3, 2, 1, 1],
    "Bm": [-1, 2, 4, 4, 3, 2],
    "E7": [0, 2, 0, 1, 0, 0],
    "A7": [-1, 0, 2, 0, 2, 0],
    "G7": [3, 2, 0, 0, 0, 1],
    "D7": [-1, -1, 0, 2, 1, 2],
    "C7": [-1, 3, 2, 3, 1, 0],
    "open": [0, 0, 0, 0, 0, 0],
}

# One-shared-fret Mosaico playable shapes (string 1 = high E4 / bit 5, string 6 = low E2 / bit 0)
MOSAICO_SHAPES: dict[str, dict] = {
    "G": {
        "mosaico_fret": 0,
        "mosaico_strings": [4, 3, 2],
        "mosaico_mask": 28,  # bits 2,3,4 -> D3, G3, B3
        "hint": "Fret 0, strings 4, 3, and 2 (D, G, B)",
    },
    "Em": {
        "mosaico_fret": 0,
        "mosaico_strings": [3, 2, 1],
        "mosaico_mask": 56,  # bits 3,4,5 -> G3, B3, E4
        "hint": "Fret 0, strings 3, 2, and 1 (G, B, high E)",
    },
    "C": {
        "mosaico_fret": 5,
        "mosaico_strings": [4, 3, 2],
        "mosaico_mask": 28,  # fret 5 on D,G,B -> G3, C4, E4
        "hint": "Fret 5, strings 4, 3, and 2 (G, C, E)",
    },
    "D": {
        "mosaico_fret": 7,
        "mosaico_strings": [4, 3, 2],
        "mosaico_mask": 28,  # fret 7 on D,G,B -> A3, D4, F#4
        "hint": "Fret 7, strings 4, 3, and 2 (A, D, F#)",
    },
    "Am": {
        "mosaico_fret": 5,
        "mosaico_strings": [3, 2, 1],
        "mosaico_mask": 56,  # fret 5 on G,B,E -> C4, E4, A4
        "hint": "Fret 5, strings 3, 2, and 1 (C, E, A)",
    },
    "F": {
        "mosaico_fret": 10,
        "mosaico_strings": [4, 3, 2],
        "mosaico_mask": 28,  # fret 10 on D,G,B -> C4, F4, A4
        "hint": "Fret 10, strings 4, 3, and 2 (C, F, A)",
    },
}

# Built-in chorus melody (G major, guitar range E2..C6) so Perfect chorus supports note_range
DEFAULT_CHORUS_MELODY = [
    {"start_beat": 0.0, "duration_beats": 1.5, "sound": "G4"},
    {"start_beat": 1.5, "duration_beats": 0.5, "sound": "F#4"},
    {"start_beat": 2.0, "duration_beats": 1.0, "sound": "G4"},
    {"start_beat": 3.0, "duration_beats": 1.0, "sound": "B4"},
    {"start_beat": 4.0, "duration_beats": 1.5, "sound": "G4"},
    {"start_beat": 5.5, "duration_beats": 1.5, "sound": "E4"},
    {"start_beat": 7.0, "duration_beats": 1.0, "sound": "D4"},
    {"start_beat": 8.0, "duration_beats": 1.5, "sound": "E4"},
    {"start_beat": 9.5, "duration_beats": 1.5, "sound": "G4"},
    {"start_beat": 11.0, "duration_beats": 1.0, "sound": "C5"},
    {"start_beat": 12.0, "duration_beats": 1.0, "sound": "B4"},
    {"start_beat": 13.0, "duration_beats": 1.5, "sound": "A4"},
    {"start_beat": 14.5, "duration_beats": 1.5, "sound": "G4"},
]

DEFAULT_G_TO_C_PASSAGE = {
    "label": "G to C Drill",
    "bpm": 92,
    "bars": 2,
    "beats_per_bar": 4,
    "melody": [
        {"start_beat": 0.0, "duration_beats": 1.0, "sound": "G3"},
        {"start_beat": 1.0, "duration_beats": 1.0, "sound": "B3"},
        {"start_beat": 2.0, "duration_beats": 2.0, "sound": "D4"},
        {"start_beat": 4.0, "duration_beats": 1.0, "sound": "C4"},
        {"start_beat": 5.0, "duration_beats": 1.0, "sound": "E4"},
        {"start_beat": 6.0, "duration_beats": 2.0, "sound": "G4"},
    ],
    "chords": [
        {"start_beat": 0.0, "duration_beats": 4.0, "sound": "G"},
        {"start_beat": 4.0, "duration_beats": 4.0, "sound": "C"},
    ],
}

PASSAGE_LABELS = {
    "chorus": "Perfect · Chorus",
    "warmup": "Warmup",
    "test-g-to-c": "G to C Drill",
}


def pitch_number(note):
    """Return the MIDI pitch for an octave-qualified note name, if present."""
    if not isinstance(note, str):
        return None
    match = NOTE.fullmatch(note.strip())
    if match is None:
        return None
    pitch, accidental, octave = match.groups()
    return (int(octave) + 1) * 12 + PITCH_CLASSES[pitch.upper()] + ACCIDENTALS[accidental]


def midi_to_note(midi: int) -> str:
    return f"{NOTE_NAMES[midi % 12]}{(midi // 12) - 1}"


def frets_to_notes(frets: list[int]) -> list[str]:
    notes = []
    for idx, fret in enumerate(frets[:6]):
        if fret is not None and fret >= 0:
            notes.append(midi_to_note(STANDARD_TUNING_MIDI[idx] + int(fret)))
    return notes


def mask_and_fret_to_notes(fret: int, strings_mask: int) -> tuple[list[int], list[str], list[str]]:
    frets = []
    strings = []
    notes = []
    for idx in range(6):
        if strings_mask & (1 << idx):
            frets.append(int(fret))
            strings.append(STANDARD_TUNING_NAMES[idx])
            notes.append(midi_to_note(STANDARD_TUNING_MIDI[idx] + int(fret)))
        else:
            frets.append(-1)
    return frets, strings, notes


def chord_classes(chord: str) -> set[int] | None:
    if not isinstance(chord, str):
        return None
    if chord == "open":
        return {4, 9, 2, 7, 11}
    match = re.fullmatch(r"([A-G])([#b]?)(maj|m|7)?", chord.strip())
    if not match:
        return None
    letter, accidental, quality = match.groups()
    root = (PITCH_CLASSES[letter] + ACCIDENTALS[accidental]) % 12
    intervals = (0, 3, 7) if quality == "m" else (0, 4, 7)
    if quality == "7":
        intervals = intervals + (10,)
    return {(root + offset) % 12 for offset in intervals}


# Canonical lookup table for reverse chord recognition (prioritizes common triads)
_RECOGNITION_ORDER = (
    "G", "Em", "C", "D", "Am", "E", "A", "Dm", "F", "Bm",
    "G7", "C7", "D7", "A7", "E7", "open",
)
_CHORD_CLASS_TABLE = [(name, chord_classes(name)) for name in _RECOGNITION_ORDER]


def identify_chord(notes: list[str] | None) -> str | None:
    """Identify the closest standard guitar chord name from played note names."""
    if not notes:
        return None
    pitches = [pitch_number(n) for n in notes]
    valid = [p for p in pitches if p is not None]
    if not valid:
        return None
    pcs = {p % 12 for p in valid}
    if len(pcs) == 1:
        return notes[0]
    for name, target_pcs in _CHORD_CLASS_TABLE:
        if target_pcs and pcs == target_pcs:
            return name
    # Allow triad subset match if 3+ distinct pitch classes contain the triad
    best = None
    best_extra = 99
    for name, target_pcs in _CHORD_CLASS_TABLE:
        if target_pcs and target_pcs.issubset(pcs):
            extra = len(pcs - target_pcs)
            if extra < best_extra:
                best = name
                best_extra = extra
    if best and best_extra <= 1:
        return best
    return None


def chord_shape_info(chord: str) -> dict:
    """Return standard voicing + Mosaico one-fret shape metadata for a chord."""
    base = chord[:-3] if chord.endswith("maj") else chord
    frets = CHORD_VOICINGS.get(chord, CHORD_VOICINGS.get(base, [0, 0, 0, 0, 0, 0]))
    mosaico = MOSAICO_SHAPES.get(base)
    if mosaico:
        return {
            "frets": list(frets),
            "mosaico_fret": mosaico["mosaico_fret"],
            "mosaico_strings": list(mosaico["mosaico_strings"]),
            "mosaico_mask": mosaico["mosaico_mask"],
            "hint": mosaico["hint"],
        }
    active_strings = [6 - i for i, f in enumerate(frets) if f >= 0]
    active_mask = sum(1 << i for i, f in enumerate(frets) if f >= 0)
    return {
        "frets": list(frets),
        "mosaico_fret": max((f for f in frets if f >= 0), default=0),
        "mosaico_strings": active_strings,
        "mosaico_mask": active_mask,
        "hint": f"Voicing {frets}",
    }


@dataclass(frozen=True)
class ScoreEvent:
    start: float
    end: float
    sound: str


def number(value, label, minimum, maximum):
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not minimum <= value <= maximum:
        raise ValueError(f"{label} must be a number from {minimum} through {maximum}")
    return float(value)


def integer(value, label, minimum, maximum):
    if isinstance(value, bool) or not isinstance(value, int) or not minimum <= value <= maximum:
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
    """Guitar arrangement loaded from fixtures/geektar-score.example.json with rich defaults."""

    def __init__(self, title, bpm, beats_per_bar, passages):
        self.title = title
        self.bpm = bpm
        self.beats_per_bar = beats_per_bar
        self.passages = passages

    @classmethod
    def load(cls, path, enrich_defaults: bool = True):
        """Validate the score and its playable pitches before any tool calls."""
        data = json.loads(Path(path).read_text(encoding="utf-8"))
        return cls.from_dict(data, enrich_defaults=enrich_defaults)

    @classmethod
    def from_dict(cls, data: dict, enrich_defaults: bool = True):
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
            raw_melody = passage.get("melody", [])
            if enrich_defaults and passage_id == "chorus" and not raw_melody and bars == 4 and meter == 4:
                raw_melody = DEFAULT_CHORUS_MELODY
            melody = load_track(raw_melody, f"{passage_id} melody", bars * meter)
            chords = load_track(passage.get("chords", []), f"{passage_id} chords", bars * meter)
            if not melody and not chords:
                raise ValueError(f"{passage_id} needs at least one melody note or chord")
            label = passage.get("label") or PASSAGE_LABELS.get(passage_id) or passage_id.replace("-", " ").title()
            passages[passage_id] = {
                "label": label,
                "bars": bars,
                "bpm": tempo,
                "beats_per_bar": meter,
                "melody": melody,
                "chords": chords,
            }

        if enrich_defaults and "test-g-to-c" not in passages:
            d = DEFAULT_G_TO_C_PASSAGE
            passages["test-g-to-c"] = {
                "label": d["label"],
                "bars": d["bars"],
                "bpm": float(d["bpm"]),
                "beats_per_bar": d["beats_per_bar"],
                "melody": load_track(d["melody"], "test-g-to-c melody", d["bars"] * d["beats_per_bar"]),
                "chords": load_track(d["chords"], "test-g-to-c chords", d["bars"] * d["beats_per_bar"]),
            }

        return cls(data["title"], bpm, beats_per_bar, passages)

    @classmethod
    def default(cls):
        default_path = Path(__file__).resolve().parents[1] / "fixtures/geektar-score.example.json"
        if default_path.is_file():
            return cls.load(default_path, enrich_defaults=True)
        return cls.from_dict(
            {
                "title": "Perfect",
                "bpm": 120,
                "beats_per_bar": 4,
                "passages": {
                    "chorus": {
                        "bpm": 92,
                        "bars": 4,
                        "melody": DEFAULT_CHORUS_MELODY,
                        "chords": [
                            {"start_beat": 0, "duration_beats": 4, "sound": "G"},
                            {"start_beat": 4, "duration_beats": 4, "sound": "Em"},
                            {"start_beat": 8, "duration_beats": 4, "sound": "C"},
                            {"start_beat": 12, "duration_beats": 4, "sound": "D"},
                        ],
                    },
                    "warmup": {
                        "bars": 2,
                        "melody": [
                            {"start_beat": 0, "duration_beats": 1, "sound": "E4"},
                            {"start_beat": 1.5, "duration_beats": 0.5, "sound": "B3"},
                            {"start_beat": 3, "duration_beats": 1, "sound": "G3"},
                            {"start_beat": 4.5, "duration_beats": 1.5, "sound": "C4"},
                        ],
                        "chords": [
                            {"start_beat": 0, "duration_beats": 4, "sound": "Em"},
                            {"start_beat": 4, "duration_beats": 4, "sound": "C"},
                        ],
                    },
                    "test-g-to-c": DEFAULT_G_TO_C_PASSAGE,
                },
            },
            enrich_defaults=True,
        )

    def sections(self) -> list[dict]:
        """Return rich passage catalog for list_passages and UI rendering."""
        out = []
        for passage_id, passage in self.passages.items():
            meter = passage["beats_per_bar"]
            bar_targets = []
            for event in passage["chords"]:
                bar_num = math.floor(event.start / meter) + 1
                shape = chord_shape_info(event.sound)
                bar_targets.append({
                    "bar": bar_num,
                    "chord": event.sound,
                    "start_beat": event.start,
                    "duration_beats": event.end - event.start,
                    **shape,
                })
            melody_list = [
                {
                    "index": idx,
                    "bar": math.floor(ev.start / meter) + 1,
                    "start_beat": ev.start,
                    "duration_beats": ev.end - ev.start,
                    "note": ev.sound,
                }
                for idx, ev in enumerate(passage["melody"], 1)
            ]
            out.append({
                "passage_id": passage_id,
                "label": passage["label"],
                "bpm": int(passage["bpm"]) if float(passage["bpm"]).is_integer() else passage["bpm"],
                "beats_per_bar": meter,
                "bars": passage["bars"],
                "chords": [ev.sound for ev in passage["chords"]],
                "melody_notes": len(passage["melody"]),
                "chord_events": len(passage["chords"]),
                "bar_targets": bar_targets,
                "melody": melody_list,
            })
        return out

    def select(self, passage_id, note_range=None, bar_range=None, speed=1, repeats=1, practice=False):
        """Return a timed playback plan with section-relative bars and millisecond offsets."""
        if not isinstance(passage_id, str) or passage_id not in self.passages:
            raise ValueError(f"Choose a passage from {', '.join(self.passages)}")
        if note_range is not None and bar_range is not None:
            raise ValueError("Pass either note_range or bar_range, not both")
        speed = number(speed, "speed", 0.25, 4)
        repeats = integer(repeats, "repeats", 1, 16)
        passage = self.passages[passage_id]
        meter = passage["beats_per_bar"]
        melody = passage["melody"]
        # In practice mode always cue/score chords; in listen mode use melody if note_range given,
        # or chords if bar_range given (or melody if no chords), wait: if note_range is given -> melody;
        # if bar_range is given in listen mode and chords exist -> chords (or melody if chords empty).
        if practice:
            track = "chords"
        elif note_range is not None:
            track = "melody"
        elif bar_range is not None and passage["chords"]:
            track = "chords"
        else:
            track = "melody" if melody else "chords"

        events = passage[track]
        if not events:
            raise ValueError(f"{passage_id} has no {track} track")
        if note_range is not None and not melody:
            raise ValueError(f"{passage_id} has no melody to select by note. Choose a bar.")

        first_bar, last_bar = 1, passage["bars"]
        selected_notes = None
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
                item = {
                    "at_ms": at_ms,
                    "duration_ms": max(1, end_ms - at_ms),
                    "chord": event.sound,
                    "sound": event.sound,
                    "kind": "note" if track == "melody" else "chord",
                    "bar": math.floor(onset / meter) + 1,
                }
                if track == "chords":
                    item.update(chord_shape_info(event.sound))
                timed.append(item)

        # Also always build bar chord targets for the selected bar_range
        chord_targets = []
        bar_start_beat = (first_bar - 1) * meter
        bar_end_beat = last_bar * meter
        for ev in passage["chords"]:
            if ev.start < bar_end_beat and ev.end > bar_start_beat:
                onset = max(ev.start, bar_start_beat)
                at_ms = round((onset - bar_start_beat) * ms_per_beat)
                end_ms = round((min(ev.end, bar_end_beat) - bar_start_beat) * ms_per_beat)
                chord_targets.append({
                    "bar": math.floor(onset / meter) + 1,
                    "at_ms": at_ms,
                    "duration_ms": max(1, end_ms - at_ms),
                    "chord": ev.sound,
                    **chord_shape_info(ev.sound),
                })

        return {
            "passage_id": passage_id,
            "label": passage["label"],
            "bar_range": [first_bar, last_bar],
            "note_range": list(note_range) if note_range is not None else None,
            "track": track,
            "bpm": int(passage["bpm"]) if float(passage["bpm"]).is_integer() else passage["bpm"],
            "speed": speed,
            "repeats": repeats,
            "beat_ms": round(ms_per_beat),
            "beats_per_bar": meter,
            "duration_ms": max(1, round(span * repeats * ms_per_beat)),
            "events": timed,
            "targets": chord_targets,
        }
