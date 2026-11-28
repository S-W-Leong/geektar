import {
  CHORD_LIBRARY,
  MAX_FRET,
  QUICK_CHORD_PADS,
  STRING_SHORT,
  lookupChord,
  noteNameForStringFret,
} from '../lib/guitar';
import type { LiveFretboardState } from '../lib/types';
import { VolumeIcon } from './Icons';

interface FretboardProps {
  selectedChord: string;
  activeFrets: number[];
  baseFret: number;
  liveState: LiveFretboardState | null;
  hardwareConnected: boolean;
  lastStrumFlash: number;
  onSelectChord: (chord: string) => void;
  onStrum: () => void;
  onToggleStringFret: (stringIdx: number, fret: number) => void;
  onChangeBaseFret: (delta: number) => void;
}

const VISIBLE_FRETS = 12;
// Standard top-to-bottom tab order: high e (index 5) at top, low E (index 0) at bottom
const DISPLAY_ORDER = [5, 4, 3, 2, 1, 0] as const;
const MARKER_FRETS = new Set([3, 5, 7, 9, 12, 15, 17, 19]);

export function Fretboard({
  selectedChord,
  activeFrets,
  baseFret,
  liveState,
  hardwareConnected,
  lastStrumFlash,
  onSelectChord,
  onStrum,
  onToggleStringFret,
  onChangeBaseFret,
}: FretboardProps) {
  const chordDef = lookupChord(selectedChord);
  const usingLiveHardware = hardwareConnected && liveState?.have_state;

  // Determine the displayed fret window (0..12 by default, slides cleanly up to 20)
  const highestActive = Math.max(
    baseFret,
    liveState?.fret ?? 0,
    ...activeFrets.filter((f) => f > 0),
  );
  const windowStart = highestActive > 11 ? Math.min(MAX_FRET - VISIBLE_FRETS + 1, highestActive - 6) : 1;
  const fretNumbers = Array.from({ length: VISIBLE_FRETS }, (_, i) => windowStart + i);

  // Compute the effective frets shown on the board
  const displayFrets: number[] = usingLiveHardware
    ? Array.from({ length: 6 }, (_, i) =>
        (liveState.strings_mask & (1 << i)) !== 0 ? liveState.fret : -1,
      )
    : activeFrets;

  const activeNotes = displayFrets
    .map((f, idx) => (f >= 0 ? noteNameForStringFret(idx, f) : null))
    .filter((n): n is string => Boolean(n));

  const svgWidth = 760;
  const svgHeight = 206;
  const leftPad = 56;
  const rightPad = 18;
  const topPad = 24;
  const stringGap = 28;
  const boardWidth = svgWidth - leftPad - rightPad;
  const fretWidth = boardWidth / VISIBLE_FRETS;

  const highlightedFret = usingLiveHardware ? liveState.fret : baseFret;

  return (
    <div className="fretboard-wrap">
      <div className="fretboard-header">
        <div className="fretboard-heading">
          <h2>6-string fretboard</h2>
          <p className="fretboard-sub">
            {usingLiveHardware
              ? `Live ESP-Mosaico · fret ${liveState.fret}${liveState.calibrated ? ' · locked' : ' · waiting for reference'}`
              : chordDef
                ? `${chordDef.label} · ${chordDef.mosaicoHint}`
                : `Custom fingering · ${activeNotes.length ? activeNotes.join(' ') : 'no strings selected'}`}
          </p>
        </div>

        <div className="fretboard-telemetry tabular">
          <span className="badge active">
            {usingLiveHardware ? `Fret ${liveState.fret}` : selectedChord || `Fret ${baseFret}`}
          </span>
          {activeNotes.length > 0 && (
            <span>{activeNotes.join(' · ')}</span>
          )}
          {usingLiveHardware && (
            <span>{liveState.x_mm} mm</span>
          )}
        </div>
      </div>

      <div className="fretboard-canvas" data-strum-pulse={lastStrumFlash}>
        <svg
          className="fretboard-svg"
          viewBox={`0 0 ${svgWidth} ${svgHeight}`}
          role="img"
          aria-label="Interactive 6-string guitar fretboard"
        >
          {/* Active fret column highlight */}
          {highlightedFret >= windowStart && highlightedFret < windowStart + VISIBLE_FRETS && (
            <rect
              x={leftPad + (highlightedFret - windowStart) * fretWidth}
              y={topPad - 10}
              width={fretWidth}
              height={stringGap * 5 + 20}
              rx={8}
              fill="var(--secondary-container)"
              opacity={0.45}
            />
          )}

          {/* Open-string nut column highlight when fret 0 active */}
          {highlightedFret === 0 && (
            <rect
              x={22}
              y={topPad - 10}
              width={leftPad - 24}
              height={stringGap * 5 + 20}
              rx={8}
              fill="var(--secondary-container)"
              opacity={0.35}
            />
          )}

          {/* Nut line */}
          <line
            x1={leftPad}
            y1={topPad - 4}
            x2={leftPad}
            y2={topPad + stringGap * 5 + 4}
            stroke="var(--on-surface)"
            strokeWidth={windowStart === 1 ? 3 : 1.5}
            strokeLinecap="round"
            opacity={0.7}
          />

          {/* Vertical fret wires + fret numbers + subtle inlay markers */}
          {fretNumbers.map((fretNum, idx) => {
            const x = leftPad + (idx + 1) * fretWidth;
            const cx = leftPad + (idx + 0.5) * fretWidth;
            return (
              <g key={fretNum}>
                <line
                  x1={x}
                  y1={topPad - 2}
                  x2={x}
                  y2={topPad + stringGap * 5 + 2}
                  stroke="var(--outline-variant)"
                  strokeWidth={1}
                />
                {MARKER_FRETS.has(fretNum) && (
                  fretNum === 12 ? (
                    <>
                      <circle cx={cx} cy={topPad + stringGap * 1.5} r={3} fill="var(--outline-variant)" />
                      <circle cx={cx} cy={topPad + stringGap * 3.5} r={3} fill="var(--outline-variant)" />
                    </>
                  ) : (
                    <circle cx={cx} cy={topPad + stringGap * 2.5} r={3} fill="var(--outline-variant)" />
                  )
                )}
                <text
                  x={cx}
                  y={svgHeight - 10}
                  textAnchor="middle"
                  fontSize="11"
                  fontFamily="var(--font-sans)"
                  fill="var(--on-surface-variant)"
                  className="tabular"
                >
                  {fretNum}
                </text>
              </g>
            );
          })}

          {/* Horizontal strings (high e top, low E bottom) */}
          {DISPLAY_ORDER.map((stringIdx, rowIdx) => {
            const y = topPad + rowIdx * stringGap;
            const fretVal = displayFrets[stringIdx];
            const isMuted = fretVal < 0;
            const isOpen = fretVal === 0;
            const strokeW = 1.1 + (5 - stringIdx) * 0.28;

            return (
              <g key={stringIdx}>
                {/* String line */}
                <line
                  x1={leftPad}
                  y1={y}
                  x2={svgWidth - rightPad}
                  y2={y}
                  stroke={isMuted ? 'var(--outline-variant)' : 'var(--on-surface-variant)'}
                  strokeWidth={strokeW}
                  opacity={isMuted ? 0.55 : 0.85}
                />

                {/* String label & open/mute toggle */}
                <g
                  style={{ cursor: 'pointer' }}
                  onClick={() => onToggleStringFret(stringIdx, isOpen ? -1 : 0)}
                >
                  <rect x={4} y={y - 12} width={leftPad - 8} height={24} rx={6} fill="transparent" />
                  <text
                    x={16}
                    y={y + 4}
                    textAnchor="middle"
                    fontSize="12"
                    fontWeight="500"
                    fontFamily="var(--font-sans)"
                    fill="var(--on-surface-variant)"
                  >
                    {STRING_SHORT[stringIdx]}
                  </text>
                  {isOpen ? (
                    <circle
                      cx={39}
                      cy={y}
                      r={7}
                      fill="var(--primary)"
                    />
                  ) : isMuted ? (
                    <text
                      x={39}
                      y={y + 4}
                      textAnchor="middle"
                      fontSize="11"
                      fontWeight="500"
                      fill="var(--outline)"
                    >
                      ×
                    </text>
                  ) : (
                    <circle
                      cx={39}
                      cy={y}
                      r={4}
                      fill="none"
                      stroke="var(--outline-variant)"
                      strokeWidth={1.2}
                    />
                  )}
                </g>

                {/* Interactive fret cells on this string */}
                {fretNumbers.map((fretNum, fIdx) => {
                  const cx = leftPad + (fIdx + 0.5) * fretWidth;
                  const active = fretVal === fretNum;
                  return (
                    <g
                      key={fretNum}
                      style={{ cursor: 'pointer' }}
                      onClick={() => onToggleStringFret(stringIdx, active ? 0 : fretNum)}
                    >
                      <rect
                        x={leftPad + fIdx * fretWidth + 2}
                        y={y - 12}
                        width={fretWidth - 4}
                        height={24}
                        rx={6}
                        fill="transparent"
                      />
                      {active && (
                        <>
                          <circle cx={cx} cy={y} r={10} fill="var(--primary)" />
                          <text
                            x={cx}
                            y={y + 3.8}
                            textAnchor="middle"
                            fontSize="10.5"
                            fontWeight="600"
                            fill="var(--on-primary)"
                            className="tabular"
                          >
                            {fretNum}
                          </text>
                        </>
                      )}
                    </g>
                  );
                })}
              </g>
            );
          })}
        </svg>
      </div>

      <div className="fretboard-controls">
        <div className="chord-pads" role="group" aria-label="Chord pads">
          {QUICK_CHORD_PADS.map((chord, idx) => (
            <button
              key={chord}
              type="button"
              className={`chord-pad${selectedChord === chord ? ' selected' : ''}`}
              onClick={() => onSelectChord(chord)}
              title={`${CHORD_LIBRARY[chord].label} (key ${idx + 1})`}
            >
              <span>{chord}</span>
              <kbd>{idx + 1}</kbd>
            </button>
          ))}
        </div>

        <div className="strum-group">
          <div className="fret-stepper" aria-label="Active fret">
            <button
              type="button"
              className="icon-button sm"
              onClick={() => onChangeBaseFret(-1)}
              disabled={baseFret <= 0}
              aria-label="Previous fret"
            >
              −
            </button>
            <strong className="tabular">Fret {baseFret}</strong>
            <button
              type="button"
              className="icon-button sm"
              onClick={() => onChangeBaseFret(1)}
              disabled={baseFret >= MAX_FRET}
              aria-label="Next fret"
            >
              +
            </button>
          </div>

          <button
            type="button"
            className="button secondary"
            onClick={onStrum}
            title="Strum active chord (Space)"
          >
            <VolumeIcon size={16} />
            <span>Strum</span>
          </button>
        </div>
      </div>
    </div>
  );
}
