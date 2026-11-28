import { lookupChord, noteToFreqHz, stringFreqHz } from '../lib/guitar';

export interface StrumOptions {
  staggerMs?: number;
  volume?: number; // 0..100
  direction?: 'down' | 'up';
  decay?: number;
}

/**
 * Web Audio Karplus-Strong 6-string acoustic guitar synthesizer.
 * Renders physically-modeled plucked strings into AudioBuffers with warm acoustic
 * body resonance so browser users hear crisp, realistic guitar sound immediately.
 */
export class KarplusStrongGuitar {
  private ctx: AudioContext | null = null;
  private masterGain: GainNode | null = null;
  private bodyFilter: BiquadFilterNode | null = null;
  private warmthFilter: BiquadFilterNode | null = null;
  private activeNodes: Set<AudioBufferSourceNode> = new Set();
  private timers: Set<number> = new Set();

  private ensureContext(): AudioContext {
    if (!this.ctx) {
      const AudioCtx = window.AudioContext || (window as unknown as { webkitAudioContext: typeof AudioContext }).webkitAudioContext;
      this.ctx = new AudioCtx();
      this.bodyFilter = this.ctx.createBiquadFilter();
      this.bodyFilter.type = 'peaking';
      this.bodyFilter.frequency.value = 185;
      this.bodyFilter.Q.value = 1.1;
      this.bodyFilter.gain.value = 3.2;

      this.warmthFilter = this.ctx.createBiquadFilter();
      this.warmthFilter.type = 'lowpass';
      this.warmthFilter.frequency.value = 4400;
      this.warmthFilter.Q.value = 0.55;

      this.masterGain = this.ctx.createGain();
      this.masterGain.gain.value = 0.72;

      this.bodyFilter.connect(this.warmthFilter);
      this.warmthFilter.connect(this.masterGain);
      this.masterGain.connect(this.ctx.destination);
    }
    if (this.ctx.state === 'suspended') {
      void this.ctx.resume();
    }
    return this.ctx;
  }

  private renderPluckBuffer(freqHz: number, durationSec: number, brightness = 0.55, decay = 0.9965): AudioBuffer {
    const ctx = this.ensureContext();
    const sr = ctx.sampleRate;
    const totalSamples = Math.max(1024, Math.floor(sr * durationSec));
    const buffer = ctx.createBuffer(1, totalSamples, sr);
    const out = buffer.getChannelData(0);

    const period = Math.max(2, Math.round(sr / Math.max(55, Math.min(2000, freqHz))));
    const ring = new Float32Array(period);

    // Filtered pluck excitation (shaped white noise + pick transient smoothing)
    let prevNoise = 0;
    const alpha = Math.max(0.2, Math.min(0.85, brightness));
    for (let i = 0; i < period; i++) {
      const raw = Math.random() * 2 - 1;
      prevNoise = alpha * raw + (1 - alpha) * prevNoise;
      ring[i] = prevNoise;
    }

    // Remove DC offset from excitation
    let mean = 0;
    for (let i = 0; i < period; i++) mean += ring[i];
    mean /= period;
    for (let i = 0; i < period; i++) ring[i] -= mean;

    // Karplus-Strong waveguide with stretch-aware damping
    // Lower strings sustain longer; higher strings decay slightly faster
    const freqDamp = Math.min(0.9985, Math.max(0.986, decay - (freqHz / 18000) * 0.008));
    let ptr = 0;
    let prev = ring[period - 1];

    for (let n = 0; n < totalSamples; n++) {
      const curr = ring[ptr];
      const next = 0.5 * (curr + prev) * freqDamp;
      prev = curr;
      ring[ptr] = next;
      ptr = (ptr + 1) % period;

      // Short 2ms attack ramp & smooth tail release
      const attack = n < 96 ? n / 96 : 1;
      const tailStart = totalSamples - Math.floor(sr * 0.08);
      const release = n > tailStart ? Math.max(0, (totalSamples - n) / (sr * 0.08)) : 1;
      out[n] = curr * attack * release;
    }

    return buffer;
  }

  private schedulePluck(freqHz: number, startTime: number, gainLevel: number, durationSec = 2.1, brightness = 0.56): void {
    const ctx = this.ensureContext();
    if (!this.bodyFilter) return;

    const buffer = this.renderPluckBuffer(freqHz, durationSec, brightness);
    const src = ctx.createBufferSource();
    src.buffer = buffer;

    const gain = ctx.createGain();
    gain.gain.setValueAtTime(gainLevel, startTime);

    src.connect(gain);
    gain.connect(this.bodyFilter);
    src.start(startTime);

    this.activeNodes.add(src);
    src.onended = () => {
      this.activeNodes.delete(src);
      src.disconnect();
      gain.disconnect();
    };
  }

  public pluckNote(noteName: string, opts: { volume?: number; durationSec?: number; delayMs?: number } = {}): void {
    const freq = noteToFreqHz(noteName);
    if (!freq) return;
    const ctx = this.ensureContext();
    const vol = Math.max(0.05, Math.min(1, (opts.volume ?? 85) / 100));
    const when = ctx.currentTime + (opts.delayMs ?? 0) / 1000 + 0.005;
    this.schedulePluck(freq, when, vol * 0.52, opts.durationSec ?? 1.8, 0.6);
  }

  public strumFrets(frets: number[], opts: StrumOptions = {}): void {
    const ctx = this.ensureContext();
    const staggerSec = Math.max(0, Math.min(300, opts.staggerMs ?? 18)) / 1000;
    const vol = Math.max(0.05, Math.min(1, (opts.volume ?? 90) / 100));
    const order = opts.direction === 'up' ? [5, 4, 3, 2, 1, 0] : [0, 1, 2, 3, 4, 5];

    let activeCount = 0;
    for (const idx of order) {
      if (typeof frets[idx] === 'number' && frets[idx] >= 0) activeCount++;
    }
    if (activeCount === 0) return;

    const perStringGain = (vol * 0.85) / Math.sqrt(activeCount);
    const baseTime = ctx.currentTime + 0.008;
    let step = 0;

    for (const idx of order) {
      const f = frets[idx];
      if (typeof f !== 'number' || f < 0) continue;
      const freq = stringFreqHz(idx, f);
      const brightness = 0.45 + idx * 0.055;
      this.schedulePluck(freq, baseTime + step * staggerSec, perStringGain, 2.35, brightness);
      step++;
    }
  }

  public strumMask(fret: number, stringsMask: number, opts: StrumOptions = {}): void {
    const frets = Array.from({ length: 6 }, (_, i) => ((stringsMask & (1 << i)) !== 0 ? fret : -1));
    this.strumFrets(frets, opts);
  }

  public strumChord(chordOrNote: string, opts: StrumOptions = {}): void {
    const chord = lookupChord(chordOrNote);
    if (chord) {
      this.strumFrets([...chord.frets], opts);
      return;
    }
    this.pluckNote(chordOrNote, { volume: opts.volume });
  }

  public playCountIn(beatMs: number, onTick?: (tickIndex: number) => void): Promise<void> {
    return new Promise((resolve) => {
      for (let i = 0; i < 3; i++) {
        const t = window.setTimeout(() => {
          this.timers.delete(t);
          this.pluckNote('E5', { volume: 48, durationSec: 0.35 });
          onTick?.(i + 1);
        }, i * beatMs);
        this.timers.add(t);
      }
      const done = window.setTimeout(() => {
        this.timers.delete(done);
        resolve();
      }, 3 * beatMs);
      this.timers.add(done);
    });
  }

  public playSequence(
    items: Array<{ sound: string; atMs: number; bar?: number }>,
    opts: StrumOptions & { onStep?: (sound: string, index: number, bar?: number) => void } = {},
  ): Promise<void> {
    this.clearTimers();
    if (!items.length) return Promise.resolve();

    return new Promise((resolve) => {
      let maxMs = 0;
      items.forEach((item, idx) => {
        maxMs = Math.max(maxMs, item.atMs);
        const t = window.setTimeout(() => {
          this.timers.delete(t);
          this.strumChord(item.sound, opts);
          opts.onStep?.(item.sound, idx, item.bar);
        }, Math.max(0, item.atMs));
        this.timers.add(t);
      });
      const finish = window.setTimeout(() => {
        this.timers.delete(finish);
        resolve();
      }, maxMs + 650);
      this.timers.add(finish);
    });
  }

  public clearTimers(): void {
    for (const id of this.timers) {
      window.clearTimeout(id);
    }
    this.timers.clear();
  }

  public stopAll(): void {
    this.clearTimers();
    for (const src of this.activeNodes) {
      try {
        src.stop();
      } catch {
        // already stopped
      }
    }
    this.activeNodes.clear();
  }
}

export const guitarSynth = new KarplusStrongGuitar();
