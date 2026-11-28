export const LIVE_MODEL = 'models/gemini-3.8-live-extended-thinking';
export const LIVE_THINKING_LEVEL = 'low';
export const MCP_PROTOCOL_VERSION = '2025-11-25';

export const MCP_TOOL_NAMES = [
  'list_passages',
  'start_practice',
  'review_take',
  'airguitar_read_notes',
  'airguitar_play_example',
  'get_live_state',
] as const;

export function getEnv(name: string): string | undefined {
  const g = globalThis as unknown as {
    process?: { env?: Record<string, string | undefined> };
  };
  return g.process?.env?.[name];
}

export const CORS_HEADERS: Record<string, string> = {
  'Access-Control-Allow-Origin': '*',
  'Access-Control-Allow-Methods': 'GET, POST, OPTIONS',
  'Access-Control-Allow-Headers':
    'Content-Type, Accept, Authorization, Mcp-Session-Id, X-Geektar-Upstream, X-Geektar-Upstream-Auth',
  'Access-Control-Expose-Headers': 'Mcp-Session-Id',
};

export function jsonResponse(
  body: unknown,
  status = 200,
  extraHeaders: Record<string, string> = {},
): Response {
  return new Response(JSON.stringify(body), {
    status,
    headers: {
      'Content-Type': 'application/json; charset=utf-8',
      ...CORS_HEADERS,
      ...extraHeaders,
    },
  });
}

export function optionsResponse(): Response {
  return new Response(null, { status: 204, headers: CORS_HEADERS });
}

/* ---- Guitar Theory & Score Data (aligned with #55) ---- */

const OPEN_MIDI = [40, 45, 50, 55, 59, 64] as const; // E2, A2, D3, G3, B3, E4
const STRING_NAMES = ['E2', 'A2', 'D3', 'G3', 'B3', 'E4'] as const;
const NOTE_NAMES = ['C', 'C#', 'D', 'D#', 'E', 'F', 'F#', 'G', 'G#', 'A', 'A#', 'B'] as const;
const PITCH_CLASSES: Record<string, number> = {
  C: 0,
  D: 2,
  E: 4,
  F: 5,
  G: 7,
  A: 9,
  B: 11,
};

export const CHORD_VOICINGS: Record<string, number[]> = {
  G: [3, 2, 0, 0, 0, 3],
  Gmaj: [3, 2, 0, 0, 0, 3],
  Em: [0, 2, 2, 0, 0, 0],
  E: [0, 2, 2, 1, 0, 0],
  Emaj: [0, 2, 2, 1, 0, 0],
  C: [-1, 3, 2, 0, 1, 0],
  Cmaj: [-1, 3, 2, 0, 1, 0],
  D: [-1, -1, 0, 2, 3, 2],
  Dmaj: [-1, -1, 0, 2, 3, 2],
  Dm: [-1, -1, 0, 2, 3, 1],
  Am: [-1, 0, 2, 2, 1, 0],
  A: [-1, 0, 2, 2, 2, 0],
  Amaj: [-1, 0, 2, 2, 2, 0],
  F: [1, 3, 3, 2, 1, 1],
  Fmaj: [1, 3, 3, 2, 1, 1],
  Bm: [-1, 2, 4, 4, 3, 2],
  E7: [0, 2, 0, 1, 0, 0],
  A7: [-1, 0, 2, 0, 2, 0],
  G7: [3, 2, 0, 0, 0, 1],
  D7: [-1, -1, 0, 2, 1, 2],
  C7: [-1, 3, 2, 3, 1, 0],
  open: [0, 0, 0, 0, 0, 0],
};

export const MOSAICO_HINTS: Record<
  string,
  { fret: number; strings: number[]; mask: number; hint: string }
> = {
  G: { fret: 0, strings: [4, 3, 2], mask: 28, hint: 'fret 0, strings 4, 3, and 2' },
  Em: { fret: 0, strings: [3, 2, 1], mask: 56, hint: 'fret 0, strings 3, 2, and 1' },
  C: { fret: 5, strings: [4, 3, 2], mask: 28, hint: 'fret 5, strings 4, 3, and 2' },
  D: { fret: 7, strings: [4, 3, 2], mask: 28, hint: 'fret 7, strings 4, 3, and 2' },
  Am: { fret: 5, strings: [3, 2, 1], mask: 56, hint: 'fret 5, strings 3, 2, and 1' },
};

export interface ScoreEvent {
  start_beat: number;
  duration_beats: number;
  sound: string;
}

export interface PassageDef {
  passage_id: string;
  label: string;
  description: string;
  bpm: number;
  beats_per_bar: number;
  bars: number;
  chords: ScoreEvent[];
  melody: ScoreEvent[];
}

export const SCORE_TITLE = 'Perfect';

export const PASSAGES: Record<string, PassageDef> = {
  chorus: {
    passage_id: 'chorus',
    label: 'Perfect · Chorus',
    description: 'Four-bar chorus progression (G → Em → C → D) with chords and playable melody.',
    bpm: 92,
    beats_per_bar: 4,
    bars: 4,
    chords: [
      { start_beat: 0, duration_beats: 4, sound: 'G' },
      { start_beat: 4, duration_beats: 4, sound: 'Em' },
      { start_beat: 8, duration_beats: 4, sound: 'C' },
      { start_beat: 12, duration_beats: 4, sound: 'D' },
    ],
    melody: [
      { start_beat: 0, duration_beats: 1, sound: 'G4' },
      { start_beat: 1, duration_beats: 1, sound: 'A4' },
      { start_beat: 2, duration_beats: 1, sound: 'B4' },
      { start_beat: 3, duration_beats: 1, sound: 'B4' },
      { start_beat: 4, duration_beats: 1, sound: 'B4' },
      { start_beat: 5, duration_beats: 1, sound: 'A4' },
      { start_beat: 6, duration_beats: 2, sound: 'G4' },
      { start_beat: 8, duration_beats: 1, sound: 'E4' },
      { start_beat: 9, duration_beats: 1, sound: 'G4' },
      { start_beat: 10, duration_beats: 2, sound: 'A4' },
      { start_beat: 12, duration_beats: 1, sound: 'A4' },
      { start_beat: 13, duration_beats: 1, sound: 'G4' },
      { start_beat: 14, duration_beats: 2, sound: 'F#4' },
    ],
  },
  warmup: {
    passage_id: 'warmup',
    label: 'Warmup',
    description: 'Two-bar Em → C warmup with four single-note melody cues.',
    bpm: 120,
    beats_per_bar: 4,
    bars: 2,
    chords: [
      { start_beat: 0, duration_beats: 4, sound: 'Em' },
      { start_beat: 4, duration_beats: 4, sound: 'C' },
    ],
    melody: [
      { start_beat: 0, duration_beats: 1, sound: 'E4' },
      { start_beat: 1.5, duration_beats: 0.5, sound: 'B3' },
      { start_beat: 3, duration_beats: 1, sound: 'G3' },
      { start_beat: 4.5, duration_beats: 1.5, sound: 'C4' },
    ],
  },
  'test-g-to-c': {
    passage_id: 'test-g-to-c',
    label: 'G to C Drill',
    description: 'Two-bar transition drill practicing the fret 0 (G) to fret 5 (C) shift.',
    bpm: 92,
    beats_per_bar: 4,
    bars: 2,
    chords: [
      { start_beat: 0, duration_beats: 4, sound: 'G' },
      { start_beat: 4, duration_beats: 4, sound: 'C' },
    ],
    melody: [
      { start_beat: 0, duration_beats: 1, sound: 'G3' },
      { start_beat: 1, duration_beats: 1, sound: 'B3' },
      { start_beat: 2, duration_beats: 2, sound: 'D4' },
      { start_beat: 4, duration_beats: 1, sound: 'C4' },
      { start_beat: 5, duration_beats: 1, sound: 'E4' },
      { start_beat: 6, duration_beats: 2, sound: 'G4' },
    ],
  },
};

export function resolvePassageId(raw?: string): string {
  const key = (raw || 'chorus').trim().toLowerCase();
  if (key === 'perfect' || key === 'perfect-chorus' || key === 'perfect_chorus') {
    return 'chorus';
  }
  if (key === 'g-to-c' || key === 'g_to_c' || key === 'drill') {
    return 'test-g-to-c';
  }
  return key in PASSAGES ? key : raw || 'chorus';
}

export function midiToNoteName(midi: number): string {
  const pc = ((midi % 12) + 12) % 12;
  const octave = Math.floor(midi / 12) - 1;
  return `${NOTE_NAMES[pc]}${octave}`;
}

export function pitchNumber(note: string): number | null {
  const m = /^([A-Ga-g])([#bs]?)([1-6])$/.exec(note.trim());
  if (!m) return null;
  const letter = m[1].toUpperCase();
  const acc = m[2] === '#' || m[2] === 's' ? 1 : m[2] === 'b' ? -1 : 0;
  const octave = Number(m[3]);
  return (octave + 1) * 12 + PITCH_CLASSES[letter] + acc;
}

export function chordPitchClasses(chord: string): Set<number> | null {
  const m = /^([A-G])(maj|m|7)?$/.exec(chord.trim());
  if (!m) return null;
  const root = PITCH_CLASSES[m[1]];
  const quality = m[2] || '';
  const intervals = quality === 'm' ? [0, 3, 7] : quality === '7' ? [0, 4, 7, 10] : [0, 4, 7];
  return new Set(intervals.map((i) => (root + i) % 12));
}

export function fretsToNotes(frets: number[]): string[] {
  const out: string[] = [];
  for (let i = 0; i < Math.min(6, frets.length); i++) {
    const f = frets[i];
    if (typeof f === 'number' && f >= 0 && f <= 20) {
      out.push(midiToNoteName(OPEN_MIDI[i] + f));
    }
  }
  return out;
}

export function maskToStringNames(mask: number): string[] {
  return STRING_NAMES.filter((_, idx) => (mask & (1 << idx)) !== 0);
}

export function maskAndFretToFrets(fret: number, mask: number): number[] {
  const clamped = Math.max(0, Math.min(20, Math.round(fret)));
  return OPEN_MIDI.map((_, idx) => ((mask & (1 << idx)) !== 0 ? clamped : -1));
}

export function inferChordFromNotes(notes: string[]): string | null {
  const pcs = new Set<number>();
  for (const n of notes) {
    const p = pitchNumber(n);
    if (p !== null) pcs.add(p % 12);
  }
  if (pcs.size === 0) return null;
  for (const name of ['G', 'Em', 'C', 'D', 'Am', 'A', 'E', 'F', 'Dm', 'Bm', 'G7', 'C7', 'D7', 'E7', 'A7']) {
    const target = chordPitchClasses(name);
    if (!target) continue;
    if (pcs.size === target.size && [...pcs].every((p) => target.has(p))) {
      return name;
    }
  }
  return null;
}

export interface TimedTarget {
  bar: number;
  at_ms: number;
  duration_ms: number;
  chord: string;
  hint: string;
  frets: number[];
  mosaico_fret: number;
  mosaico_strings: number[];
  notes: string[];
}

export interface PlaybackEvent {
  at_ms: number;
  duration_ms: number;
  sound: string;
  bar: number;
  kind: 'chord' | 'note';
}

export interface PracticePlan {
  passage_id: string;
  label: string;
  bar_range: [number, number];
  note_range: [number, number] | null;
  track: 'chords' | 'melody';
  bpm: number;
  speed: number;
  repeats: number;
  beat_ms: number;
  beats_per_bar: number;
  duration_ms: number;
  targets: TimedTarget[];
  playback_events: PlaybackEvent[];
}

function buildPassagePayload(p: PassageDef) {
  const meter = p.beats_per_bar;
  return {
    passage_id: p.passage_id,
    label: p.label,
    title: p.label,
    description: p.description,
    bpm: p.bpm,
    beats_per_bar: meter,
    bars: p.bars,
    chords: p.chords.map((c) => c.sound),
    melody_notes: p.melody.length,
    chord_events: p.chords.length,
    bar_targets: p.chords.map((c) => {
      const m = MOSAICO_HINTS[c.sound];
      return {
        bar: Math.floor(c.start_beat / meter) + 1,
        chord: c.sound,
        frets: CHORD_VOICINGS[c.sound] ?? [0, 0, 0, 0, 0, 0],
        mosaico_fret: m?.fret ?? 0,
        mosaico_strings: m?.strings ?? [4, 3, 2],
        mosaico_mask: m?.mask ?? 28,
        hint: m?.hint ?? `play ${c.sound}`,
      };
    }),
    melody: p.melody.map((n, idx) => ({
      index: idx + 1,
      bar: Math.floor(n.start_beat / meter) + 1,
      start_beat: n.start_beat,
      duration_beats: n.duration_beats,
      note: n.sound,
    })),
  };
}

export function selectPassagePlan(opts: {
  passage_id?: string;
  mode?: 'catalog' | 'listen' | 'practice';
  bar_range?: [number, number] | null;
  note_range?: [number, number] | null;
  speed?: number;
  repeats?: number;
}): PracticePlan {
  const passageId = resolvePassageId(opts.passage_id);
  const passage = PASSAGES[passageId];
  if (!passage) {
    throw new Error(`Choose a passage from ${Object.keys(PASSAGES).join(', ')}`);
  }
  if (opts.note_range && opts.bar_range) {
    throw new Error('Pass either note_range or bar_range, not both.');
  }
  const speed = typeof opts.speed === 'number' ? opts.speed : 1;
  if (!(speed >= 0.25 && speed <= 4)) {
    throw new Error('speed must be a number from 0.25 through 4');
  }
  const repeats = typeof opts.repeats === 'number' ? Math.round(opts.repeats) : 1;
  if (!(repeats >= 1 && repeats <= 16)) {
    throw new Error('repeats must be an integer from 1 through 16');
  }
  const isPractice = (opts.mode ?? 'practice') === 'practice';
  if (isPractice && repeats !== 1) {
    throw new Error('Use repeats only in listen mode.');
  }

  const meter = passage.beats_per_bar;
  const track: 'chords' | 'melody' =
    isPractice
      ? 'chords'
      : opts.note_range
        ? 'melody'
        : passage.melody.length > 0 && opts.mode === 'listen' && passage.chords.length === 0
          ? 'melody'
          : 'chords';

  let firstBar = 1;
  let lastBar = passage.bars;

  if (opts.bar_range) {
    const [b1, b2] = opts.bar_range;
    if (b1 < 1 || b2 > passage.bars || b2 < b1) {
      throw new Error(`bar_range must be within [1, ${passage.bars}] in ascending order.`);
    }
    firstBar = Math.round(b1);
    lastBar = Math.round(b2);
  }

  let startBeat = (firstBar - 1) * meter;
  let endBeat = lastBar * meter;
  let selectedEvents = passage[track];

  if (opts.note_range) {
    if (passage.melody.length === 0) {
      throw new Error(`${passageId} has no melody to select by note. Choose a bar.`);
    }
    const [n1, n2] = opts.note_range;
    if (n1 < 1 || n2 > passage.melody.length || n2 < n1) {
      throw new Error(`note_range must be within [1, ${passage.melody.length}] in ascending order.`);
    }
    const slice = passage.melody.slice(n1 - 1, n2);
    firstBar = Math.floor(slice[0].start_beat / meter) + 1;
    lastBar = Math.floor(slice[slice.length - 1].start_beat / meter) + 1;
    if (!isPractice) {
      selectedEvents = slice;
      startBeat = slice[0].start_beat;
      endBeat = Math.max(...slice.map((e) => e.start_beat + e.duration_beats));
    } else {
      startBeat = (firstBar - 1) * meter;
      endBeat = lastBar * meter;
      selectedEvents = passage.chords.filter(
        (e) => e.start_beat < endBeat && e.start_beat + e.duration_beats > startBeat,
      );
    }
  } else if (track === 'chords') {
    selectedEvents = passage.chords.filter(
      (e) => e.start_beat < endBeat && e.start_beat + e.duration_beats > startBeat,
    );
  } else {
    selectedEvents = passage.melody.filter((e) => e.start_beat >= startBeat && e.start_beat < endBeat);
  }

  if (selectedEvents.length === 0) {
    throw new Error(`Selected bars have no events in the ${track} track.`);
  }

  const msPerBeat = 60000 / (passage.bpm * speed);
  const span = endBeat - startBeat;
  const playbackEvents: PlaybackEvent[] = [];
  const targets: TimedTarget[] = [];

  for (let rep = 0; rep < repeats; rep++) {
    for (const ev of selectedEvents) {
      const onset = Math.max(ev.start_beat, startBeat);
      const offset = rep * span + onset - startBeat;
      const at_ms = Math.round(offset * msPerBeat);
      const end_ms = Math.round(
        (rep * span + Math.min(ev.start_beat + ev.duration_beats, endBeat) - startBeat) * msPerBeat,
      );
      const duration_ms = Math.max(1, end_ms - at_ms);
      const bar = Math.floor(onset / meter) + 1;
      const isChord = ev.sound in CHORD_VOICINGS;
      playbackEvents.push({
        at_ms,
        duration_ms,
        sound: ev.sound,
        bar,
        kind: isChord ? 'chord' : 'note',
      });
      if (rep === 0 && isChord) {
        const frets = CHORD_VOICINGS[ev.sound];
        const m = MOSAICO_HINTS[ev.sound];
        targets.push({
          bar,
          at_ms,
          duration_ms,
          chord: ev.sound,
          hint: m?.hint ?? `play ${ev.sound}`,
          frets,
          mosaico_fret: m?.fret ?? 0,
          mosaico_strings: m?.strings ?? [4, 3, 2],
          notes: fretsToNotes(frets),
        });
      }
    }
  }

  // Ensure bar chord targets are always populated even if listen selected melody notes
  if (targets.length === 0) {
    const barStart = (firstBar - 1) * meter;
    const barEnd = lastBar * meter;
    for (const c of passage.chords) {
      if (c.start_beat < barEnd && c.start_beat + c.duration_beats > barStart) {
        const frets = CHORD_VOICINGS[c.sound] ?? [0, 0, 0, 0, 0, 0];
        const m = MOSAICO_HINTS[c.sound];
        targets.push({
          bar: Math.floor(c.start_beat / meter) + 1,
          at_ms: Math.round(Math.max(0, c.start_beat - barStart) * msPerBeat),
          duration_ms: Math.round(c.duration_beats * msPerBeat),
          chord: c.sound,
          hint: m?.hint ?? `play ${c.sound}`,
          frets,
          mosaico_fret: m?.fret ?? 0,
          mosaico_strings: m?.strings ?? [4, 3, 2],
          notes: fretsToNotes(frets),
        });
      }
    }
  }

  return {
    passage_id: passage.passage_id,
    label: passage.label,
    bar_range: [firstBar, lastBar],
    note_range: opts.note_range ?? null,
    track,
    bpm: passage.bpm,
    speed,
    repeats,
    beat_ms: Math.round(msPerBeat),
    beats_per_bar: meter,
    duration_ms: Math.max(1, Math.round(span * repeats * msPerBeat)),
    targets,
    playback_events: playbackEvents,
  };
}

/* ---- Warm In-Memory Session Store (Standalone Vercel Engine) ---- */

export interface ClientStroke {
  seq?: number;
  bar?: number;
  at_ms: number;
  chord?: string;
  played_chord?: string;
  notes?: string[];
  frets?: number[];
  fret?: number;
  strings_mask?: number;
  strings?: string[];
  direction?: 'down' | 'up';
  strength?: number;
  calibrated?: boolean;
}

export interface EvaluatedStroke {
  seq: number;
  bar: number;
  at_ms: number;
  timing_offset_ms: number | null;
  timing_label: 'on_beat' | 'early' | 'late';
  expected_chord: string | null;
  played_chord: string | null;
  matches_expected_chord: boolean | null;
  fret: number;
  frets: number[];
  strings: string[];
  notes: string[];
  direction: 'down' | 'up';
  strength: number;
  calibrated: boolean;
}

export interface BarSummary {
  bar: number;
  expected_chord: string;
  played_chord: string | null;
  matched: boolean;
  timing_offset_ms: number | null;
  strength: number | null;
}

export interface TakeRecord {
  take_id: string;
  take_number: number;
  created_at: string;
  since_seq: number;
  plan: PracticePlan;
  status: 'recording' | 'complete' | 'no_input';
  strokes: EvaluatedStroke[];
  bar_summary: BarSummary[];
  matched_bars: number;
  total_bars: number;
  accuracy_pct: number;
  verdict: 'clean' | 'needs_retry' | 'no_input' | 'in_progress';
  coaching_cue: string;
}

interface SynthEvent {
  seq: number;
  source: 'player' | 'coach';
  origin: string;
  chord: string;
  t_synth_ms: number;
  calibrated: boolean;
  fret: number;
  frets: number[];
  strings_mask: number;
  strings: string[];
  notes: string[];
  stagger_ms: number;
}

interface SessionState {
  bootedAt: number;
  seq: number;
  takeCounter: number;
  activeTakeId: string | null;
  takes: Map<string, TakeRecord>;
  events: SynthEvent[];
  liveState: {
    calibrated: boolean;
    have_state: boolean;
    fret: number;
    strings_mask: number;
    strings: string[];
    x_mm: number;
    t_mosaico_ms: number;
    detected_chord: string | null;
  };
}

const globalStore = globalThis as unknown as { __geektarState?: SessionState };

function getState(): SessionState {
  if (!globalStore.__geektarState) {
    globalStore.__geektarState = {
      bootedAt: Date.now(),
      seq: 0,
      takeCounter: 0,
      activeTakeId: null,
      takes: new Map<string, TakeRecord>(),
      events: [],
      liveState: {
        calibrated: true,
        have_state: true,
        fret: 0,
        strings_mask: 28,
        strings: ['D3', 'G3', 'B3'],
        x_mm: 0,
        t_mosaico_ms: 0,
        detected_chord: 'G',
      },
    };
  }
  return globalStore.__geektarState;
}

function appendSynthEvent(ev: Omit<SynthEvent, 'seq' | 't_synth_ms'>): SynthEvent {
  const st = getState();
  st.seq += 1;
  const full: SynthEvent = {
    ...ev,
    seq: st.seq,
    t_synth_ms: Date.now() - st.bootedAt,
  };
  st.events.push(full);
  if (st.events.length > 32) {
    st.events.splice(0, st.events.length - 32);
  }
  return full;
}

function timingLabel(offsetMs: number | null): 'on_beat' | 'early' | 'late' {
  if (offsetMs === null || Math.abs(offsetMs) <= 180) return 'on_beat';
  return offsetMs < 0 ? 'early' : 'late';
}

export function evaluateStrokes(
  plan: PracticePlan,
  rawStrokes: ClientStroke[],
): {
  status: 'complete' | 'no_input';
  strokes: EvaluatedStroke[];
  bar_summary: BarSummary[];
  matched_bars: number;
  total_bars: number;
  accuracy_pct: number;
  verdict: 'clean' | 'needs_retry' | 'no_input';
  coaching_cue: string;
} {
  const targets = plan.targets;
  const totalBars = targets.length;

  if (!rawStrokes || rawStrokes.length === 0) {
    const first = targets[0];
    const hint = first ? `Start on ${first.chord} (${first.hint}) right after the count-in.` : 'Strum along right after the count-in.';
    return {
      status: 'no_input',
      strokes: [],
      bar_summary: targets.map((t) => ({
        bar: t.bar,
        expected_chord: t.chord,
        played_chord: null,
        matched: false,
        timing_offset_ms: null,
        strength: null,
      })),
      matched_bars: 0,
      total_bars: totalBars,
      accuracy_pct: 0,
      verdict: 'no_input',
      coaching_cue: `I didn't hear any strums on that take. ${hint}`,
    };
  }

  const evaluated: EvaluatedStroke[] = rawStrokes.map((raw, idx) => {
    const atMs =
      typeof raw.at_ms === 'number'
        ? Math.round(raw.at_ms)
        : idx * plan.beat_ms * plan.beats_per_bar;
    let target: TimedTarget | undefined;
    if (typeof raw.bar === 'number') {
      target = targets.find((t) => t.bar === raw.bar);
    }
    if (!target) {
      target =
        [...targets].reverse().find((t) => atMs >= t.at_ms - 250 && atMs < t.at_ms + t.duration_ms) ??
        targets[Math.min(idx, targets.length - 1)];
    }

    const rawChord = raw.played_chord || raw.chord || null;
    let frets = raw.frets;
    if (!frets && typeof raw.fret === 'number' && typeof raw.strings_mask === 'number') {
      frets = maskAndFretToFrets(raw.fret, raw.strings_mask);
    }
    if (!frets && rawChord && CHORD_VOICINGS[rawChord]) {
      frets = CHORD_VOICINGS[rawChord];
    }
    if (!frets) {
      frets = [0, 0, 0, 0, 0, 0];
    }

    const notes =
      raw.notes && raw.notes.length > 0 ? raw.notes : fretsToNotes(frets);
    const playedChord = rawChord || inferChordFromNotes(notes);
    const expectedChord = target?.chord ?? null;

    let matches: boolean | null = null;
    if (expectedChord) {
      const expPcs = chordPitchClasses(expectedChord);
      if (playedChord && playedChord.toLowerCase() === expectedChord.toLowerCase()) {
        matches = true;
      } else if (expPcs && notes.length > 0) {
        const playedPcs = new Set(
          notes.map(pitchNumber).filter((p): p is number => p !== null).map((p) => p % 12),
        );
        matches = playedPcs.size === expPcs.size && [...playedPcs].every((p) => expPcs.has(p));
      } else if (playedChord) {
        matches = false;
      }
    }

    const timingOffset = target ? atMs - target.at_ms : null;
    const strings =
      raw.strings && raw.strings.length > 0
        ? raw.strings
        : typeof raw.strings_mask === 'number'
          ? maskToStringNames(raw.strings_mask)
          : STRING_NAMES.filter((_, i) => frets[i] >= 0);

    return {
      seq: raw.seq ?? idx + 1,
      bar: target?.bar ?? raw.bar ?? idx + 1,
      at_ms: atMs,
      timing_offset_ms: timingOffset,
      timing_label: timingLabel(timingOffset),
      expected_chord: expectedChord,
      played_chord: playedChord,
      matches_expected_chord: matches,
      fret: typeof raw.fret === 'number' ? raw.fret : Math.max(0, ...frets),
      frets,
      strings,
      notes,
      direction: raw.direction ?? 'down',
      strength: typeof raw.strength === 'number' ? Number(raw.strength.toFixed(2)) : 0.72,
      calibrated: raw.calibrated ?? true,
    };
  });

  const barSummary: BarSummary[] = targets.map((t) => {
    const barStrokes = evaluated.filter((s) => s.bar === t.bar);
    const best =
      barStrokes.find((s) => s.matches_expected_chord === true) ?? barStrokes[0] ?? null;
    return {
      bar: t.bar,
      expected_chord: t.chord,
      played_chord: best?.played_chord ?? null,
      matched: best?.matches_expected_chord === true,
      timing_offset_ms: best?.timing_offset_ms ?? null,
      strength: best?.strength ?? null,
    };
  });

  const matchedBars = barSummary.filter((b) => b.matched).length;
  const accuracyPct = totalBars > 0 ? Math.round((matchedBars / totalBars) * 100) : 0;

  const firstMiss = barSummary.find((b) => !b.matched && b.played_chord !== null);
  const firstMissing = barSummary.find((b) => !b.matched && b.played_chord === null);
  let verdict: 'clean' | 'needs_retry' = 'clean';
  let cue = 'Clean chord changes and steady groove — ready for the full run or a faster tempo.';

  if (firstMiss) {
    verdict = 'needs_retry';
    const hint = MOSAICO_HINTS[firstMiss.expected_chord]?.hint;
    cue = hint
      ? `On bar ${firstMiss.bar} you played ${firstMiss.played_chord} instead of ${firstMiss.expected_chord}. Move to ${hint} and try again.`
      : `On bar ${firstMiss.bar} you played ${firstMiss.played_chord} instead of ${firstMiss.expected_chord}. Aim cleanly for ${firstMiss.expected_chord}.`;
  } else if (firstMissing) {
    verdict = 'needs_retry';
    const hint = MOSAICO_HINTS[firstMissing.expected_chord]?.hint;
    cue = hint
      ? `Nice start — carry through bar ${firstMissing.bar} with ${firstMissing.expected_chord} (${hint}).`
      : `Nice start — strum all the way through bar ${firstMissing.bar} (${firstMissing.expected_chord}).`;
  } else {
    const offBeat = evaluated.find((s) => s.timing_label !== 'on_beat');
    if (offBeat && offBeat.timing_offset_ms !== null) {
      const dir = offBeat.timing_offset_ms > 0 ? 'a touch late' : 'a touch early';
      cue = `Every chord matched! Bar ${offBeat.bar} landed ${dir} (${Math.abs(offBeat.timing_offset_ms)} ms) — lock right onto the downbeat.`;
    }
  }

  return {
    status: 'complete',
    strokes: evaluated,
    bar_summary: barSummary,
    matched_bars: matchedBars,
    total_bars: totalBars,
    accuracy_pct: accuracyPct,
    verdict,
    coaching_cue: cue,
  };
}

function summarizeTakeHistory(takes: Map<string, TakeRecord>) {
  return [...takes.values()].map((t) => ({
    take_id: t.take_id,
    take_number: t.take_number,
    passage_id: t.plan.passage_id,
    label: t.plan.label,
    bar_range: t.plan.bar_range,
    status: t.status,
    matched_bars: t.matched_bars,
    total_bars: t.total_bars,
    accuracy_pct: t.accuracy_pct,
    verdict: t.verdict,
    coaching_cue: t.coaching_cue,
    bar_summary: t.bar_summary,
    strokes: t.strokes,
  }));
}

/* ---- Canonical 6-Tool MCP Schemas & Execution ---- */

export const MCP_TOOLS = [
  {
    name: 'list_passages',
    description:
      'List all available Geektar practice passages with BPM, bar counts, chord targets, melody notes, and Mosaico single-fret hints.',
    inputSchema: {
      type: 'object',
      properties: {},
      required: [],
    },
  },
  {
    name: 'start_practice',
    description:
      'Cue a Geektar passage in listen mode (demo playback) or practice mode (opens a fresh take_id with bar targets and count-in).',
    inputSchema: {
      type: 'object',
      properties: {
        passage_id: {
          type: 'string',
          description: 'Passage ID: "chorus" (Perfect · Chorus), "warmup", or "test-g-to-c".',
        },
        mode: {
          type: 'string',
          enum: ['practice', 'listen', 'catalog'],
          description: '"practice" starts a scored take; "listen" plays the demo; "catalog" lists sections.',
        },
        bar_range: {
          type: 'array',
          items: { type: 'integer' },
          minItems: 2,
          maxItems: 2,
          description: 'Inclusive one-based bar range, e.g. [1, 4] or [2, 2].',
        },
        note_range: {
          type: 'array',
          items: { type: 'integer' },
          minItems: 2,
          maxItems: 2,
          description: 'Inclusive one-based melody note range, e.g. [1, 4]. Do not combine with bar_range.',
        },
        speed: {
          type: 'number',
          description: 'Tempo multiplier from 0.25 to 4.0 (e.g. 0.5 for half speed, 1.0 default).',
        },
        repeats: {
          type: 'integer',
          description: 'Number of repeats in listen mode (1-16, default 1).',
        },
      },
      required: [],
    },
  },
  {
    name: 'review_take',
    description:
      'Evaluate a practice take, comparing expected vs played chords, frets, timing, and strength per bar, returning bar_summary, verdict, coaching_cue, and improvement vs the previous take.',
    inputSchema: {
      type: 'object',
      properties: {
        take_id: {
          type: 'string',
          description: 'Take ID returned by start_practice. Defaults to the latest take if omitted.',
        },
        passage_id: {
          type: 'string',
          description: 'Optional passage ID fallback for stateless browser review.',
        },
        bar_range: {
          type: 'array',
          items: { type: 'integer' },
          minItems: 2,
          maxItems: 2,
          description: 'Optional bar range fallback for stateless browser review.',
        },
        strokes: {
          type: 'array',
          description: 'Optional array of browser-captured strums to score against the take targets.',
          items: {
            type: 'object',
            properties: {
              bar: { type: 'integer' },
              at_ms: { type: 'number' },
              chord: { type: 'string' },
              played_chord: { type: 'string' },
              notes: { type: 'array', items: { type: 'string' } },
              frets: { type: 'array', items: { type: 'integer' } },
              fret: { type: 'integer' },
              strings_mask: { type: 'integer' },
              direction: { type: 'string', enum: ['down', 'up'] },
              strength: { type: 'number' },
            },
          },
        },
      },
      required: [],
    },
  },
  {
    name: 'airguitar_read_notes',
    description:
      'Read recent played notes, chords, frets, and live fretboard state from the Geektar synth.',
    inputSchema: {
      type: 'object',
      properties: {
        source: {
          type: 'string',
          enum: ['player', 'coach', 'all'],
          description: 'Filter events by "player" (default), "coach", or "all".',
        },
        limit: {
          type: 'integer',
          description: 'Max recent events to return (1-32, default 20).',
        },
        since_seq: {
          type: 'integer',
          description: 'Return only events with seq > since_seq.',
        },
      },
      required: [],
    },
  },
  {
    name: 'airguitar_play_example',
    description:
      'Play an example chord, single note, custom 6-string fingering, arpeggio, or chord progression so the learner can hear it.',
    inputSchema: {
      type: 'object',
      properties: {
        chord: {
          type: 'string',
          description: 'Named chord (G, Em, C, D, Am, etc.) or single note (E2..C6).',
        },
        frets: {
          type: 'array',
          items: { type: 'integer' },
          description: 'Custom 6-string fingering [E2, A2, D3, G3, B3, E4], -1 muted, 0-20 fret.',
        },
        fret: {
          type: 'integer',
          description: 'Single fret (0-20) applied across strings_mask.',
        },
        strings_mask: {
          type: 'integer',
          description: '6-bit string mask (1=E2 .. 32=E4, 63=all).',
        },
        stagger_ms: {
          type: 'integer',
          description: 'Delay between strings in ms (15 down-strum, 140-200 arpeggio).',
        },
        sequence: {
          type: 'array',
          items: { type: 'string' },
          description: 'Sequence of up to 9 chords or notes, e.g. ["G", "Em", "C", "D"].',
        },
        step_ms: {
          type: 'integer',
          description: 'Time between steps in sequence (120-1500 ms, default 550).',
        },
        volume: {
          type: 'integer',
          description: 'Output gain percentage (1-100, default 90).',
        },
      },
      required: [],
    },
  },
  {
    name: 'get_live_state',
    description:
      'Get current fretboard state (fret, pressed strings, calibration), connected cluster pods, active take, take history, and available passages.',
    inputSchema: {
      type: 'object',
      properties: {},
      required: [],
    },
  },
] as const;

export function executeLocalMcpTool(
  name: string,
  args: Record<string, unknown> = {},
): Record<string, unknown> {
  const st = getState();

  switch (name) {
    case 'list_passages': {
      const passages = Object.values(PASSAGES).map(buildPassagePayload);
      return {
        ok: true,
        title: SCORE_TITLE,
        passages,
        sections: passages,
      };
    }

    case 'start_practice': {
      const mode = (typeof args.mode === 'string' ? args.mode : 'practice') as
        | 'catalog'
        | 'listen'
        | 'practice';
      if (mode === 'catalog') {
        const list = executeLocalMcpTool('list_passages');
        return { ok: true, status: 'ready', ...list };
      }

      const barRange =
        Array.isArray(args.bar_range) && args.bar_range.length === 2
          ? ([Number(args.bar_range[0]), Number(args.bar_range[1])] as [number, number])
          : null;
      const noteRange =
        Array.isArray(args.note_range) && args.note_range.length === 2
          ? ([Number(args.note_range[0]), Number(args.note_range[1])] as [number, number])
          : null;

      try {
        const plan = selectPassagePlan({
          passage_id: typeof args.passage_id === 'string' ? args.passage_id : 'chorus',
          mode,
          bar_range: barRange,
          note_range: noteRange,
          speed: typeof args.speed === 'number' ? args.speed : 1,
          repeats: typeof args.repeats === 'number' ? args.repeats : 1,
        });

        const selection = {
          passage_id: plan.passage_id,
          label: plan.label,
          bar_range: plan.bar_range,
          note_range: plan.note_range,
          track: plan.track,
          bpm: plan.bpm,
          speed: plan.speed,
          repeats: plan.repeats,
          beat_ms: plan.beat_ms,
          beats_per_bar: plan.beats_per_bar,
          duration_ms: plan.duration_ms,
        };

        if (mode === 'listen') {
          const first = plan.targets[0];
          appendSynthEvent({
            source: 'coach',
            origin: 'vercel-standalone',
            chord: first?.chord || plan.playback_events[0]?.sound || '',
            calibrated: true,
            fret: first?.mosaico_fret ?? 0,
            frets: first?.frets ?? [-1, -1, -1, -1, -1, -1],
            strings_mask: 63,
            strings: [...STRING_NAMES],
            notes: first?.notes ?? [],
            stagger_ms: 18,
          });
          return {
            ok: true,
            status: 'queued',
            mode: 'listen',
            since_seq: st.seq,
            selection,
            targets: plan.targets,
            playback_events: plan.playback_events,
            instruction: `Playing ${plan.label} (${plan.track}, bars ${plan.bar_range[0]}–${plan.bar_range[1]}).`,
            backend: 'vercel-standalone',
          };
        }

        st.takeCounter += 1;
        const takeId = `take-${st.takeCounter}-${crypto.randomUUID().slice(0, 6)}`;
        const record: TakeRecord = {
          take_id: takeId,
          take_number: st.takeCounter,
          created_at: new Date().toISOString(),
          since_seq: st.seq,
          plan,
          status: 'recording',
          strokes: [],
          bar_summary: plan.targets.map((t) => ({
            bar: t.bar,
            expected_chord: t.chord,
            played_chord: null,
            matched: false,
            timing_offset_ms: null,
            strength: null,
          })),
          matched_bars: 0,
          total_bars: plan.targets.length,
          accuracy_pct: 0,
          verdict: 'in_progress',
          coaching_cue: 'Play after the three high count-in notes.',
        };
        st.takes.set(takeId, record);
        if (st.takes.size > 20) {
          const oldest = st.takes.keys().next().value;
          if (oldest) st.takes.delete(oldest);
        }
        st.activeTakeId = takeId;

        return {
          ok: true,
          status: 'queued',
          mode: 'practice',
          take_id: takeId,
          take_number: record.take_number,
          since_seq: record.since_seq,
          selection,
          targets: plan.targets,
          playback_events: plan.playback_events,
          instruction: 'Play after the three high count-in notes.',
          backend: 'vercel-standalone',
        };
      } catch (err) {
        return {
          ok: false,
          status: 'invalid_selection',
          message: err instanceof Error ? err.message : 'Invalid practice selection.',
          passages: Object.values(PASSAGES).map(buildPassagePayload),
        };
      }
    }

    case 'review_take': {
      const requestedId =
        typeof args.take_id === 'string' && args.take_id.trim()
          ? args.take_id.trim()
          : st.activeTakeId;
      let record = requestedId ? st.takes.get(requestedId) : undefined;

      const incomingStrokes = Array.isArray(args.strokes)
        ? (args.strokes as ClientStroke[])
        : null;

      if (!record) {
        if (!incomingStrokes && !requestedId) {
          return {
            ok: true,
            status: 'unknown_take',
            verdict: 'no_input',
            coaching_cue: 'No practice take has started yet — start a practice take first.',
            strokes: [],
            bar_summary: [],
            accuracy_pct: 0,
            matched_bars: 0,
            total_bars: 0,
            previous_take_id: null,
            improvement: null,
            take_history: summarizeTakeHistory(st.takes),
          };
        }
        const fallbackPassage = typeof args.passage_id === 'string' ? args.passage_id : 'chorus';
        const fallbackBarRange =
          Array.isArray(args.bar_range) && args.bar_range.length === 2
            ? ([Number(args.bar_range[0]), Number(args.bar_range[1])] as [number, number])
            : null;
        const plan = selectPassagePlan({
          passage_id: fallbackPassage,
          mode: 'practice',
          bar_range: fallbackBarRange,
        });
        st.takeCounter += 1;
        const syntheticId = requestedId || `take-${st.takeCounter}-${crypto.randomUUID().slice(0, 6)}`;
        record = {
          take_id: syntheticId,
          take_number: st.takeCounter,
          created_at: new Date().toISOString(),
          since_seq: st.seq,
          plan,
          status: 'recording',
          strokes: [],
          bar_summary: [],
          matched_bars: 0,
          total_bars: plan.targets.length,
          accuracy_pct: 0,
          verdict: 'in_progress',
          coaching_cue: '',
        };
        st.takes.set(syntheticId, record);
        st.activeTakeId = syntheticId;
      }

      if (incomingStrokes) {
        for (const s of incomingStrokes) {
          const frets =
            s.frets ??
            (s.chord && CHORD_VOICINGS[s.chord] ? CHORD_VOICINGS[s.chord] : [0, 0, 0, 0, 0, 0]);
          const notes = s.notes ?? fretsToNotes(frets);
          const chordLabel = s.played_chord || s.chord || inferChordFromNotes(notes) || '';
          appendSynthEvent({
            source: 'player',
            origin: 'browser-fretboard',
            chord: chordLabel,
            calibrated: s.calibrated ?? true,
            fret: s.fret ?? 0,
            frets,
            strings_mask: s.strings_mask ?? 63,
            strings: [...STRING_NAMES],
            notes,
            stagger_ms: 15,
          });
          st.liveState = {
            calibrated: true,
            have_state: true,
            fret: s.fret ?? 0,
            strings_mask: s.strings_mask ?? 28,
            strings: s.strings ?? [...STRING_NAMES],
            x_mm: (s.fret ?? 0) * 30,
            t_mosaico_ms: Date.now() - st.bootedAt,
            detected_chord: chordLabel || null,
          };
        }
        const evalResult = evaluateStrokes(record.plan, incomingStrokes);
        record.status = evalResult.status;
        record.strokes = evalResult.strokes;
        record.bar_summary = evalResult.bar_summary;
        record.matched_bars = evalResult.matched_bars;
        record.total_bars = evalResult.total_bars;
        record.accuracy_pct = evalResult.accuracy_pct;
        record.verdict = evalResult.verdict;
        record.coaching_cue = evalResult.coaching_cue;
      } else if (record.status === 'recording') {
        const evalResult = evaluateStrokes(record.plan, []);
        record.status = evalResult.status;
        record.strokes = evalResult.strokes;
        record.bar_summary = evalResult.bar_summary;
        record.matched_bars = evalResult.matched_bars;
        record.total_bars = evalResult.total_bars;
        record.accuracy_pct = evalResult.accuracy_pct;
        record.verdict = evalResult.verdict;
        record.coaching_cue = evalResult.coaching_cue;
      }

      const allTakes = [...st.takes.values()];
      const idx = allTakes.findIndex((t) => t.take_id === record!.take_id);
      const prev = idx > 0 ? allTakes[idx - 1] : null;
      const improvement = prev
        ? {
            previous_accuracy_pct: prev.accuracy_pct,
            current_accuracy_pct: record.accuracy_pct,
            delta_pct: record.accuracy_pct - prev.accuracy_pct,
            improved: record.accuracy_pct > prev.accuracy_pct,
            summary:
              record.accuracy_pct > prev.accuracy_pct
                ? `Improved from ${prev.accuracy_pct}% (Take ${prev.take_number}) to ${record.accuracy_pct}% (Take ${record.take_number}).`
                : record.accuracy_pct === prev.accuracy_pct
                  ? `Held steady at ${record.accuracy_pct}% compared with Take ${prev.take_number}.`
                  : `Dipped from ${prev.accuracy_pct}% (Take ${prev.take_number}) to ${record.accuracy_pct}%.`,
          }
        : null;

      return {
        ok: true,
        take_id: record.take_id,
        take_number: record.take_number,
        status: record.status,
        selection: {
          passage_id: record.plan.passage_id,
          label: record.plan.label,
          bar_range: record.plan.bar_range,
          bpm: record.plan.bpm,
          speed: record.plan.speed,
        },
        targets: record.plan.targets,
        strokes: record.strokes,
        bar_summary: record.bar_summary,
        accuracy_pct: record.accuracy_pct,
        matched_bars: record.matched_bars,
        total_bars: record.total_bars,
        verdict: record.verdict,
        coaching_cue: record.coaching_cue,
        previous_take_id: prev?.take_id ?? null,
        improvement,
        take_history: summarizeTakeHistory(st.takes),
        backend: 'vercel-standalone',
      };
    }

    case 'airguitar_read_notes': {
      const sourceFilter = (typeof args.source === 'string' ? args.source : 'player') as
        | 'player'
        | 'coach'
        | 'all';
      const limit = Math.max(
        1,
        Math.min(32, typeof args.limit === 'number' ? Math.round(args.limit) : 20),
      );
      const sinceSeq = typeof args.since_seq === 'number' ? Math.round(args.since_seq) : 0;

      const filtered = st.events
        .filter((e) => e.seq > sinceSeq && (sourceFilter === 'all' || e.source === sourceFilter))
        .slice(-limit);

      return {
        ok: true,
        pod: 'browser-synth',
        source_filter: sourceFilter,
        uptime_ms: Date.now() - st.bootedAt,
        total_events: st.events.length,
        latest_seq: st.seq,
        count: filtered.length,
        live_state: st.liveState,
        events: filtered,
        backend: 'vercel-standalone',
      };
    }

    case 'airguitar_play_example': {
      const chord = typeof args.chord === 'string' ? args.chord : undefined;
      const sequence = Array.isArray(args.sequence)
        ? args.sequence.filter((x): x is string => typeof x === 'string').slice(0, 9)
        : undefined;
      const staggerMs =
        typeof args.stagger_ms === 'number'
          ? Math.max(0, Math.min(400, Math.round(args.stagger_ms)))
          : 16;
      const stepMs =
        typeof args.step_ms === 'number'
          ? Math.max(120, Math.min(1500, Math.round(args.step_ms)))
          : 550;
      const volume =
        typeof args.volume === 'number'
          ? Math.max(1, Math.min(100, Math.round(args.volume)))
          : 90;

      let frets: number[] | undefined;
      if (Array.isArray(args.frets) && args.frets.length === 6) {
        frets = args.frets.map((n) => Number(n));
      } else if (typeof args.fret === 'number') {
        const mask = typeof args.strings_mask === 'number' ? args.strings_mask : 63;
        frets = maskAndFretToFrets(args.fret, mask);
      } else if (chord && CHORD_VOICINGS[chord]) {
        frets = CHORD_VOICINGS[chord];
      }

      const notes = frets ? fretsToNotes(frets) : chord ? [chord] : [];
      const playbackEvents: PlaybackEvent[] = sequence
        ? sequence.map((sound, idx) => ({
            at_ms: idx * stepMs,
            duration_ms: stepMs,
            sound,
            bar: idx + 1,
            kind: sound in CHORD_VOICINGS ? 'chord' : 'note',
          }))
        : chord
          ? [{ at_ms: 0, duration_ms: 900, sound: chord, bar: 1, kind: chord in CHORD_VOICINGS ? 'chord' : 'note' }]
          : [];

      const ev = appendSynthEvent({
        source: 'coach',
        origin: 'vercel-standalone',
        chord: chord || (sequence ? sequence.join(' -> ') : 'custom'),
        calibrated: true,
        fret: typeof args.fret === 'number' ? args.fret : 0,
        frets: frets ?? [-1, -1, -1, -1, -1, -1],
        strings_mask: typeof args.strings_mask === 'number' ? args.strings_mask : 63,
        strings: [...STRING_NAMES],
        notes,
        stagger_ms: staggerMs,
      });

      return {
        ok: true,
        seq: ev.seq,
        source: 'coach',
        played: true,
        chord: chord ?? null,
        frets: frets ?? null,
        sequence: sequence ?? null,
        stagger_ms: staggerMs,
        step_ms: stepMs,
        volume,
        notes,
        playback_events: playbackEvents,
        backend: 'vercel-standalone',
        message: sequence
          ? `Playing progression ${sequence.join(' → ')}.`
          : chord
            ? `Playing ${chord}.`
            : 'Playing custom fingering.',
      };
    }

    case 'get_live_state': {
      const activeTake = st.activeTakeId ? st.takes.get(st.activeTakeId) ?? null : null;
      return {
        ok: true,
        mode: 'vercel-standalone',
        hardware_connected: false,
        mcp_connected: true,
        live_state: st.liveState,
        latest_seq: st.seq,
        recent_events: st.events.slice(-10),
        pods: [
          { name: 'browser-fretboard', role: 'neck', node: 'browser', phase: 'Running' },
          { name: 'webaudio-karplus', role: 'synth', node: 'browser', phase: 'Running' },
          { name: 'airguitar-neck', role: 'neck', node: 'esp-mosaico', phase: 'Standby' },
          { name: 'airguitar-strum', role: 'strum', node: 'atoms3-lite', phase: 'Standby' },
        ],
        active_take: activeTake
          ? {
              take_id: activeTake.take_id,
              take_number: activeTake.take_number,
              passage_id: activeTake.plan.passage_id,
              label: activeTake.plan.label,
              status: activeTake.status,
              targets: activeTake.plan.targets,
            }
          : null,
        takes: summarizeTakeHistory(st.takes),
        passages: Object.values(PASSAGES).map(buildPassagePayload),
      };
    }

    default:
      throw new Error(`Unknown tool: ${name}`);
  }
}
