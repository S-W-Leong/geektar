import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { guitarSynth } from './audio/karplusStrong';
import { Fretboard } from './components/Fretboard';
import { HardwareDialog } from './components/HardwareDialog';
import {
  GuitarIcon,
  MoonIcon,
  PlayIcon,
  SlidersIcon,
  StopIcon,
  SunIcon,
} from './components/Icons';
import { TakeReview } from './components/TakeReview';
import { VoiceCoachPanel } from './components/VoiceCoachPanel';
import {
  CHORD_LIBRARY,
  DEFAULT_PASSAGES,
  QUICK_CHORD_PADS,
  chordPitchClasses,
  detectChordFromNotes,
  lookupChord,
  maskFromFrets,
  noteToMidi,
  notesForFrets,
} from './lib/guitar';
import {
  GeektarMcpClient,
  resolveBaseUrl,
  resolveMcpTarget,
  type McpEndpointConfig,
} from './lib/mcpClient';
import type {
  ActiveToolCall,
  CoachState,
  ConnectionPreset,
  HardwareNodeStatus,
  LiveFretboardState,
  McpLogEntry,
  McpToolSchema,
  Passage,
  PracticeMode,
  StrokeRecord,
  TakeRecord,
  TranscriptItem,
} from './lib/types';
import { GeminiLiveCoachClient, type ToolLifecycleEvent } from './voice/geminiLiveClient';

const STORAGE_THEME = 'geektar-theme';
const STORAGE_PRESET = 'geektar-preset';
const STORAGE_CUSTOM_URL = 'geektar-custom-url';

interface ActiveRecordingSession {
  takeId: string;
  takeNumber: number;
  passage: Passage;
  barRange: [number, number];
  speed: number;
  startTimeMs: number;
  beatMs: number;
  durationMs: number;
  strokes: StrokeRecord[];
  seenSeqs: Set<number>;
  isBridgeBacked: boolean;
  finishTimer: number | null;
}

function getInitialTheme(): 'light' | 'dark' {
  try {
    const saved = localStorage.getItem(STORAGE_THEME);
    if (saved === 'dark' || saved === 'light') return saved;
    if (window.matchMedia('(prefers-color-scheme: dark)').matches) return 'dark';
  } catch {
    // ignore
  }
  return 'light';
}

function getQueryBridgeUrl(): string {
  try {
    const param = new URLSearchParams(window.location.search).get('bridge');
    return param ? param.trim() : '';
  } catch {
    return '';
  }
}

function isServedFromLocalBridge(): boolean {
  try {
    const { hostname, port } = window.location;
    return (hostname === '127.0.0.1' || hostname === 'localhost') && port === '8785';
  } catch {
    return false;
  }
}

function getInitialPreset(): ConnectionPreset {
  if (getQueryBridgeUrl()) return 'custom';
  if (isServedFromLocalBridge()) return 'local';
  try {
    const saved = localStorage.getItem(STORAGE_PRESET);
    if (saved === 'vercel' || saved === 'local' || saved === 'custom') return saved;
  } catch {
    // ignore
  }
  return 'vercel';
}

function getInitialCustomUrl(): string {
  const fromQuery = getQueryBridgeUrl();
  if (fromQuery) return fromQuery;
  try {
    return localStorage.getItem(STORAGE_CUSTOM_URL) || '';
  } catch {
    return '';
  }
}

function evaluateTakeStrokes(
  passage: Passage,
  barRange: [number, number],
  speed: number,
  rawStrokes: StrokeRecord[],
): { strokes: StrokeRecord[]; accuracyPct: number; cue: string; verdict: string } {
  const beatMs = 60000 / (passage.bpm * speed);
  const targetBars = passage.chords.filter(
    (c) => c.bar >= barRange[0] && c.bar <= barRange[1],
  );
  if (!rawStrokes.length) {
    return {
      strokes: [],
      accuracyPct: 0,
      verdict: 'no_input',
      cue: 'No strums were recorded. Press Space or click Strum after the three high count-in notes.',
    };
  }

  const enriched: StrokeRecord[] = rawStrokes.map((s) => {
    const target =
      targetBars.find((t) => t.bar === s.bar) ||
      targetBars[0] ||
      passage.chords[0];
    const expectedChord = s.expected_chord || target?.sound || 'G';
    const expectedStartMs = target
      ? (target.bar - barRange[0]) * passage.beats_per_bar * beatMs
      : 0;
    const timingOffset =
      typeof s.timing_offset_ms === 'number'
        ? s.timing_offset_ms
        : Math.round(s.at_ms - expectedStartMs);

    let matched = s.matches_expected_chord;
    if (typeof matched !== 'boolean') {
      if (s.played_chord && s.played_chord.toLowerCase() === expectedChord.toLowerCase()) {
        matched = true;
      } else if (s.notes?.length) {
        const expectedPcs = chordPitchClasses(expectedChord);
        const actualPcs = new Set(
          s.notes.map((n) => noteToMidi(n)).filter((m): m is number => m !== null).map((m) => m % 12),
        );
        matched =
          expectedPcs !== null &&
          expectedPcs.size === actualPcs.size &&
          [...expectedPcs].every((p) => actualPcs.has(p));
      } else {
        matched = false;
      }
    }

    return {
      ...s,
      expected_chord: expectedChord,
      timing_offset_ms: timingOffset,
      matches_expected_chord: matched,
    };
  });

  const matchedCount = enriched.filter((s) => s.matches_expected_chord).length;
  const accuracyPct = Math.round((matchedCount / Math.max(1, targetBars.length)) * 100);
  const firstMiss = enriched.find((s) => !s.matches_expected_chord);

  if (matchedCount >= targetBars.length && !firstMiss) {
    return {
      strokes: enriched,
      accuracyPct: 100,
      verdict: 'clean',
      cue: `Clean take — all ${targetBars.length} bar${targetBars.length > 1 ? 's' : ''} matched cleanly on the chord targets.`,
    };
  }

  if (firstMiss) {
    const shapeHint = lookupChord(firstMiss.expected_chord)?.mosaicoHint;
    return {
      strokes: enriched,
      accuracyPct,
      verdict: 'needs_retry',
      cue: `Bar ${firstMiss.bar} played ${firstMiss.played_chord || 'another chord'} instead of ${firstMiss.expected_chord}.${shapeHint ? ` Try ${firstMiss.expected_chord} (${shapeHint}) on the next take.` : ''}`,
    };
  }

  return {
    strokes: enriched,
    accuracyPct,
    verdict: 'partial',
    cue: `Captured ${enriched.length} of ${targetBars.length} bars. Try strumming once on beat one of every bar.`,
  };
}

function describeToolCall(
  name: string,
  args?: Record<string, unknown>,
): { label: string; argSummary?: string } {
  const a = args || {};
  const parts: string[] = [];

  if (typeof a.passage_id === 'string' && a.passage_id) {
    const labelMap: Record<string, string> = {
      chorus: 'Perfect · Chorus',
      warmup: 'Warmup',
      'test-g-to-c': 'G to C Drill',
    };
    parts.push(labelMap[a.passage_id] || a.passage_id);
  }
  if (Array.isArray(a.bar_range) && a.bar_range.length === 2) {
    const [b1, b2] = a.bar_range;
    parts.push(b1 === b2 ? `bar ${b1}` : `bars ${b1}–${b2}`);
  }
  if (Array.isArray(a.note_range) && a.note_range.length === 2) {
    parts.push(`notes ${a.note_range[0]}–${a.note_range[1]}`);
  }
  if (typeof a.speed === 'number' && a.speed !== 1) {
    parts.push(`${Math.round(a.speed * 100)}% speed`);
  }
  if (typeof a.chord === 'string' && a.chord) {
    parts.push(a.chord);
  }
  if (Array.isArray(a.sequence) && a.sequence.length > 0) {
    parts.push(a.sequence.slice(0, 6).join(' → '));
  }
  if (typeof a.take_id === 'string' && a.take_id) {
    parts.push(a.take_id);
  }
  if (typeof a.source === 'string' && a.source) {
    parts.push(a.source);
  }

  let label = 'Running guitar tool';
  switch (name) {
    case 'airguitar_play_example':
      label = 'Playing example chord';
      break;
    case 'review_take':
      label = 'Grading your take';
      break;
    case 'start_practice':
      label = a.mode === 'listen' ? 'Playing passage demo' : 'Cueing passage';
      break;
    case 'airguitar_read_notes':
      label = 'Reading played notes';
      break;
    case 'list_passages':
      label = 'Checking passages';
      break;
    case 'get_live_state':
      label = 'Checking guitar state';
      break;
  }

  return {
    label,
    argSummary: parts.length ? parts.join(' · ') : undefined,
  };
}

export function App() {
  const [theme, setTheme] = useState<'light' | 'dark'>(getInitialTheme);
  const [preset, setPreset] = useState<ConnectionPreset>(getInitialPreset);
  const [customUrl, setCustomUrl] = useState<string>(getInitialCustomUrl);
  const [dialogOpen, setDialogOpen] = useState(false);

  const [passages, setPassages] = useState<Passage[]>(DEFAULT_PASSAGES);
  const [selectedPassageId, setSelectedPassageId] = useState<string>('chorus');
  const [mode, setMode] = useState<PracticeMode>('practice');
  const [speed, setSpeed] = useState<number>(1);
  const [activeBar, setActiveBar] = useState<number>(1);

  const [selectedChord, setSelectedChord] = useState<string>('G');
  const [activeFrets, setActiveFrets] = useState<number[]>([...CHORD_LIBRARY.G.frets]);
  const [baseFret, setBaseFret] = useState<number>(0);
  const [lastStrumFlash, setLastStrumFlash] = useState<number>(0);
  const [isPlayingDemo, setIsPlayingDemo] = useState<boolean>(false);

  const [hardwareConnected, setHardwareConnected] = useState<boolean>(false);
  const [bridgeDetected, setBridgeDetected] = useState<boolean>(isServedFromLocalBridge);
  const [liveState, setLiveState] = useState<LiveFretboardState | null>(null);
  const [nodes, setNodes] = useState<HardwareNodeStatus[]>([
    {
      id: 'neck',
      name: 'ESP-Mosaico (airguitar-neck)',
      role: '480×480 AMOLED · 5-point touch · BMI270 IMU',
      board: 'esp-mosaico',
      status: 'standby',
      detail: 'Connect local bridge on :8785 for live neck tracking',
    },
    {
      id: 'strum',
      name: 'AtomS3 Lite (airguitar-strum)',
      role: 'Wireless strummer button & LED',
      board: 'atoms3-lite',
      status: 'standby',
      detail: 'Browser Spacebar & Strum pad active',
    },
    {
      id: 'synth',
      name: 'Karplus-Strong Guitar Synth',
      role: '6-string physical string model',
      board: 'web-audio',
      status: 'simulated',
      detail: 'Web Audio 48 kHz active in browser',
    },
  ]);

  const [mcpTools, setMcpTools] = useState<McpToolSchema[]>([]);
  const [mcpLogs, setMcpLogs] = useState<McpLogEntry[]>([]);
  const [loadingTools, setLoadingTools] = useState<boolean>(false);

  const [takes, setTakes] = useState<TakeRecord[]>([]);
  const [selectedTakeId, setSelectedTakeId] = useState<string | null>(null);
  const [activeRecordingTakeId, setActiveRecordingTakeId] = useState<string | null>(null);
  const [countInTick, setCountInTick] = useState<number | null>(null);

  const [coachState, setCoachState] = useState<CoachState>('idle');
  const [coachStatusLabel, setCoachStatusLabel] = useState<string>('Ready');
  const [coachActive, setCoachActive] = useState<boolean>(false);
  const [coachMuted, setCoachMuted] = useState<boolean>(false);
  const [micLevel, setMicLevel] = useState<number>(0);
  const [speakerLevel, setSpeakerLevel] = useState<number>(0);
  const [activeTools, setActiveTools] = useState<ActiveToolCall[]>([]);
  const [transcript, setTranscript] = useState<TranscriptItem[]>([]);
  const [coachError, setCoachError] = useState<string | null>(null);

  const endpointConfig: McpEndpointConfig = useMemo(
    () => ({ preset, customUrl }),
    [preset, customUrl],
  );
  const endpointConfigRef = useRef(endpointConfig);
  endpointConfigRef.current = endpointConfig;

  const passagesRef = useRef(passages);
  passagesRef.current = passages;

  const takesRef = useRef(takes);
  takesRef.current = takes;

  const recordingRef = useRef<ActiveRecordingSession | null>(null);
  const liveClientRef = useRef<GeminiLiveCoachClient | null>(null);
  const sseRef = useRef<EventSource | null>(null);

  const mcpClient = useMemo(
    () =>
      new GeektarMcpClient((entry) => {
        setMcpLogs((prev) => [entry, ...prev].slice(0, 25));
      }),
    [],
  );

  const currentPassage = useMemo(
    () => passages.find((p) => p.passage_id === selectedPassageId) || passages[0],
    [passages, selectedPassageId],
  );

  // Sync theme to document root
  useEffect(() => {
    document.documentElement.dataset.theme = theme;
    const meta = document.querySelector('meta[name="theme-color"]');
    if (meta) {
      meta.setAttribute('content', theme === 'dark' ? '#0f1513' : '#eff5f1');
    }
    try {
      localStorage.setItem(STORAGE_THEME, theme);
    } catch {
      // ignore
    }
  }, [theme]);

  // Persist connection preset
  useEffect(() => {
    try {
      localStorage.setItem(STORAGE_PRESET, preset);
      localStorage.setItem(STORAGE_CUSTOM_URL, customUrl);
    } catch {
      // ignore
    }
  }, [preset, customUrl]);

  const appendTranscript = useCallback(
    (role: 'user' | 'coach' | 'system' | 'turn_end', text: string) => {
      if (role === 'turn_end') {
        setTranscript((prev) =>
          prev.map((item, idx) =>
            idx === prev.length - 1 ? { ...item, streaming: false } : item,
          ),
        );
        return;
      }
      if (!text.trim()) return;
      setTranscript((prev) => {
        const last = prev[prev.length - 1];
        if (last && last.role === role && last.streaming) {
          const updated = [...prev];
          const needsSpace =
            last.text.length > 0 &&
            !/\s$/.test(last.text) &&
            !/^[\s.,!?;:'")\]-]/.test(text);
          updated[updated.length - 1] = {
            ...last,
            text: last.text + (needsSpace ? ' ' : '') + text,
          };
          return updated;
        }
        return [
          ...prev,
          {
            id: `${Date.now()}-${Math.random().toString(36).slice(2, 7)}`,
            role,
            text,
            timestamp: Date.now(),
            streaming: role !== 'system',
          },
        ].slice(-40);
      });
    },
    [],
  );

  const applySelectedChord = useCallback(
    (chordName: string, playSound = true) => {
      const def = lookupChord(chordName);
      setSelectedChord(chordName);
      if (def) {
        setActiveFrets([...def.frets]);
        setBaseFret(def.mosaicoFret);
        if (playSound) {
          guitarSynth.strumFrets([...def.frets], { staggerMs: 16 });
          setLastStrumFlash((n) => n + 1);
        }
      } else if (playSound) {
        guitarSynth.strumChord(chordName);
        setLastStrumFlash((n) => n + 1);
      }
    },
    [],
  );

  const recordBrowserStroke = useCallback(
    (chordName: string, frets: number[], strength = 0.72, seq?: number) => {
      const rec = recordingRef.current;
      if (!rec) return;
      if (typeof seq === 'number') {
        if (rec.seenSeqs.has(seq)) return;
        rec.seenSeqs.add(seq);
      }
      const now = performance.now();
      const atMs = Math.max(0, Math.round(now - rec.startTimeMs));
      const barDurationMs = rec.passage.beats_per_bar * rec.beatMs;
      const barOffset = Math.min(
        rec.barRange[1] - rec.barRange[0],
        Math.max(0, Math.floor((atMs + 220) / barDurationMs)),
      );
      const bar = rec.barRange[0] + barOffset;
      const expected =
        rec.passage.chords.find((c) => c.bar === bar)?.sound ||
        rec.passage.chords[0]?.sound ||
        'G';
      const notes = notesForFrets(frets);
      const detected = chordName || detectChordFromNotes(notes) || 'Custom';

      const stroke: StrokeRecord = {
        seq,
        bar,
        beat: 1,
        at_ms: atMs,
        expected_chord: expected,
        played_chord: detected,
        timing_offset_ms: Math.round(atMs - barOffset * barDurationMs),
        direction: 'down',
        strength,
        frets: [...frets],
        strings_mask: maskFromFrets(frets),
        notes,
        calibrated: true,
        matches_expected_chord: detected.toLowerCase() === expected.toLowerCase(),
      };

      rec.strokes.push(stroke);
      setActiveBar(bar);

      setTakes((prev) =>
        prev.map((t) =>
          t.take_id === rec.takeId
            ? { ...t, strokes: [...rec.strokes], status: 'recording' }
            : t,
        ),
      );
    },
    [],
  );

  const handleStrum = useCallback(() => {
    guitarSynth.strumFrets(activeFrets, { staggerMs: 16 });
    setLastStrumFlash((n) => n + 1);
    const notes = notesForFrets(activeFrets);
    const chord = selectedChord || detectChordFromNotes(notes) || 'Custom';
    recordBrowserStroke(chord, activeFrets, 0.72);

    // If connected to local bridge, also emit POST /api/strum so Mac CoreAudio + take state stay in sync
    if (hardwareConnected) {
      const base = resolveBaseUrl(endpointConfigRef.current);
      if (base) {
        void fetch(`${base}/api/strum`, {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({
            chord: lookupChord(chord) ? chord : undefined,
            frets: activeFrets,
            fret: baseFret,
            strings_mask: maskFromFrets(activeFrets),
            strength: 0.72,
          }),
        }).catch(() => {});
      }
    }
  }, [activeFrets, baseFret, hardwareConnected, recordBrowserStroke, selectedChord]);

  const handleToggleStringFret = useCallback(
    (stringIdx: number, fret: number) => {
      const next = [...activeFrets];
      next[stringIdx] = fret;
      setActiveFrets(next);
      const notes = notesForFrets(next);
      const matched = detectChordFromNotes(notes);
      setSelectedChord(matched || '');
      if (fret >= 0) {
        guitarSynth.strumFrets(
          next.map((f, idx) => (idx === stringIdx ? f : -1)),
          { staggerMs: 0, volume: 80 },
        );
      }
    },
    [activeFrets],
  );

  const handleChangeBaseFret = useCallback((delta: number) => {
    setBaseFret((prev) => {
      const next = Math.max(0, Math.min(20, prev + delta));
      setActiveFrets((curr) =>
        curr.map((f) => (f >= 0 ? next : -1)),
      );
      setSelectedChord('');
      return next;
    });
  }, []);

  const finishRecordingTake = useCallback(async (session: ActiveRecordingSession) => {
    if (session.finishTimer !== null) {
      window.clearTimeout(session.finishTimer);
      session.finishTimer = null;
    }
    if (recordingRef.current?.takeId === session.takeId) {
      recordingRef.current = null;
    }
    setActiveRecordingTakeId(null);
    setCountInTick(null);

    const localEval = evaluateTakeStrokes(
      session.passage,
      session.barRange,
      session.speed,
      session.strokes,
    );

    const finalizedTake: TakeRecord = {
      take_id: session.takeId,
      take_number: session.takeNumber,
      passage_id: session.passage.passage_id,
      bar_range: session.barRange,
      speed: session.speed,
      status: localEval.strokes.length ? 'complete' : 'no_input',
      started_at: Date.now(),
      strokes: localEval.strokes,
      accuracy_pct: localEval.accuracyPct,
      verdict: localEval.verdict,
      cue: localEval.cue,
    };

    setTakes((prev) =>
      prev.map((t) => (t.take_id === session.takeId ? finalizedTake : t)),
    );
    setSelectedTakeId(session.takeId);

    // Sync with MCP review_take:
    // - On local hardware bridge, omit `strokes` so the bridge grades authoritative `source="player"` + `POST /api/strum` events (never coach count-in).
    // - In stateless Vercel standalone mode, pass the client-captured strokes.
    try {
      const reviewArgs: Record<string, unknown> = { take_id: session.takeId };
      if (!session.isBridgeBacked) {
        reviewArgs.strokes = localEval.strokes;
      }
      const reviewed = await mcpClient.callTool<Record<string, unknown>>(
        endpointConfigRef.current,
        'review_take',
        reviewArgs,
      );
      if (reviewed && typeof reviewed === 'object') {
        const reviewedStrokes = Array.isArray(reviewed.strokes)
          ? (reviewed.strokes as StrokeRecord[])
          : localEval.strokes;
        const cue =
          typeof reviewed.coaching_cue === 'string' && reviewed.coaching_cue
            ? reviewed.coaching_cue
            : localEval.cue;
        const accuracy =
          typeof reviewed.accuracy_pct === 'number'
            ? reviewed.accuracy_pct
            : localEval.accuracyPct;
        const status =
          typeof reviewed.status === 'string'
            ? (reviewed.status as TakeRecord['status'])
            : finalizedTake.status;

        setTakes((prev) =>
          prev.map((t) =>
            t.take_id === session.takeId
              ? {
                  ...t,
                  status,
                  strokes: session.isBridgeBacked
                    ? reviewedStrokes
                    : reviewedStrokes.length
                      ? reviewedStrokes
                      : t.strokes,
                  cue,
                  accuracy_pct: accuracy,
                }
              : t,
          ),
        );
      }
    } catch {
      // Local evaluation already updated the UI cleanly
    }
  }, [mcpClient]);

  const handlePlayDemo = useCallback(
    async (opts?: { passageId?: string; barRange?: [number, number]; speed?: number; repeats?: number }) => {
      if (isPlayingDemo) {
        guitarSynth.stopAll();
        setIsPlayingDemo(false);
        return;
      }
      const passage =
        passagesRef.current.find((p) => p.passage_id === (opts?.passageId || selectedPassageId)) ||
        currentPassage;
      const spd = opts?.speed ?? speed;
      const reps = opts?.repeats ?? 1;
      const range: [number, number] = opts?.barRange ?? [1, passage.bars];
      const beatMs = 60000 / (passage.bpm * spd);

      setIsPlayingDemo(true);
      setSelectedPassageId(passage.passage_id);

      // Notify MCP backend cleanly in parallel
      void mcpClient
        .callTool(endpointConfigRef.current, 'start_practice', {
          passage_id: passage.passage_id,
          mode: 'listen',
          bar_range: range,
          speed: spd,
          repeats: reps,
        })
        .catch(() => {});

      const barsToPlay = passage.chords.filter((c) => c.bar >= range[0] && c.bar <= range[1]);
      const spanBeats = (range[1] - range[0] + 1) * passage.beats_per_bar;
      const seq: Array<{ sound: string; atMs: number; bar: number }> = [];
      for (let r = 0; r < reps; r++) {
        for (const ev of barsToPlay) {
          const relBeat = ev.start_beat - (range[0] - 1) * passage.beats_per_bar;
          seq.push({
            sound: ev.sound,
            atMs: Math.round((r * spanBeats + relBeat) * beatMs),
            bar: ev.bar,
          });
        }
      }

      await guitarSynth.playSequence(seq, {
        staggerMs: 18,
        onStep: (sound, _i, bar) => {
          if (bar) setActiveBar(bar);
          const def = lookupChord(sound);
          setSelectedChord(sound);
          if (def) {
            setActiveFrets([...def.frets]);
            setBaseFret(def.mosaicoFret);
          }
          setLastStrumFlash((n) => n + 1);
        },
      });
      setIsPlayingDemo(false);
    },
    [currentPassage, isPlayingDemo, mcpClient, selectedPassageId, speed],
  );

  const handleStartTake = useCallback(
    async (opts?: { passageId?: string; barRange?: [number, number]; speed?: number }) => {
      // Cancel any prior active recording
      if (recordingRef.current) {
        if (recordingRef.current.finishTimer !== null) {
          window.clearTimeout(recordingRef.current.finishTimer);
        }
        recordingRef.current = null;
      }
      guitarSynth.clearTimers();

      const passage =
        passagesRef.current.find((p) => p.passage_id === (opts?.passageId || selectedPassageId)) ||
        currentPassage;
      const range: [number, number] = opts?.barRange ?? [1, passage.bars];
      const spd = opts?.speed ?? speed;
      const beatMs = 60000 / (passage.bpm * spd);
      const durationMs = Math.round((range[1] - range[0] + 1) * passage.beats_per_bar * beatMs);

      let takeId = `take-${Date.now().toString(36)}`;
      const takeNumber = takesRef.current.length + 1;

      try {
        const res = await mcpClient.callTool<Record<string, unknown>>(
          endpointConfigRef.current,
          'start_practice',
          {
            passage_id: passage.passage_id,
            mode: 'practice',
            bar_range: range,
            speed: spd,
          },
        );
        if (typeof res?.take_id === 'string' && res.take_id) {
          takeId = res.take_id;
        }
      } catch {
        // Fallback to local take ID so browser practice works offline too
      }

      const initialTake: TakeRecord = {
        take_id: takeId,
        take_number: takeNumber,
        passage_id: passage.passage_id,
        bar_range: range,
        speed: spd,
        status: 'cueing',
        started_at: Date.now(),
        strokes: [],
        cue: 'Play after the three high count-in notes.',
      };

      setTakes((prev) => [...prev, initialTake]);
      setSelectedTakeId(takeId);
      setActiveRecordingTakeId(takeId);
      setActiveBar(range[0]);

      const firstChord = passage.chords.find((c) => c.bar === range[0])?.sound;
      if (firstChord) {
        applySelectedChord(firstChord, false);
      }

      const isBridgeBacked =
        endpointConfigRef.current.preset === 'local' ||
        bridgeDetected ||
        hardwareConnected;

      if (!isBridgeBacked) {
        // Standalone browser mode plays 3-beat count-in via Karplus-Strong
        await guitarSynth.playCountIn(beatMs, (tick) => {
          setCountInTick(tick);
        });
        setCountInTick(null);
      } else {
        // Local bridge cues the passage + 3 count-in notes on Mac CoreAudio before recording starts
        await new Promise<void>((resolve) => {
          window.setTimeout(resolve, durationMs + Math.round(beatMs * 3) + 500);
        });
      }

      const session: ActiveRecordingSession = {
        takeId,
        takeNumber,
        passage,
        barRange: range,
        speed: spd,
        startTimeMs: performance.now(),
        beatMs,
        durationMs,
        strokes: [],
        seenSeqs: new Set<number>(),
        isBridgeBacked,
        finishTimer: null,
      };
      recordingRef.current = session;

      setTakes((prev) =>
        prev.map((t) => (t.take_id === takeId ? { ...t, status: 'recording' } : t)),
      );

      // Schedule bar-highlighting guide during recording
      const barsCount = range[1] - range[0] + 1;
      for (let i = 0; i < barsCount; i++) {
        const b = range[0] + i;
        window.setTimeout(() => {
          if (recordingRef.current?.takeId !== takeId) return;
          setActiveBar(b);
        }, Math.round(i * passage.beats_per_bar * beatMs));
      }

      session.finishTimer = window.setTimeout(() => {
        void finishRecordingTake(session);
      }, durationMs + 500);

      return { takeId, takeNumber, durationMs };
    },
    [applySelectedChord, bridgeDetected, currentPassage, finishRecordingTake, hardwareConnected, mcpClient, selectedPassageId, speed],
  );

  const handleReviewLatest = useCallback(async () => {
    if (recordingRef.current) {
      await finishRecordingTake(recordingRef.current);
      return;
    }
    const latest = takesRef.current[takesRef.current.length - 1];
    if (!latest) return;
    const isBridgeBacked =
      endpointConfigRef.current.preset === 'local' || bridgeDetected || hardwareConnected;
    try {
      const reviewArgs: Record<string, unknown> = { take_id: latest.take_id };
      if (!isBridgeBacked) {
        reviewArgs.strokes = latest.strokes;
      }
      const reviewed = await mcpClient.callTool<Record<string, unknown>>(
        endpointConfigRef.current,
        'review_take',
        reviewArgs,
      );
      if (reviewed && typeof reviewed === 'object') {
        const reviewedStrokes = Array.isArray(reviewed.strokes)
          ? (reviewed.strokes as StrokeRecord[])
          : undefined;
        setTakes((prev) =>
          prev.map((t) =>
            t.take_id === latest.take_id
              ? {
                  ...t,
                  status:
                    typeof reviewed.status === 'string'
                      ? (reviewed.status as TakeRecord['status'])
                      : t.status,
                  strokes: reviewedStrokes ?? t.strokes,
                  cue:
                    typeof reviewed.coaching_cue === 'string'
                      ? reviewed.coaching_cue
                      : t.cue,
                  accuracy_pct:
                    typeof reviewed.accuracy_pct === 'number'
                      ? reviewed.accuracy_pct
                      : t.accuracy_pct,
                }
              : t,
          ),
        );
      }
    } catch {
      // keep existing review
    }
  }, [bridgeDetected, finishRecordingTake, hardwareConnected, mcpClient]);

  // Execute MCP tools invoked directly by Gemini Live in Vercel Direct Mode
  const handleDirectCoachToolCall = useCallback(
    async (name: string, args: Record<string, unknown>): Promise<Record<string, unknown>> => {
      if (name === 'airguitar_play_example') {
        const chord = typeof args.chord === 'string' ? args.chord : undefined;
        const sequence = Array.isArray(args.sequence)
          ? args.sequence.filter((s): s is string => typeof s === 'string')
          : undefined;
        const staggerMs = typeof args.stagger_ms === 'number' ? args.stagger_ms : 18;
        const stepMs = typeof args.step_ms === 'number' ? args.step_ms : 650;

        if (sequence && sequence.length) {
          void guitarSynth.playSequence(
            sequence.map((s, idx) => ({ sound: s, atMs: idx * stepMs })),
            {
              staggerMs,
              onStep: (sound) => {
                const def = lookupChord(sound);
                setSelectedChord(sound);
                if (def) {
                  setActiveFrets([...def.frets]);
                  setBaseFret(def.mosaicoFret);
                }
              },
            },
          );
        } else if (chord) {
          applySelectedChord(chord, true);
        }

        try {
          return await mcpClient.callTool(endpointConfigRef.current, name, args);
        } catch {
          return { ok: true, played: true, chord, sequence, backend: 'browser-synth' };
        }
      }

      if (name === 'start_practice') {
        const reqMode = args.mode === 'listen' ? 'listen' : 'practice';
        const passageId =
          typeof args.passage_id === 'string' ? args.passage_id : selectedPassageId;
        const barRange =
          Array.isArray(args.bar_range) && args.bar_range.length === 2
            ? ([Number(args.bar_range[0]), Number(args.bar_range[1])] as [number, number])
            : undefined;
        const reqSpeed = typeof args.speed === 'number' ? args.speed : 1;
        const reqRepeats = typeof args.repeats === 'number' ? args.repeats : 1;

        if (reqMode === 'listen') {
          void handlePlayDemo({
            passageId,
            barRange,
            speed: reqSpeed,
            repeats: reqRepeats,
          });
          return {
            ok: true,
            status: 'queued',
            mode: 'listen',
            passage_id: passageId,
            bar_range: barRange,
            speed: reqSpeed,
            repeats: reqRepeats,
          };
        }

        const started = await handleStartTake({
          passageId,
          barRange,
          speed: reqSpeed,
        });
        return {
          ok: true,
          status: 'queued',
          mode: 'practice',
          take_id: started?.takeId,
          take_number: started?.takeNumber,
          instruction: 'Play after the three high count-in notes.',
        };
      }

      if (name === 'review_take') {
        if (recordingRef.current) {
          await finishRecordingTake(recordingRef.current);
        }
        const targetId =
          typeof args.take_id === 'string' && args.take_id
            ? args.take_id
            : takesRef.current[takesRef.current.length - 1]?.take_id;
        const localTake = takesRef.current.find((t) => t.take_id === targetId);
        const isBridgeBacked =
          endpointConfigRef.current.preset === 'local' || bridgeDetected || hardwareConnected;
        const callArgs: Record<string, unknown> = { ...args };
        if (targetId) callArgs.take_id = targetId;
        if (localTake && !isBridgeBacked) callArgs.strokes = localTake.strokes;

        try {
          const result = await mcpClient.callTool<Record<string, unknown>>(
            endpointConfigRef.current,
            'review_take',
            callArgs,
          );
          if (localTake && typeof result.coaching_cue === 'string') {
            setTakes((prev) =>
              prev.map((t) =>
                t.take_id === localTake.take_id
                  ? { ...t, cue: result.coaching_cue as string }
                  : t,
              ),
            );
          }
          return result;
        } catch {
          if (!localTake) {
            return {
              ok: true,
              status: 'unknown_take',
              coaching_cue: 'Start a practice take first so I can hear your chords.',
            };
          }
          return {
            ok: true,
            take_id: localTake.take_id,
            take_number: localTake.take_number,
            status: localTake.status,
            accuracy_pct: localTake.accuracy_pct ?? 0,
            strokes: localTake.strokes,
            coaching_cue: localTake.cue,
          };
        }
      }

      return mcpClient.callTool(endpointConfigRef.current, name, args);
    },
    [
      applySelectedChord,
      bridgeDetected,
      finishRecordingTake,
      handlePlayDemo,
      handleStartTake,
      hardwareConnected,
      mcpClient,
      selectedPassageId,
    ],
  );

  // Discover MCP tools, health, and passages for the active endpoint
  const refreshConnection = useCallback(async () => {
    setLoadingTools(true);
    const cfg = endpointConfigRef.current;
    try {
      const health = await mcpClient.checkHealth(cfg).catch(() => null);
      const isBridge = health?.mode === 'local-bridge';
      setBridgeDetected(isBridge);
      if (isBridge && cfg.preset === 'vercel') {
        setPreset('local');
      }
      const isHw = Boolean(health?.hardwareConnected);
      setHardwareConnected(isHw);

      setNodes([
        {
          id: 'neck',
          name: 'ESP-Mosaico (airguitar-neck)',
          role: '480×480 AMOLED · 5-point touch · BMI270 IMU',
          board: 'esp-mosaico',
          status: isHw ? 'online' : 'standby',
          detail: isHw
            ? 'Streaming fret & touched strings over kube32'
            : 'Ready when local bridge (:8785) is selected',
        },
        {
          id: 'strum',
          name: 'AtomS3 Lite (airguitar-strum)',
          role: 'Wireless strummer button & LED',
          board: 'atoms3-lite',
          status: isHw ? 'online' : 'simulated',
          detail: isHw ? 'Hardware click & recalibrate active' : 'Browser Spacebar & Strum pad active',
        },
        {
          id: 'synth',
          name: isHw ? 'Mac CoreAudio (airguitar-synth)' : 'Web Audio Karplus-Strong Synth',
          role: '6-string plucked guitar synthesis',
          board: isHw ? 'macos' : 'browser',
          status: isHw ? 'online' : 'simulated',
          detail: isHw
            ? `Live synth via ${health?.synthUrl || '127.0.0.1:17001'}`
            : 'Real-time 6-string synthesis active locally',
        },
      ]);

      await mcpClient.initialize(cfg).catch(() => null);
      const discovered = await mcpClient.listTools(cfg);
      if (discovered.length > 0) {
        setMcpTools(discovered);
      }

      const catalog = await mcpClient
        .callTool<{ passages?: Array<Record<string, unknown>> }>(cfg, 'list_passages', {})
        .catch(() => null);

      if (catalog && Array.isArray(catalog.passages) && catalog.passages.length > 0) {
        const mapped: Passage[] = catalog.passages.map((p) => {
          const id = String(p.passage_id || 'chorus');
          const fallback = DEFAULT_PASSAGES.find((d) => d.passage_id === id) || DEFAULT_PASSAGES[0];
          const barTargets = Array.isArray(p.bar_targets)
            ? (p.bar_targets as Array<{ bar: number; chord: string }>)
            : null;
          const bpm = typeof p.bpm === 'number' ? p.bpm : fallback.bpm;
          const beatsPerBar =
            typeof p.beats_per_bar === 'number' ? p.beats_per_bar : fallback.beats_per_bar;
          const bars = typeof p.bars === 'number' ? p.bars : fallback.bars;

          return {
            passage_id: id,
            label: typeof p.label === 'string' ? p.label : fallback.label,
            subtitle: `${bars} bars · ${
              barTargets
                ? barTargets.map((b) => b.chord).join(' → ')
                : fallback.chords.map((c) => c.sound).join(' → ')
            } at ${bpm} BPM`,
            bpm,
            beats_per_bar: beatsPerBar,
            bars,
            chords: barTargets
              ? barTargets.map((b) => ({
                  bar: b.bar,
                  start_beat: (b.bar - 1) * beatsPerBar,
                  duration_beats: beatsPerBar,
                  sound: b.chord,
                }))
              : fallback.chords,
            melody: fallback.melody,
          };
        });
        setPassages(mapped);
      }
    } catch {
      // Graceful fallback when running standalone without backend
    } finally {
      setLoadingTools(false);
    }
  }, [mcpClient]);

  useEffect(() => {
    void refreshConnection();
  }, [preset, customUrl, refreshConnection]);

  // Subscribe to SSE live hardware stream when in local bridge or custom URL mode
  useEffect(() => {
    if (sseRef.current) {
      sseRef.current.close();
      sseRef.current = null;
    }
    const base = resolveBaseUrl(endpointConfig);
    if (!base) {
      setLiveState(null);
      return;
    }

    let cancelled = false;
    // Fetch initial state snapshot
    void fetch(`${base}/api/state`)
      .then((r) => (r.ok ? r.json() : null))
      .then((data) => {
        if (cancelled || !data) return;
        if (data.live_state) {
          setLiveState({ ...data.live_state, source: 'hardware' });
        }
        if (typeof data.hardware_connected === 'boolean') {
          setHardwareConnected(data.hardware_connected);
        }
      })
      .catch(() => {});

    try {
      const es = new EventSource(`${base}/api/stream`);
      sseRef.current = es;

      es.addEventListener('state', (ev) => {
        try {
          const data = JSON.parse((ev as MessageEvent).data) as Record<string, unknown>;
          const ls = (data.live_state || data) as LiveFretboardState;
          if (ls && typeof ls.fret === 'number') {
            setLiveState({ ...ls, have_state: true, source: 'hardware' });
            setHardwareConnected(true);
          }
        } catch {
          // ignore
        }
      });

      es.addEventListener('strum', (ev) => {
        try {
          const data = JSON.parse((ev as MessageEvent).data) as Record<string, unknown>;
          const src = String(data.source || '').toLowerCase();
          const origin = String(data.origin || '').toLowerCase();
          // Strictly ignore coach demo chords & count-in clicks so they are never graded as student strums.
          if (src === 'coach' || origin.includes('coach') || origin.includes('demo')) {
            return;
          }
          setLastStrumFlash((n) => n + 1);
          // Only record physical hardware strums (`source === 'player'`) into the active take;
          // browser clicks (`source === 'browser'`) are already recorded directly by handleStrum().
          if (src !== 'player') {
            return;
          }
          if (Array.isArray(data.frets)) {
            const frets = data.frets as number[];
            const chord =
              typeof data.chord === 'string' && data.chord
                ? data.chord
                : detectChordFromNotes(notesForFrets(frets)) || '';
            const seq = typeof data.seq === 'number' ? data.seq : undefined;
            recordBrowserStroke(
              chord,
              frets,
              typeof data.strength === 'number' ? data.strength : 0.72,
              seq,
            );
          }
        } catch {
          // ignore
        }
      });

      es.addEventListener('take', (ev) => {
        try {
          const data = JSON.parse((ev as MessageEvent).data) as Record<string, unknown>;
          if (typeof data.take_id === 'string') {
            setTakes((prev) => {
              const exists = prev.some((t) => t.take_id === data.take_id);
              const mapped: TakeRecord = {
                take_id: String(data.take_id),
                take_number:
                  typeof data.take_number === 'number' ? data.take_number : prev.length + 1,
                passage_id: String(
                  (data.selection as Record<string, unknown> | undefined)?.passage_id ||
                    selectedPassageId,
                ),
                bar_range: Array.isArray(
                  (data.selection as Record<string, unknown> | undefined)?.bar_range,
                )
                  ? ((data.selection as Record<string, unknown>).bar_range as [number, number])
                  : [1, 4],
                speed: Number(
                  (data.selection as Record<string, unknown> | undefined)?.speed || 1,
                ),
                status: (data.status as TakeRecord['status']) || 'complete',
                started_at: Date.now(),
                strokes: Array.isArray(data.strokes) ? (data.strokes as StrokeRecord[]) : [],
                accuracy_pct:
                  typeof data.accuracy_pct === 'number' ? data.accuracy_pct : undefined,
                cue:
                  typeof data.coaching_cue === 'string' ? data.coaching_cue : undefined,
              };
              if (exists) {
                return prev.map((t) => (t.take_id === mapped.take_id ? mapped : t));
              }
              return [...prev, mapped];
            });
            setSelectedTakeId(String(data.take_id));
          }
        } catch {
          // ignore
        }
      });
    } catch {
      // SSE unsupported or blocked
    }

    return () => {
      cancelled = true;
      if (sseRef.current) {
        sseRef.current.close();
        sseRef.current = null;
      }
    };
  }, [endpointConfig, recordBrowserStroke, selectedPassageId]);

  // Keyboard shortcuts: 1-5 select & preview chords, Space strums
  useEffect(() => {
    const onKeyDown = (e: KeyboardEvent) => {
      const target = e.target as HTMLElement | null;
      if (
        target &&
        (target.tagName === 'INPUT' ||
          target.tagName === 'TEXTAREA' ||
          target.isContentEditable)
      ) {
        return;
      }
      if (dialogOpen) return;

      if (e.code === 'Space') {
        e.preventDefault();
        handleStrum();
        return;
      }
      const idx = ['Digit1', 'Digit2', 'Digit3', 'Digit4', 'Digit5'].indexOf(e.code);
      if (idx >= 0 && QUICK_CHORD_PADS[idx]) {
        e.preventDefault();
        applySelectedChord(QUICK_CHORD_PADS[idx], true);
      }
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [applySelectedChord, dialogOpen, handleStrum]);

  const handleCoachToolEvent = useCallback((ev: ToolLifecycleEvent) => {
    const meta = describeToolCall(ev.name, ev.args);
    if (ev.phase === 'start') {
      const entry: ActiveToolCall = {
        id: ev.id,
        name: ev.name,
        label: meta.label,
        argSummary: meta.argSummary,
        startedAt: Date.now(),
      };
      setActiveTools((prev) => [...prev.filter((t) => t.id !== ev.id), entry]);
      return;
    }

    // Keep the M3 progress banner visible for at least 260ms so even ultra-fast (<10ms) local MCP calls
    // clearly show the in-progress -> completed transition.
    setActiveTools((prev) => {
      const match = prev.find((t) => t.id === ev.id || t.name === ev.name);
      const elapsed = match ? Date.now() - match.startedAt : 260;
      const delay = Math.max(0, 260 - elapsed);
      if (delay > 0) {
        window.setTimeout(() => {
          setActiveTools((curr) => curr.filter((t) => t.id !== ev.id && t.id !== match?.id));
        }, delay);
        return prev;
      }
      return prev.filter((t) => t.id !== ev.id && t.id !== match?.id);
    });

    setTranscript((prev) => {
      // Close any streaming text turn before inserting the completed tool pill
      const closed = prev.map((item, idx) =>
        idx === prev.length - 1 && item.streaming ? { ...item, streaming: false } : item,
      );
      return [
        ...closed,
        {
          id: `tool-${ev.id}-${Date.now()}`,
          role: 'tool' as const,
          text: meta.label,
          timestamp: Date.now(),
          toolName: ev.name,
          toolLabel: meta.label,
          argSummary: meta.argSummary,
          durationMs: ev.durationMs,
          ok: ev.ok !== false,
        },
      ].slice(-50);
    });
  }, []);

  // Start/Stop Gemini Live Voice Coach
  const startVoiceCoach = useCallback(
    async (withMic = true) => {
      if (liveClientRef.current?.isActive()) return;
      setCoachError(null);

      const useBridge =
        preset === 'local' ||
        bridgeDetected ||
        (preset === 'custom' && (hardwareConnected || Boolean(customUrl.trim())));
      const bridgeBase =
        resolveBaseUrl(endpointConfigRef.current) ||
        (isServedFromLocalBridge() ? window.location.origin : 'http://127.0.0.1:8785');
      const client = new GeminiLiveCoachClient({
        mode: useBridge ? 'bridge' : 'direct',
        bridgeBaseUrl: useBridge ? bridgeBase : undefined,
        tokenEndpoint: '/api/live-token',
        voiceName: 'Aoede',
        onState: (state, label) => {
          setCoachState(state);
          setCoachStatusLabel(label);
          if (state === 'idle') {
            setCoachActive(false);
            setActiveTools([]);
            setMicLevel(0);
            setSpeakerLevel(0);
          }
        },
        onTranscript: (role, text) => {
          appendTranscript(role, text);
        },
        onLevel: (kind, rms) => {
          if (kind === 'mic') setMicLevel(rms);
          else setSpeakerLevel(rms);
        },
        onError: (msg) => {
          setCoachError(msg);
        },
        onToolCall: handleDirectCoachToolCall,
        onToolEvent: handleCoachToolEvent,
        onBridgeToolEvent: (phase, payload) => {
          if (phase === 'done' && payload.name === 'review_take') {
            void handleReviewLatest();
          }
        },
      });

      liveClientRef.current = client;
      try {
        await client.start({ withMic });
        setCoachActive(true);
        setCoachMuted(client.isMuted());
      } catch (err) {
        liveClientRef.current = null;
        setCoachActive(false);
        setCoachState('error');
        setCoachStatusLabel('Error');
        setCoachError(err instanceof Error ? err.message : 'Could not connect to voice coach.');
      }
    },
    [appendTranscript, bridgeDetected, customUrl, handleCoachToolEvent, handleDirectCoachToolCall, handleReviewLatest, hardwareConnected, preset],
  );

  const stopVoiceCoach = useCallback(() => {
    liveClientRef.current?.stop();
    liveClientRef.current = null;
    setCoachActive(false);
    setCoachMuted(false);
    setActiveTools([]);
    setCoachState('idle');
    setCoachStatusLabel('Ready');
    setMicLevel(0);
    setSpeakerLevel(0);
  }, []);

  const toggleMute = useCallback(async () => {
    const client = liveClientRef.current;
    if (!client) return;
    if (coachMuted) {
      const ok = await client.enableMic();
      setCoachMuted(!ok);
    } else {
      client.setMuted(true);
      setCoachMuted(true);
    }
  }, [coachMuted]);

  const handleSendTextToCoach = useCallback(
    async (text: string) => {
      setCoachError(null);
      appendTranscript('user', text);
      appendTranscript('turn_end', '');

      if (!liveClientRef.current?.isActive()) {
        await startVoiceCoach(false);
      }
      const sent = liveClientRef.current?.sendText(text);
      if (!sent) {
        // Fallback local command response if Gemini Live token isn't available yet
        const lower = text.toLowerCase();
        if (lower.includes('play') || lower.includes('demo') || lower.includes('hear')) {
          appendTranscript('coach', `Playing ${currentPassage.label}. Listen to the four chords, then try a take.`);
          appendTranscript('turn_end', '');
          void handlePlayDemo();
        } else if (lower.includes('strum') || lower.includes('take') || lower.includes('try')) {
          appendTranscript('coach', 'Starting a practice take. Play after the three high count-in notes.');
          appendTranscript('turn_end', '');
          void handleStartTake();
        } else if (lower.includes('how') || lower.includes('review')) {
          const latest = takesRef.current[takesRef.current.length - 1];
          appendTranscript(
            'coach',
            latest?.cue || 'No takes recorded yet. Start a take first and I will check each bar.',
          );
          appendTranscript('turn_end', '');
        } else {
          appendTranscript(
            'coach',
            `Loaded passages: ${passagesRef.current.map((p) => p.label).join(', ')}. Say "Play Perfect chorus" or "Start a take" to begin.`,
          );
          appendTranscript('turn_end', '');
        }
      }
    },
    [appendTranscript, currentPassage.label, handlePlayDemo, handleStartTake, startVoiceCoach],
  );

  // Cleanup on unmount
  useEffect(() => {
    return () => {
      liveClientRef.current?.stop(true);
      guitarSynth.stopAll();
      sseRef.current?.close();
    };
  }, []);

  const endpointDisplay = resolveMcpTarget(endpointConfig).displayUrl;

  return (
    <div className="app-shell">
      <header className="topbar">
        <div className="topbar-inner">
          <div className="brand-group">
            <div className="brand-mark" aria-hidden="true">
              <GuitarIcon size={18} />
            </div>
            <span className="brand-wordmark">Geektar</span>
          </div>

          <div className="topbar-actions">
            <button
              type="button"
              className={`status-pill-btn${hardwareConnected ? ' live' : ''}`}
              onClick={() => setDialogOpen(true)}
              title="Configure hardware bridge and inspect MCP tools"
            >
              <span className="status-dot" aria-hidden="true" />
              <span>{hardwareConnected ? 'Live ESP-Mosaico' : 'Browser guitar'}</span>
              <SlidersIcon size={15} />
            </button>

            <button
              type="button"
              className="icon-button"
              onClick={() => setTheme((t) => (t === 'dark' ? 'light' : 'dark'))}
              aria-label={theme === 'dark' ? 'Switch to light theme' : 'Switch to dark theme'}
              title={theme === 'dark' ? 'Light theme' : 'Dark theme'}
            >
              {theme === 'dark' ? <SunIcon size={18} /> : <MoonIcon size={18} />}
            </button>
          </div>
        </div>
      </header>

      <main className="studio-main">
        <div className="studio-left">
          <div className="studio-header">
            <div className="studio-header-copy">
              <h1>Practice studio</h1>
              <p className="studio-subtitle">
                Play chords on ESP-Mosaico or the browser fretboard with real-time Gemini Live coaching.
              </p>
            </div>
          </div>

          <section className="surface stage-card" aria-label="Practice stage">
            <div className="stage-toolbar">
              <div className="chips" role="group" aria-label="Select passage">
                {passages.map((p) => (
                  <button
                    key={p.passage_id}
                    type="button"
                    aria-pressed={p.passage_id === currentPassage.passage_id}
                    onClick={() => {
                      setSelectedPassageId(p.passage_id);
                      setActiveBar(1);
                      const first = p.chords[0]?.sound;
                      if (first) applySelectedChord(first, false);
                    }}
                  >
                    {p.label}
                  </button>
                ))}
              </div>

              <div className="segmented" role="group" aria-label="Session mode">
                <button
                  type="button"
                  aria-pressed={mode === 'practice'}
                  onClick={() => setMode('practice')}
                >
                  Practice
                </button>
                <button
                  type="button"
                  aria-pressed={mode === 'listen'}
                  onClick={() => setMode('listen')}
                >
                  Listen
                </button>
              </div>
            </div>

            {/* Bar progression strip */}
            <div className="progression-grid" role="group" aria-label="Passage bars">
              {currentPassage.chords.map((ev) => {
                const hint = lookupChord(ev.sound)?.mosaicoHint;
                return (
                  <button
                    key={`${currentPassage.passage_id}-bar-${ev.bar}`}
                    type="button"
                    className={`bar-slot${activeBar === ev.bar ? ' active' : ''}`}
                    onClick={() => {
                      setActiveBar(ev.bar);
                      applySelectedChord(ev.sound, true);
                    }}
                  >
                    <span className="bar-slot-num tabular">Bar {ev.bar}</span>
                    <span className="bar-slot-chord">{ev.sound}</span>
                    {hint && <span className="bar-slot-hint">{hint}</span>}
                  </button>
                );
              })}
            </div>

            <div className="stage-meta-row">
              <div className="stage-facts tabular">
                <span>
                  Tempo <strong>{Math.round(currentPassage.bpm * speed)} BPM</strong>
                </span>
                <span>
                  Bars <strong>{currentPassage.bars}</strong>
                </span>
                <div className="chips" role="group" aria-label="Tempo speed">
                  {[0.5, 0.75, 1].map((s) => (
                    <button
                      key={s}
                      type="button"
                      aria-pressed={speed === s}
                      onClick={() => setSpeed(s)}
                    >
                      {s === 0.5 ? 'Half speed' : s === 0.75 ? '75%' : 'Full speed'}
                    </button>
                  ))}
                </div>
              </div>

              <div className="stage-actions">
                <button
                  type="button"
                  className="button outlined"
                  onClick={() => void handlePlayDemo()}
                >
                  {isPlayingDemo ? <StopIcon size={14} /> : <PlayIcon size={14} />}
                  <span>{isPlayingDemo ? 'Stop demo' : 'Play demo'}</span>
                </button>

                <button
                  type="button"
                  className="button secondary"
                  onClick={() => {
                    setMode('practice');
                    void handleStartTake();
                  }}
                  disabled={Boolean(activeRecordingTakeId)}
                >
                  <span>
                    {activeRecordingTakeId
                      ? countInTick
                        ? `Count-in ${countInTick}…`
                        : 'Recording…'
                      : 'Start take'}
                  </span>
                </button>
              </div>
            </div>

            <div style={{ borderTop: '1px solid var(--soft-line)', paddingTop: '16px' }}>
              <Fretboard
                selectedChord={selectedChord}
                activeFrets={activeFrets}
                baseFret={baseFret}
                liveState={liveState}
                hardwareConnected={hardwareConnected}
                lastStrumFlash={lastStrumFlash}
                onSelectChord={(chord) => applySelectedChord(chord, true)}
                onStrum={handleStrum}
                onToggleStringFret={handleToggleStringFret}
                onChangeBaseFret={handleChangeBaseFret}
              />
            </div>
          </section>

          <TakeReview
            takes={takes}
            selectedTakeId={selectedTakeId}
            activeRecordingTakeId={activeRecordingTakeId}
            countInTick={countInTick}
            onSelectTake={setSelectedTakeId}
            onStartTake={() => void handleStartTake()}
            onReviewLatest={() => void handleReviewLatest()}
          />
        </div>

        <div className="studio-right">
          <VoiceCoachPanel
            coachState={coachState}
            coachStatusLabel={coachStatusLabel}
            active={coachActive}
            muted={coachMuted}
            micLevel={micLevel}
            speakerLevel={speakerLevel}
            activeTools={activeTools}
            transcript={transcript}
            errorMessage={coachError}
            onStartVoice={() => void startVoiceCoach(true)}
            onStopVoice={stopVoiceCoach}
            onToggleMute={() => void toggleMute()}
            onSendText={(t) => void handleSendTextToCoach(t)}
          />
        </div>
      </main>

      <HardwareDialog
        open={dialogOpen}
        preset={preset}
        customUrl={customUrl}
        endpointDisplay={endpointDisplay}
        hardwareConnected={hardwareConnected}
        nodes={nodes}
        tools={mcpTools}
        logs={mcpLogs}
        loadingTools={loadingTools}
        onClose={() => setDialogOpen(false)}
        onSelectPreset={(next) => setPreset(next)}
        onSaveCustomUrl={(url) => {
          setCustomUrl(url.trim());
          setPreset('custom');
        }}
        onRefresh={() => void refreshConnection()}
      />
    </div>
  );
}

export default App;
