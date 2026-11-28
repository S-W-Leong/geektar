import type { Passage } from './types';

/**
 * Standard 6-string guitar tuning matching pods/common/airguitar_proto.h:
 * index 0 = bit 0 = String 6 = Low E (E2, 82.41 Hz)
 * index 1 = bit 1 = String 5 = A2 (110.00 Hz)
 * index 2 = bit 2 = String 4 = D3 (146.83 Hz)
 * index 3 = bit 3 = String 3 = G3 (196.00 Hz)
 * index 4 = bit 4 = String 2 = B3 (246.94 Hz)
 * index 5 = bit 5 = String 1 = High e (E4, 329.63 Hz)
 */
export const STRING_OPEN_HZ = [82.41, 110.0, 146.83, 196.0, 246.94, 329.63] as const;
export const STRING_OPEN_MIDI = [40, 45, 50, 55, 59, 64] as const;
export const STRING_NAMES = ['E2', 'A2', 'D3', 'G3', 'B3', 'E4'] as const;
export const STRING_SHORT = ['E', 'A', 'D', 'G', 'B', 'e'] as const;
export const MAX_FRET = 20;

const PITCH_NAMES = ['C', 'C#', 'D', 'D#', 'E', 'F', 'F#', 'G', 'G#', 'A', 'A#', 'B'] as const;
const PITCH_CLASSES: Record<string, number> = {
  C: 0,
  D: 2,
  E: 4,
  F: 5,
  G: 7,
  A: 9,
  B: 11,
};

export interface ChordDefinition {
  name: string;
  label: string;
  /** Standard 6-string fingering [E2, A2, D3, G3, B3, E4]; -1 = muted */
  frets: [number, number, number, number, number, number];
  /** ESP-Mosaico single-fret demo shape (from docs/GEEKTAR_COACH_PROMPT.md) */
  mosaicoFret: number;
  mosaicoMask: number;
  mosaicoHint: string;
}

export const CHORD_LIBRARY: Record<string, ChordDefinition> = {
  G: {
    name: 'G',
    label: 'G major',
    frets: [3, 2, 0, 0, 0, 3],
    mosaicoFret: 0,
    mosaicoMask: 0b011100, // D3, G3, B3 (strings 4, 3, 2) -> G triad at fret 0
    mosaicoHint: 'Fret 0 · strings 4, 3, 2',
  },
  Em: {
    name: 'Em',
    label: 'E minor',
    frets: [0, 2, 2, 0, 0, 0],
    mosaicoFret: 0,
    mosaicoMask: 0b111000, // G3, B3, E4 (strings 3, 2, 1) -> Em triad at fret 0
    mosaicoHint: 'Fret 0 · strings 3, 2, 1',
  },
  C: {
    name: 'C',
    label: 'C major',
    frets: [-1, 3, 2, 0, 1, 0],
    mosaicoFret: 5,
    mosaicoMask: 0b011100, // fret 5 strings 4, 3, 2 -> G3, C4, E4 (C major triad)
    mosaicoHint: 'Fret 5 · strings 4, 3, 2',
  },
  D: {
    name: 'D',
    label: 'D major',
    frets: [-1, -1, 0, 2, 3, 2],
    mosaicoFret: 7,
    mosaicoMask: 0b011100, // fret 7 strings 4, 3, 2 -> A3, D4, F#4 (D major triad)
    mosaicoHint: 'Fret 7 · strings 4, 3, 2',
  },
  Am: {
    name: 'Am',
    label: 'A minor',
    frets: [-1, 0, 2, 2, 1, 0],
    mosaicoFret: 5,
    mosaicoMask: 0b111000, // fret 5 strings 3, 2, 1 -> C4, E4, A4 (Am triad)
    mosaicoHint: 'Fret 5 · strings 3, 2, 1',
  },
  A: {
    name: 'A',
    label: 'A major',
    frets: [-1, 0, 2, 2, 2, 0],
    mosaicoFret: 2,
    mosaicoMask: 0b011100,
    mosaicoHint: 'Fret 2 · strings 4, 3, 2',
  },
  E: {
    name: 'E',
    label: 'E major',
    frets: [0, 2, 2, 1, 0, 0],
    mosaicoFret: 9,
    mosaicoMask: 0b011100,
    mosaicoHint: 'Fret 9 · strings 4, 3, 2',
  },
  Dm: {
    name: 'Dm',
    label: 'D minor',
    frets: [-1, -1, 0, 2, 3, 1],
    mosaicoFret: 10,
    mosaicoMask: 0b111000,
    mosaicoHint: 'Fret 10 · strings 3, 2, 1',
  },
  F: {
    name: 'F',
    label: 'F major',
    frets: [1, 3, 3, 2, 1, 1],
    mosaicoFret: 10,
    mosaicoMask: 0b011100,
    mosaicoHint: 'Fret 10 · strings 4, 3, 2',
  },
  Bm: {
    name: 'Bm',
    label: 'B minor',
    frets: [-1, 2, 4, 4, 3, 2],
    mosaicoFret: 7,
    mosaicoMask: 0b111000,
    mosaicoHint: 'Fret 7 · strings 3, 2, 1',
  },
  G7: {
    name: 'G7',
    label: 'G7',
    frets: [3, 2, 0, 0, 0, 1],
    mosaicoFret: 0,
    mosaicoMask: 0b011100,
    mosaicoHint: 'Fret 0 · strings 4, 3, 2',
  },
  C7: {
    name: 'C7',
    label: 'C7',
    frets: [-1, 3, 2, 3, 1, 0],
    mosaicoFret: 5,
    mosaicoMask: 0b011100,
    mosaicoHint: 'Fret 5 · strings 4, 3, 2',
  },
  D7: {
    name: 'D7',
    label: 'D7',
    frets: [-1, -1, 0, 2, 1, 2],
    mosaicoFret: 7,
    mosaicoMask: 0b011100,
    mosaicoHint: 'Fret 7 · strings 4, 3, 2',
  },
  E7: {
    name: 'E7',
    label: 'E7',
    frets: [0, 2, 0, 1, 0, 0],
    mosaicoFret: 0,
    mosaicoMask: 0b111000,
    mosaicoHint: 'Fret 0 · strings 3, 2, 1',
  },
  A7: {
    name: 'A7',
    label: 'A7',
    frets: [-1, 0, 2, 0, 2, 0],
    mosaicoFret: 2,
    mosaicoMask: 0b011100,
    mosaicoHint: 'Fret 2 · strings 4, 3, 2',
  },
  open: {
    name: 'open',
    label: 'Open strings',
    frets: [0, 0, 0, 0, 0, 0],
    mosaicoFret: 0,
    mosaicoMask: 0b111111,
    mosaicoHint: 'Fret 0 · all strings',
  },
};

export const QUICK_CHORD_PADS = ['G', 'Em', 'C', 'D', 'Am'] as const;

export const DEFAULT_PASSAGES: Passage[] = [
  {
    passage_id: 'chorus',
    label: 'Perfect · Chorus',
    subtitle: '4 bars · G → Em → C → D at 92 BPM',
    bpm: 92,
    beats_per_bar: 4,
    bars: 4,
    chords: [
      { bar: 1, start_beat: 0, duration_beats: 4, sound: 'G' },
      { bar: 2, start_beat: 4, duration_beats: 4, sound: 'Em' },
      { bar: 3, start_beat: 8, duration_beats: 4, sound: 'C' },
      { bar: 4, start_beat: 12, duration_beats: 4, sound: 'D' },
    ],
    melody: [
      { start_beat: 0, duration_beats: 1, sound: 'B3' },
      { start_beat: 1, duration_beats: 1, sound: 'D4' },
      { start_beat: 2, duration_beats: 2, sound: 'G4' },
      { start_beat: 4, duration_beats: 1, sound: 'E4' },
      { start_beat: 5, duration_beats: 1, sound: 'D4' },
      { start_beat: 6, duration_beats: 2, sound: 'B3' },
      { start_beat: 8, duration_beats: 1, sound: 'C4' },
      { start_beat: 9, duration_beats: 1, sound: 'E4' },
      { start_beat: 10, duration_beats: 2, sound: 'G4' },
      { start_beat: 12, duration_beats: 1, sound: 'F#4' },
      { start_beat: 13, duration_beats: 1, sound: 'E4' },
      { start_beat: 14, duration_beats: 2, sound: 'D4' },
    ],
  },
  {
    passage_id: 'warmup',
    label: 'Warmup',
    subtitle: '2 bars · Em → C open-string transition at 120 BPM',
    bpm: 120,
    beats_per_bar: 4,
    bars: 2,
    chords: [
      { bar: 1, start_beat: 0, duration_beats: 4, sound: 'Em' },
      { bar: 2, start_beat: 4, duration_beats: 4, sound: 'C' },
    ],
    melody: [
      { start_beat: 0, duration_beats: 1, sound: 'E4' },
      { start_beat: 1.5, duration_beats: 0.5, sound: 'B3' },
      { start_beat: 3, duration_beats: 1, sound: 'G3' },
      { start_beat: 4.5, duration_beats: 1.5, sound: 'C4' },
    ],
  },
  {
    passage_id: 'test-g-to-c',
    label: 'G to C Drill',
    subtitle: '2 bars · G → C chord switch at 120 BPM',
    bpm: 120,
    beats_per_bar: 4,
    bars: 2,
    chords: [
      { bar: 1, start_beat: 0, duration_beats: 4, sound: 'G' },
      { bar: 2, start_beat: 4, duration_beats: 4, sound: 'C' },
    ],
    melody: [],
  },
];

export function stringFreqHz(stringIdx: number, fret: number): number {
  const clamped = Math.max(0, Math.min(MAX_FRET, fret));
  return STRING_OPEN_HZ[stringIdx] * Math.pow(2, clamped / 12);
}

export function noteNameForStringFret(stringIdx: number, fret: number): string {
  const midi = STRING_OPEN_MIDI[stringIdx] + Math.max(0, Math.min(MAX_FRET, fret));
  const name = PITCH_NAMES[midi % 12];
  const octave = Math.floor(midi / 12) - 1;
  return `${name}${octave}`;
}

export function noteToMidi(note: string): number | null {
  const m = /^([A-Ga-g])([#bs]?)([0-7])$/.exec(note.trim());
  if (!m) return null;
  const pc = PITCH_CLASSES[m[1].toUpperCase()];
  if (pc === undefined) return null;
  const acc = m[2] === '#' || m[2] === 's' ? 1 : m[2] === 'b' ? -1 : 0;
  const oct = Number(m[3]);
  return (oct + 1) * 12 + pc + acc;
}

export function noteToFreqHz(note: string): number | null {
  const midi = noteToMidi(note);
  if (midi === null) return null;
  return 440 * Math.pow(2, (midi - 69) / 12);
}

export function fretsForMask(fret: number, mask: number): number[] {
  const f = Math.max(0, Math.min(MAX_FRET, fret));
  return Array.from({ length: 6 }, (_, i) => ((mask & (1 << i)) !== 0 ? f : -1));
}

export function notesForFrets(frets: number[]): string[] {
  const out: string[] = [];
  for (let i = 0; i < 6; i++) {
    const f = frets[i];
    if (typeof f === 'number' && f >= 0) {
      out.push(noteNameForStringFret(i, f));
    }
  }
  return out;
}

export function maskFromFrets(frets: number[]): number {
  let mask = 0;
  for (let i = 0; i < 6; i++) {
    if (typeof frets[i] === 'number' && frets[i] >= 0) {
      mask |= 1 << i;
    }
  }
  return mask;
}

export function chordPitchClasses(chordName: string): Set<number> | null {
  const normalized = chordName.replace(/maj$/i, '');
  const m = /^([A-G])(m|7)?$/.exec(normalized);
  if (!m) return null;
  const root = PITCH_CLASSES[m[1]];
  if (root === undefined) return null;
  const intervals = m[2] === 'm' ? [0, 3, 7] : m[2] === '7' ? [0, 4, 7, 10] : [0, 4, 7];
  return new Set(intervals.map((i) => (root + i) % 12));
}

export function detectChordFromNotes(notes: string[]): string | undefined {
  const pcs = new Set<number>();
  for (const n of notes) {
    const midi = noteToMidi(n);
    if (midi !== null) pcs.add(midi % 12);
  }
  if (pcs.size < 2) return undefined;
  const candidates = ['G', 'Em', 'C', 'D', 'Am', 'A', 'E', 'Dm', 'F', 'Bm', 'G7', 'C7', 'D7', 'E7', 'A7'];
  for (const cand of candidates) {
    const expected = chordPitchClasses(cand);
    if (!expected) continue;
    if (expected.size === pcs.size && [...expected].every((p) => pcs.has(p))) {
      return cand;
    }
  }
  return undefined;
}

export function lookupChord(name: string): ChordDefinition | undefined {
  if (CHORD_LIBRARY[name]) return CHORD_LIBRARY[name];
  const cleaned = name.replace(/maj$/i, '');
  return CHORD_LIBRARY[cleaned];
}
