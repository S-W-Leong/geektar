import type { CoachState } from '../lib/types';

export type LiveConnectionMode = 'direct' | 'bridge';

export interface ToolLifecycleEvent {
  phase: 'start' | 'done';
  id: string;
  name: string;
  args?: Record<string, unknown>;
  durationMs?: number;
  ok?: boolean;
  error?: string;
}

export interface LiveClientOptions {
  mode: LiveConnectionMode;
  /** For bridge mode, base HTTP(S) URL such as http://127.0.0.1:8785 */
  bridgeBaseUrl?: string;
  /** For direct mode, token endpoint (defaults to /api/live-token) */
  tokenEndpoint?: string;
  voiceName?: string;
  onState: (state: CoachState, label: string) => void;
  onTranscript: (role: 'user' | 'coach' | 'turn_end', text: string) => void;
  onLevel: (kind: 'mic' | 'speaker', rms: number) => void;
  onError: (message: string) => void;
  /** Direct mode executes MCP tools in the client and returns JSON result to Gemini Live */
  onToolCall: (name: string, args: Record<string, unknown>) => Promise<Record<string, unknown>>;
  /** Unified tool lifecycle callback for both bridge and direct modes */
  onToolEvent?: (event: ToolLifecycleEvent) => void;
  /** Bridge mode notifies UI when server runs a tool */
  onBridgeToolEvent?: (phase: 'start' | 'done', payload: Record<string, unknown>) => void;
}

const COACH_SYSTEM_INSTRUCTION = [
  'You are Geektar, a warm, concise guitar coach.',
  'LANGUAGE RULE: Always speak and respond strictly in English only, regardless of accent, background noise, or phrasing. Never switch to any other language.',
  'Help a player listen to passages (Perfect chorus, Warmup, G to C Drill) and practice strumming chords on the Geektar air guitar or browser fretboard.',
  'Speak in short, plain sentences (one or two sentences per turn). Never mention JSON, MCP, APIs, endpoints, or technical IDs.',
  'Always give one concrete musical cue at a time.',
  'Use list_passages when asked what songs or drills are loaded.',
  'Use start_practice with mode="listen" when asked to play, demo, or show a passage or bar range (e.g. half speed is 0.5). Acknowledge briefly and leave space to hear the guitar.',
  'Use start_practice with mode="practice" when the player wants to strum a take. Tell them to play after the three high count-in notes.',
  'Use review_take when they ask how they did. Name one specific bar or chord difference and give one clear fix. When Take 2 fixes Take 1, celebrate what improved.',
  'Use airguitar_play_example when asked to hear a single chord or progression (e.g. G, Em, C, D, Am).',
  'Mosaico single-fret shapes: G is fret 0 strings 4-3-2; Em is fret 0 strings 3-2-1; C is fret 5 strings 4-3-2; D is fret 7 strings 4-3-2 (string 1 is high E).',
].join(' ');

const LIVE_FUNCTION_DECLARATIONS = [
  {
    name: 'list_passages',
    description: 'List loaded guitar passages, tempo, bars, chord progressions, and melody counts.',
    behavior: 'NON_BLOCKING',
    parameters: {
      type: 'OBJECT',
      properties: {},
    },
  },
  {
    name: 'start_practice',
    description:
      'Play a demo passage (mode="listen") or start a scored chord take with count-in (mode="practice").',
    behavior: 'NON_BLOCKING',
    parameters: {
      type: 'OBJECT',
      properties: {
        passage_id: {
          type: 'STRING',
          description: 'Passage ID: chorus, warmup, or test-g-to-c',
        },
        mode: {
          type: 'STRING',
          enum: ['listen', 'practice'],
          description: 'listen plays a demo; practice cues chords and records a take',
        },
        bar_range: {
          type: 'ARRAY',
          items: { type: 'INTEGER' },
          description: 'Optional inclusive 1-based [startBar, endBar], e.g. [2, 2]',
        },
        note_range: {
          type: 'ARRAY',
          items: { type: 'INTEGER' },
          description: 'Optional inclusive 1-based [startNote, endNote] in listen mode',
        },
        speed: {
          type: 'NUMBER',
          description: 'Playback speed multiplier from 0.25 to 2.0 (0.5 is half speed)',
        },
        repeats: {
          type: 'INTEGER',
          description: 'Number of repeats in listen mode (1 to 4)',
        },
      },
    },
  },
  {
    name: 'review_take',
    description:
      'Review the latest or specified practice take, comparing expected vs played chords, timing, and improvement across takes.',
    behavior: 'NON_BLOCKING',
    parameters: {
      type: 'OBJECT',
      properties: {
        take_id: {
          type: 'STRING',
          description: 'Optional take ID; omit to review the most recent take',
        },
      },
    },
  },
  {
    name: 'airguitar_play_example',
    description: 'Play a single guitar chord, custom fingering, or chord sequence out loud.',
    behavior: 'NON_BLOCKING',
    parameters: {
      type: 'OBJECT',
      properties: {
        chord: {
          type: 'STRING',
          description: 'Named chord (G, Em, C, D, Am, E, A, Dm, F, Bm) or single note (E4)',
        },
        sequence: {
          type: 'ARRAY',
          items: { type: 'STRING' },
          description: 'Sequence of chords or notes, e.g. ["G", "Em", "C", "D"]',
        },
        stagger_ms: {
          type: 'INTEGER',
          description: 'Delay between strings in ms (15 for strum, 150 for slow arpeggio)',
        },
        step_ms: {
          type: 'INTEGER',
          description: 'Delay between sequence steps in ms (default 650)',
        },
      },
    },
  },
  {
    name: 'airguitar_read_notes',
    description: 'Read recent played strums and current fretboard state.',
    behavior: 'NON_BLOCKING',
    parameters: {
      type: 'OBJECT',
      properties: {
        source: {
          type: 'STRING',
          enum: ['player', 'coach', 'all'],
        },
        limit: { type: 'INTEGER' },
      },
    },
  },
  {
    name: 'get_live_state',
    description: 'Get live fretboard fret, touched strings, active take, and connected hardware status.',
    behavior: 'NON_BLOCKING',
    parameters: {
      type: 'OBJECT',
      properties: {},
    },
  },
];

function arrayBufferToBase64(buffer: ArrayBuffer): string {
  const bytes = new Uint8Array(buffer);
  let binary = '';
  const chunkSize = 0x4000;
  for (let i = 0; i < bytes.length; i += chunkSize) {
    const slice = bytes.subarray(i, Math.min(i + chunkSize, bytes.length));
    binary += String.fromCharCode(...slice);
  }
  return btoa(binary);
}

function base64ToArrayBuffer(base64: string): ArrayBuffer {
  const binary = atob(base64);
  const bytes = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i++) {
    bytes[i] = binary.charCodeAt(i);
  }
  return bytes.buffer;
}

const WORKLET_CODE = `
class GeektarPcm16kProcessor extends AudioWorkletProcessor {
  constructor(options) {
    super();
    this.inRate = (options.processorOptions && options.processorOptions.inRate) || 48000;
    this.ratio = this.inRate / 16000;
    this.pos = 0;
    this.outBuf = new Int16Array(640); // 40ms @ 16kHz
    this.outIdx = 0;
  }
  process(inputs) {
    const input = inputs[0];
    if (!input || !input[0]) return true;
    const ch = input[0];
    let sumSq = 0;
    for (let i = 0; i < ch.length; i++) sumSq += ch[i] * ch[i];
    const rms = Math.sqrt(sumSq / ch.length);

    let idx = this.pos;
    while (idx < ch.length) {
      const i0 = Math.floor(idx);
      const i1 = Math.min(i0 + 1, ch.length - 1);
      const frac = idx - i0;
      const s = ch[i0] + (ch[i1] - ch[i0]) * frac;
      const clamped = Math.max(-1, Math.min(1, s));
      this.outBuf[this.outIdx++] = clamped < 0 ? clamped * 0x8000 : clamped * 0x7FFF;
      if (this.outIdx >= this.outBuf.length) {
        const copy = this.outBuf.buffer.slice(0);
        this.port.postMessage({ pcm: copy, rms }, [copy]);
        this.outIdx = 0;
      }
      idx += this.ratio;
    }
    this.pos = idx - ch.length;
    return true;
  }
}
registerProcessor('geektar-pcm16k-processor', GeektarPcm16kProcessor);
`;

export class GeminiLiveCoachClient {
  private opts: LiveClientOptions;
  private ws: WebSocket | null = null;
  private micStream: MediaStream | null = null;
  private captureCtx: AudioContext | null = null;
  private playCtx: AudioContext | null = null;
  private workletNode: AudioWorkletNode | null = null;
  private sourceNode: MediaStreamAudioSourceNode | null = null;
  private activeSources: AudioBufferSourceNode[] = [];
  private nextPlayTime = 0;
  private active = false;
  private muted = false;
  private speaking = false;
  private mode: LiveConnectionMode;

  constructor(opts: LiveClientOptions) {
    this.opts = opts;
    this.mode = opts.mode;
  }

  public isActive(): boolean {
    return this.active;
  }

  public isMuted(): boolean {
    return this.muted;
  }

  public async start(opts: boolean | { withMic?: boolean } = true): Promise<void> {
    if (this.active) return;
    const withMic = typeof opts === 'boolean' ? opts : opts.withMic !== false;
    this.opts.onState('connecting', 'Connecting');

    const AudioCtx =
      window.AudioContext ||
      (window as unknown as { webkitAudioContext: typeof AudioContext }).webkitAudioContext;

    this.playCtx = new AudioCtx({ sampleRate: 24000 });
    void this.playCtx.resume().catch(() => {});
    this.nextPlayTime = this.playCtx.currentTime;

    // Connect WebSocket FIRST so text prompts and playback work immediately without blocking on mic prompts.
    if (this.mode === 'bridge') {
      await this.connectBridge();
    } else {
      await this.connectDirect();
    }

    if (withMic) {
      await this.enableMic();
    } else {
      this.muted = true;
    }
  }

  public async enableMic(): Promise<boolean> {
    if (this.micStream) {
      this.muted = false;
      return true;
    }
    try {
      this.micStream = await navigator.mediaDevices.getUserMedia({
        audio: {
          channelCount: 1,
          echoCancellation: true,
          noiseSuppression: true,
          autoGainControl: true,
        },
      });
      await this.startMicCapture();
      this.muted = false;
      return true;
    } catch (err) {
      this.muted = true;
      const msg =
        err instanceof Error
          ? `Microphone unavailable (${err.message}) — text & voice playback stay active.`
          : 'Microphone unavailable — text & voice playback stay active.';
      this.opts.onError(msg);
      return false;
    }
  }

  private async connectBridge(): Promise<void> {
    const base = (this.opts.bridgeBaseUrl || 'http://127.0.0.1:8785').replace(/\/+$/, '');
    const wsBase = base.replace(/^http:/i, 'ws:').replace(/^https:/i, 'wss:');
    const voice = encodeURIComponent(this.opts.voiceName || 'Aoede');
    const wsUrl = `${wsBase}/live?voice=${voice}`;

    await new Promise<void>((resolve, reject) => {
      const ws = new WebSocket(wsUrl);
      ws.binaryType = 'arraybuffer';
      this.ws = ws;
      let settled = false;
      const connectTimer = window.setTimeout(() => {
        if (!settled) {
          settled = true;
          try {
            ws.close();
          } catch {
            // ignore
          }
          reject(new Error('Timed out connecting to Geektar bridge on ' + base));
        }
      }, 12000);

      const finish = (err?: Error) => {
        if (settled) return;
        settled = true;
        window.clearTimeout(connectTimer);
        if (err) reject(err);
        else resolve();
      };

      ws.onmessage = (ev) => {
        if (ev.data instanceof ArrayBuffer) {
          this.enqueuePcm24k(ev.data);
          return;
        }
        let msg: Record<string, unknown>;
        try {
          msg = JSON.parse(String(ev.data)) as Record<string, unknown>;
        } catch {
          return;
        }
        const type = String(msg.type || '');
        if (type === 'ready') {
          this.active = true;
          this.opts.onState('listening', 'Listening');
          finish();
        } else if (type === 'error') {
          const message = String(msg.message || 'Voice coach connection error');
          finish(new Error(message));
          this.opts.onError(message);
        } else if (type === 'closed' || type === 'offline') {
          this.opts.onState('idle', 'Ready');
          this.stop(true);
        } else if (type === 'interrupted') {
          this.clearPlayback();
          this.opts.onState('listening', 'Listening');
        } else if (type === 'input_transcript' && typeof msg.text === 'string') {
          this.opts.onTranscript('user', msg.text);
        } else if (type === 'output_transcript' && typeof msg.text === 'string') {
          this.opts.onTranscript('coach', msg.text);
        } else if (type === 'turn_complete') {
          this.opts.onTranscript('turn_end', '');
          if (!this.speaking) this.opts.onState('listening', 'Listening');
        } else if (type === 'interaction_status') {
          if (msg.status === 'IN_PROGRESS') {
            this.opts.onState('checking', 'Checking take');
          } else if (msg.status === 'IDLE' && !this.speaking) {
            this.opts.onState('listening', 'Listening');
          }
        } else if (type === 'tool_start') {
          this.opts.onState('checking', 'Checking take');
          const toolName = String(msg.name || '');
          const toolId = String(msg.id || `${toolName}-${Date.now()}`);
          const toolArgs =
            msg.args && typeof msg.args === 'object' ? (msg.args as Record<string, unknown>) : {};
          this.opts.onToolEvent?.({
            phase: 'start',
            id: toolId,
            name: toolName,
            args: toolArgs,
          });
          this.opts.onBridgeToolEvent?.('start', msg);
        } else if (type === 'tool_done') {
          const toolName = String(msg.name || '');
          const toolId = String(msg.id || toolName);
          const toolArgs =
            msg.args && typeof msg.args === 'object' ? (msg.args as Record<string, unknown>) : {};
          const resObj =
            msg.result && typeof msg.result === 'object'
              ? (msg.result as Record<string, unknown>)
              : undefined;
          const ok = resObj ? resObj.ok !== false && !resObj.error : true;
          const durationMs =
            typeof msg.ms === 'number'
              ? msg.ms
              : typeof msg.duration_ms === 'number'
                ? msg.duration_ms
                : undefined;
          this.opts.onToolEvent?.({
            phase: 'done',
            id: toolId,
            name: toolName,
            args: toolArgs,
            durationMs,
            ok,
            error: typeof resObj?.error === 'string' ? resObj.error : undefined,
          });
          this.opts.onBridgeToolEvent?.('done', msg);
          if (!this.speaking) this.opts.onState('listening', 'Listening');
        }
      };

      ws.onerror = () => {
        finish(new Error('Could not connect to local Geektar bridge on ' + base));
      };

      ws.onclose = (ev) => {
        if (!settled) {
          finish(new Error(ev.reason || `Bridge voice socket closed (code ${ev.code})`));
          return;
        }
        if (this.active) {
          this.active = false;
          this.opts.onState('idle', 'Ready');
        }
      };
    });
  }

  private async connectDirect(): Promise<void> {
    const tokenEndpoint = this.opts.tokenEndpoint || '/api/live-token';
    const res = await fetch(tokenEndpoint, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json', Accept: 'application/json' },
      body: JSON.stringify({ voice: this.opts.voiceName || 'Aoede' }),
    });
    if (!res.ok) {
      const errText = await res.text().catch(() => '');
      throw new Error(errText || `Could not start voice session (HTTP ${res.status})`);
    }
    const tokenData = (await res.json()) as {
      token?: string;
      wsUrl?: string;
      model?: string;
      error?: string;
    };
    if (!tokenData.wsUrl) {
      throw new Error(tokenData.error || 'Voice token response missing WebSocket URL.');
    }

    const model = tokenData.model || 'models/gemini-3.8-live-extended-thinking';

    await new Promise<void>((resolve, reject) => {
      const ws = new WebSocket(tokenData.wsUrl as string);
      this.ws = ws;
      let settled = false;
      const connectTimer = window.setTimeout(() => {
        if (!settled) {
          settled = true;
          try {
            ws.close();
          } catch {
            // ignore
          }
          reject(new Error('Timed out connecting to Gemini Live session.'));
        }
      }, 12000);

      const finish = (err?: Error) => {
        if (settled) return;
        settled = true;
        window.clearTimeout(connectTimer);
        if (err) reject(err);
        else resolve();
      };

      ws.onopen = () => {
        const setupFrame = {
          setup: {
            model,
            generationConfig: {
              responseModalities: ['AUDIO'],
              thinkingConfig: { thinkingLevel: 'low' },
              speechConfig: {
                voiceConfig: {
                  prebuiltVoiceConfig: {
                    voiceName: this.opts.voiceName || 'Aoede',
                  },
                },
              },
            },
            systemInstruction: {
              parts: [{ text: COACH_SYSTEM_INSTRUCTION }],
            },
            inputAudioTranscription: {},
            outputAudioTranscription: {},
            tools: [
              {
                functionDeclarations: LIVE_FUNCTION_DECLARATIONS,
              },
            ],
          },
        };
        ws.send(JSON.stringify(setupFrame));
      };

      ws.onmessage = async (ev) => {
        let rawText = '';
        if (typeof ev.data === 'string') {
          rawText = ev.data;
        } else if (ev.data instanceof Blob) {
          rawText = await ev.data.text();
        } else if (ev.data instanceof ArrayBuffer) {
          rawText = new TextDecoder().decode(ev.data);
        }
        if (!rawText) return;

        let msg: Record<string, unknown>;
        try {
          msg = JSON.parse(rawText) as Record<string, unknown>;
        } catch {
          return;
        }

        if ('setupComplete' in msg) {
          this.active = true;
          this.opts.onState('listening', 'Listening');
          finish();
          return;
        }

        if (msg.interactionStatus === 'IN_PROGRESS') {
          this.opts.onState('checking', 'Checking take');
        } else if (msg.interactionStatus === 'IDLE' && !this.speaking) {
          this.opts.onState('listening', 'Listening');
        }

        const serverContent = msg.serverContent as Record<string, unknown> | undefined;
        if (serverContent) {
          if (serverContent.interrupted) {
            this.clearPlayback();
            this.opts.onState('listening', 'Listening');
          }

          const inputTx = serverContent.inputTranscription as { text?: string } | undefined;
          if (inputTx?.text) {
            this.opts.onTranscript('user', inputTx.text);
          }

          const outputTx = serverContent.outputTranscription as { text?: string } | undefined;
          if (outputTx?.text) {
            this.opts.onTranscript('coach', outputTx.text);
          }

          const modelTurn = serverContent.modelTurn as {
            parts?: Array<{
              inlineData?: { data?: string; mimeType?: string };
              text?: string;
            }>;
          } | undefined;

          if (Array.isArray(modelTurn?.parts)) {
            for (const part of modelTurn.parts) {
              if (part.inlineData?.data) {
                const pcmBuf = base64ToArrayBuffer(part.inlineData.data);
                this.enqueuePcm24k(pcmBuf);
              }
            }
          }

          if (serverContent.turnComplete) {
            this.opts.onTranscript('turn_end', '');
            if (!this.speaking) {
              this.opts.onState('listening', 'Listening');
            }
          }
        }

        const toolCall = msg.toolCall as {
          functionCalls?: Array<{ id?: string; name?: string; args?: Record<string, unknown> }>;
        } | undefined;

        if (Array.isArray(toolCall?.functionCalls) && toolCall.functionCalls.length > 0) {
          this.opts.onState('checking', 'Checking take');
          void this.handleDirectToolCalls(toolCall.functionCalls);
        }
      };

      ws.onerror = () => {
        if (!settled) {
          finish(new Error('Voice WebSocket failed to connect.'));
        } else {
          this.opts.onError('Voice connection interrupted.');
        }
      };

      ws.onclose = (ev) => {
        if (!settled) {
          finish(new Error(ev.reason || `Voice session closed (code ${ev.code})`));
        } else if (this.active) {
          this.active = false;
          this.opts.onState('idle', 'Ready');
        }
      };
    });
  }

  private async handleDirectToolCalls(
    calls: Array<{ id?: string; name?: string; args?: Record<string, unknown> }>,
  ): Promise<void> {
    const responses = await Promise.all(
      calls.map(async (call) => {
        const name = call.name || '';
        const id = call.id || `${name}-${Date.now()}`;
        const args = call.args && typeof call.args === 'object' ? call.args : {};
        const started = performance.now();
        this.opts.onToolEvent?.({ phase: 'start', id, name, args });
        try {
          const result = await this.opts.onToolCall(name, args);
          const durationMs = Math.round(performance.now() - started);
          const ok = result.ok !== false && !result.error;
          this.opts.onToolEvent?.({
            phase: 'done',
            id,
            name,
            args,
            durationMs,
            ok,
            error: typeof result.error === 'string' ? result.error : undefined,
          });
          return { id, name, response: { result } };
        } catch (err) {
          const durationMs = Math.round(performance.now() - started);
          const errMsg = err instanceof Error ? err.message : 'Tool execution failed';
          this.opts.onToolEvent?.({
            phase: 'done',
            id,
            name,
            args,
            durationMs,
            ok: false,
            error: errMsg,
          });
          return {
            id,
            name,
            response: {
              error: errMsg,
            },
          };
        }
      }),
    );

    if (this.ws && this.ws.readyState === WebSocket.OPEN) {
      this.ws.send(
        JSON.stringify({
          toolResponse: {
            functionResponses: responses,
          },
        }),
      );
    }
    if (!this.speaking && this.active) {
      this.opts.onState('listening', 'Listening');
    }
  }

  private async startMicCapture(): Promise<void> {
    if (!this.micStream) return;
    const AudioCtx =
      window.AudioContext ||
      (window as unknown as { webkitAudioContext: typeof AudioContext }).webkitAudioContext;

    this.captureCtx = new AudioCtx();
    await this.captureCtx.resume();
    const inRate = this.captureCtx.sampleRate;

    const blob = new Blob([WORKLET_CODE], { type: 'application/javascript' });
    const url = URL.createObjectURL(blob);
    await this.captureCtx.audioWorklet.addModule(url);
    URL.revokeObjectURL(url);

    this.sourceNode = this.captureCtx.createMediaStreamSource(this.micStream);
    this.workletNode = new AudioWorkletNode(this.captureCtx, 'geektar-pcm16k-processor', {
      processorOptions: { inRate },
    });

    this.workletNode.port.onmessage = (e: MessageEvent<{ pcm: ArrayBuffer; rms: number }>) => {
      if (!this.active || !this.ws || this.ws.readyState !== WebSocket.OPEN) return;
      const rms = e.data.rms || 0;
      if (this.muted) {
        this.opts.onLevel('mic', 0);
        return;
      }

      if (this.mode === 'bridge') {
        this.ws.send(e.data.pcm);
      } else {
        const b64 = arrayBufferToBase64(e.data.pcm);
        this.ws.send(
          JSON.stringify({
            realtimeInput: {
              audio: {
                data: b64,
                mimeType: 'audio/pcm;rate=16000',
              },
            },
          }),
        );
      }
      this.opts.onLevel('mic', Math.min(1, rms * 6));
    };

    this.sourceNode.connect(this.workletNode);
  }

  private enqueuePcm24k(arrayBuffer: ArrayBuffer): void {
    if (!this.playCtx) return;
    const i16 = new Int16Array(arrayBuffer);
    if (!i16.length) return;

    const f32 = new Float32Array(i16.length);
    let sumSq = 0;
    for (let i = 0; i < i16.length; i++) {
      const v = i16[i] / 32768;
      f32[i] = v;
      sumSq += v * v;
    }
    const rms = Math.sqrt(sumSq / i16.length);
    this.opts.onLevel('speaker', Math.min(1, rms * 4.5));

    const buf = this.playCtx.createBuffer(1, f32.length, 24000);
    buf.getChannelData(0).set(f32);
    const src = this.playCtx.createBufferSource();
    src.buffer = buf;
    src.connect(this.playCtx.destination);

    const now = this.playCtx.currentTime;
    const startAt = Math.max(now + 0.015, this.nextPlayTime);
    src.start(startAt);
    this.nextPlayTime = startAt + buf.duration;
    this.activeSources.push(src);

    if (!this.speaking) {
      this.speaking = true;
      this.opts.onState('speaking', 'Speaking');
    }

    src.onended = () => {
      const idx = this.activeSources.indexOf(src);
      if (idx >= 0) this.activeSources.splice(idx, 1);
      if (!this.activeSources.length) {
        this.speaking = false;
        this.opts.onLevel('speaker', 0);
        if (this.active) {
          this.opts.onState('listening', 'Listening');
        }
      }
    };
  }

  private clearPlayback(): void {
    for (const src of this.activeSources) {
      try {
        src.stop();
      } catch {
        // ignore
      }
    }
    this.activeSources = [];
    this.speaking = false;
    if (this.playCtx) this.nextPlayTime = this.playCtx.currentTime;
    this.opts.onLevel('speaker', 0);
  }

  public setMuted(muted: boolean): void {
    this.muted = muted;
    if (muted && this.ws && this.ws.readyState === WebSocket.OPEN) {
      if (this.mode === 'bridge') {
        this.ws.send(JSON.stringify({ type: 'audio_end' }));
      } else {
        this.ws.send(JSON.stringify({ realtimeInput: { audioStreamEnd: true } }));
      }
    }
  }

  public sendText(text: string): boolean {
    if (!this.active || !this.ws || this.ws.readyState !== WebSocket.OPEN) return false;
    if (this.mode === 'bridge') {
      this.ws.send(JSON.stringify({ type: 'text', text }));
    } else {
      this.ws.send(JSON.stringify({ realtimeInput: { text } }));
    }
    return true;
  }

  public stop(keepState = false): void {
    this.active = false;
    this.clearPlayback();
    if (this.workletNode) {
      try {
        this.workletNode.disconnect();
      } catch {
        // ignore
      }
      this.workletNode = null;
    }
    if (this.sourceNode) {
      try {
        this.sourceNode.disconnect();
      } catch {
        // ignore
      }
      this.sourceNode = null;
    }
    if (this.micStream) {
      this.micStream.getTracks().forEach((t) => t.stop());
      this.micStream = null;
    }
    if (this.captureCtx) {
      try {
        void this.captureCtx.close();
      } catch {
        // ignore
      }
      this.captureCtx = null;
    }
    if (this.playCtx) {
      try {
        void this.playCtx.close();
      } catch {
        // ignore
      }
      this.playCtx = null;
    }
    if (this.ws) {
      try {
        this.ws.close();
      } catch {
        // ignore
      }
      this.ws = null;
    }
    if (!keepState) {
      this.opts.onState('idle', 'Ready');
    }
  }
}
