import type { TakeRecord } from '../lib/types';

interface TakeReviewProps {
  takes: TakeRecord[];
  selectedTakeId: string | null;
  activeRecordingTakeId: string | null;
  countInTick: number | null;
  onSelectTake: (takeId: string) => void;
  onStartTake: () => void;
  onReviewLatest: () => void;
}

function formatOffset(ms?: number): string {
  if (typeof ms !== 'number' || Number.isNaN(ms)) return '—';
  if (Math.abs(ms) <= 35) return 'On beat';
  return ms > 0 ? `+${Math.round(ms)} ms` : `${Math.round(ms)} ms`;
}

function statusBadgeForTake(take: TakeRecord): { label: string; tone: string } {
  if (take.status === 'cueing') return { label: 'Count-in', tone: 'active' };
  if (take.status === 'recording') return { label: 'Recording', tone: 'active' };
  if (take.status === 'no_input') return { label: 'No strums', tone: 'warning' };
  if (take.status === 'synth_error') return { label: 'Unavailable', tone: 'error' };
  if (take.accuracy_pct === 100) return { label: 'Clean take', tone: 'success' };
  if (take.status === 'partial') return { label: 'Partial', tone: 'warning' };
  return { label: 'Needs retry', tone: 'warning' };
}

export function TakeReview({
  takes,
  selectedTakeId,
  activeRecordingTakeId,
  countInTick,
  onSelectTake,
  onStartTake,
  onReviewLatest,
}: TakeReviewProps) {
  const activeTake =
    takes.find((t) => t.take_id === selectedTakeId) ||
    takes[takes.length - 1] ||
    null;

  const recentPair = takes.length >= 2 ? takes.slice(-2) : [];

  return (
    <section className="surface review-card" aria-label="Take review">
      <div className="review-head">
        <div className="review-head-copy">
          <h2>Take review</h2>
          <p className="fretboard-sub">
            {activeRecordingTakeId
              ? countInTick
                ? `Count-in ${countInTick} of 3 — get ready to strum`
                : 'Listening for strums across the selected bars'
              : activeTake
                ? `Take ${activeTake.take_number} · Bars ${activeTake.bar_range[0]}–${activeTake.bar_range[1]} at ${Math.round(activeTake.speed * 100)}% speed`
                : 'Start a practice take to compare expected chords against your strums'}
          </p>
        </div>

        <div className="stage-actions">
          {takes.length > 0 && (
            <div className="chips" role="group" aria-label="Select take">
              {takes.slice(-4).map((t) => (
                <button
                  key={t.take_id}
                  type="button"
                  aria-pressed={activeTake?.take_id === t.take_id}
                  onClick={() => onSelectTake(t.take_id)}
                >
                  Take {t.take_number}
                </button>
              ))}
            </div>
          )}
          {activeTake && !activeRecordingTakeId && (
            <button type="button" className="button outlined sm" onClick={onReviewLatest}>
              Re-check
            </button>
          )}
        </div>
      </div>

      {!activeTake ? (
        <div className="empty-state">
          <p>No practice takes recorded yet.</p>
          <p>
            Choose a passage above and click <strong>Start take</strong>, or ask the voice coach to run a take. Use keys 1–5 and Space to strum from your keyboard, or play on ESP-Mosaico.
          </p>
          <div>
            <button type="button" className="button secondary sm" onClick={onStartTake}>
              Start first take
            </button>
          </div>
        </div>
      ) : (
        <>
          {activeTake.cue && (
            <div
              className={`review-cue${
                activeTake.accuracy_pct === 100
                  ? ' good'
                  : activeTake.status === 'no_input' || (activeTake.accuracy_pct ?? 0) < 100
                    ? ' warn'
                    : ''
              }`}
            >
              {activeTake.cue}
            </div>
          )}

          {activeTake.strokes.length === 0 ? (
            <div className="empty-state">
              <p>
                {activeTake.status === 'cueing'
                  ? 'Three high count-in notes are playing — strum on beat one.'
                  : activeTake.status === 'recording'
                    ? 'Recording active take. Click Strum or press Space for each bar.'
                    : 'No strums were captured during this take.'}
              </p>
            </div>
          ) : (
            <div className="stroke-table-wrap">
              <table className="stroke-table">
                <thead>
                  <tr>
                    <th>Bar</th>
                    <th>Expected</th>
                    <th>Played</th>
                    <th>Timing</th>
                    <th>Strength</th>
                    <th>Result</th>
                  </tr>
                </thead>
                <tbody className="tabular">
                  {activeTake.strokes.map((stroke, idx) => {
                    const matched = stroke.matches_expected_chord === true;
                    const strengthPct = Math.round((stroke.strength ?? 0.68) * 100);
                    return (
                      <tr key={`${stroke.bar}-${stroke.at_ms}-${idx}`}>
                        <td>Bar {stroke.bar}</td>
                        <td>
                          <strong>{stroke.expected_chord}</strong>
                        </td>
                        <td>{stroke.played_chord || (stroke.notes?.join(' ') || '—')}</td>
                        <td>{formatOffset(stroke.timing_offset_ms)}</td>
                        <td>
                          <span className="strength-bar">
                            <span className="strength-track" aria-hidden="true">
                              <span
                                className="strength-fill"
                                style={{ width: `${Math.max(8, Math.min(100, strengthPct))}%` }}
                              />
                            </span>
                            <span>{strengthPct}%</span>
                          </span>
                        </td>
                        <td>
                          <span className={`badge ${matched ? 'success' : 'warning'}`}>
                            {matched ? 'Matched' : 'Off chord'}
                          </span>
                        </td>
                      </tr>
                    );
                  })}
                </tbody>
              </table>
            </div>
          )}

          {recentPair.length === 2 && (
            <div className="compare-strip">
              <div className="review-head">
                <h3>Take {recentPair[0].take_number} vs Take {recentPair[1].take_number}</h3>
                {typeof recentPair[0].accuracy_pct === 'number' &&
                  typeof recentPair[1].accuracy_pct === 'number' && (
                    <span
                      className={`badge ${
                        recentPair[1].accuracy_pct > recentPair[0].accuracy_pct
                          ? 'success'
                          : recentPair[1].accuracy_pct === 100
                            ? 'success'
                            : 'active'
                      }`}
                    >
                      {recentPair[1].accuracy_pct > recentPair[0].accuracy_pct
                        ? `+${recentPair[1].accuracy_pct - recentPair[0].accuracy_pct}% improved`
                        : `${recentPair[1].accuracy_pct}% accuracy`}
                    </span>
                  )}
              </div>

              <div className="compare-grid">
                {recentPair.map((take, idx) => {
                  const badge = statusBadgeForTake(take);
                  return (
                    <div
                      key={take.take_id}
                      className={`compare-take${idx === 1 ? ' latest' : ''}`}
                    >
                      <div className="compare-take-head">
                        <span>Take {take.take_number}</span>
                        <span className={`badge ${badge.tone}`}>{badge.label}</span>
                      </div>
                      <div className="compare-bars tabular">
                        {take.strokes.length > 0 ? (
                          take.strokes.map((s, sIdx) => (
                            <span
                              key={`${s.bar}-${sIdx}`}
                              className={`badge ${s.matches_expected_chord ? 'success' : 'warning'}`}
                            >
                              B{s.bar}: {s.played_chord || '—'} / {s.expected_chord}
                            </span>
                          ))
                        ) : (
                          <span className="fretboard-sub">No strums recorded</span>
                        )}
                      </div>
                    </div>
                  );
                })}
              </div>
            </div>
          )}
        </>
      )}
    </section>
  );
}
