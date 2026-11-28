export type ConnectionPreset = 'vercel' | 'local' | 'custom';

export type PracticeMode = 'practice' | 'listen';

export type CoachState =
  | 'idle'
  | 'connecting'
  | 'listening'
  | 'speaking'
  | 'checking'
  | 'error';

export interface PassageChordEvent {
  bar: number;
  start_beat: number;
  duration_beats: number;
  sound: string;
}

export interface PassageMelodyEvent {
  start_beat: number;
  duration_beats: number;
  sound: string;
}

export interface Passage {
  passage_id: string;
  label: string;
  subtitle: string;
  bpm: number;
  beats_per_bar: number;
  bars: number;
  chords: PassageChordEvent[];
  melody: PassageMelodyEvent[];
}

export interface LiveFretboardState {
  calibrated: boolean;
  have_state: boolean;
  fret: number;
  strings_mask: number;
  strings: string[];
  x_mm: number;
  t_mosaico_ms?: number;
  last_chord?: string;
  source?: 'hardware' | 'browser';
}

export interface StrokeRecord {
  seq?: number;
  bar: number;
  beat?: number;
  at_ms: number;
  expected_chord: string;
  played_chord?: string;
  matches_expected_chord?: boolean;
  timing_offset_ms?: number;
  direction?: 'down' | 'up';
  strength?: number;
  fret?: number;
  frets?: number[];
  strings_mask?: number;
  notes?: string[];
  calibrated?: boolean;
}

export interface TakeRecord {
  take_id: string;
  take_number: number;
  passage_id: string;
  bar_range: [number, number];
  speed: number;
  status: 'cueing' | 'recording' | 'complete' | 'partial' | 'no_input' | 'synth_error';
  started_at: number;
  strokes: StrokeRecord[];
  verdict?: string;
  cue?: string;
  accuracy_pct?: number;
}

export interface ActiveToolCall {
  id: string;
  name: string;
  label: string;
  argSummary?: string;
  startedAt: number;
}

export interface TranscriptItem {
  id: string;
  role: 'user' | 'coach' | 'system' | 'tool';
  text: string;
  timestamp: number;
  streaming?: boolean;
  toolName?: string;
  toolLabel?: string;
  argSummary?: string;
  durationMs?: number;
  ok?: boolean;
}

export interface McpToolSchema {
  name: string;
  description?: string;
  inputSchema?: Record<string, unknown>;
}

export interface McpLogEntry {
  id: string;
  timestamp: number;
  method: string;
  toolName?: string;
  endpoint: string;
  request: unknown;
  response?: unknown;
  error?: string;
  durationMs: number;
  ok: boolean;
}

export interface HardwareNodeStatus {
  id: string;
  name: string;
  role: string;
  board: string;
  status: 'online' | 'standby' | 'simulated' | 'offline';
  detail: string;
}
