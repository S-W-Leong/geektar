import { useEffect, useRef, useState } from 'react';
import type { ActiveToolCall, CoachState, TranscriptItem } from '../lib/types';
import { MicIcon, MicOffIcon, SendIcon, StopIcon } from './Icons';

interface VoiceCoachPanelProps {
  coachState: CoachState;
  coachStatusLabel: string;
  active: boolean;
  muted: boolean;
  micLevel: number;
  speakerLevel: number;
  activeTools: ActiveToolCall[];
  transcript: TranscriptItem[];
  errorMessage: string | null;
  onStartVoice: () => void;
  onStopVoice: () => void;
  onToggleMute: () => void;
  onSendText: (text: string) => void;
}

const STARTER_PROMPTS = [
  'What can I practice?',
  'Play Perfect chorus',
  'Let me strum bar 2',
  'How did I do?',
];

function badgeToneForCoach(state: CoachState): string {
  switch (state) {
    case 'listening':
      return 'success';
    case 'speaking':
      return 'active';
    case 'checking':
    case 'connecting':
      return 'warning';
    case 'error':
      return 'error';
    default:
      return '';
  }
}

export function VoiceCoachPanel({
  coachState,
  coachStatusLabel,
  active,
  muted,
  micLevel,
  speakerLevel,
  activeTools,
  transcript,
  errorMessage,
  onStartVoice,
  onStopVoice,
  onToggleMute,
  onSendText,
}: VoiceCoachPanelProps) {
  const [draft, setDraft] = useState('');
  const listRef = useRef<HTMLDivElement | null>(null);

  useEffect(() => {
    const el = listRef.current;
    if (el) {
      el.scrollTop = el.scrollHeight;
    }
  }, [transcript]);

  const handleSubmit = (e: React.FormEvent) => {
    e.preventDefault();
    const trimmed = draft.trim();
    if (!trimmed) return;
    setDraft('');
    onSendText(trimmed);
  };

  const levelPct = Math.round(
    Math.min(1, Math.max(speakerLevel, muted ? 0 : micLevel)) * 100,
  );
  const levelLabel = speakerLevel > 0.05 ? 'Coach voice' : muted ? 'Mic muted' : 'Mic level';

  return (
    <aside className="surface coach-panel" aria-label="Gemini Live guitar coach">
      <div className="coach-head">
        <div className="coach-title-row">
          <div className="coach-title-copy">
            <h2>Guitar coach</h2>
            <p>Hands-free Gemini Live voice feedback</p>
          </div>
          <span
            className={`badge ${badgeToneForCoach(coachState)}${
              coachState === 'connecting' || coachState === 'checking' ? ' breathing' : ''
            }`}
          >
            {coachStatusLabel}
          </span>
        </div>

        <div className="coach-controls">
          {!active ? (
            <button
              type="button"
              className="button"
              onClick={onStartVoice}
              disabled={coachState === 'connecting'}
            >
              <MicIcon size={17} />
              <span>{coachState === 'connecting' ? 'Connecting…' : 'Start voice coach'}</span>
            </button>
          ) : (
            <button type="button" className="button danger" onClick={onStopVoice}>
              <StopIcon size={15} />
              <span>Stop coach</span>
            </button>
          )}

          <button
            type="button"
            className="button secondary"
            onClick={onToggleMute}
            disabled={!active}
            aria-pressed={muted}
          >
            {muted ? <MicOffIcon size={16} /> : <MicIcon size={16} />}
            <span>{muted ? 'Unmute' : 'Mute'}</span>
          </button>
        </div>

        {active && (
          <div className="level-row" aria-hidden="true">
            <span>{levelLabel}</span>
            <div className="level-track">
              <div className="level-fill" style={{ width: `${Math.max(4, levelPct)}%` }} />
            </div>
          </div>
        )}

        {errorMessage && (
          <div className="coach-error" role="alert">
            {errorMessage}
          </div>
        )}
      </div>

      {activeTools.length > 0 && (
        <div className="tool-activity-stack" role="status" aria-live="polite">
          {activeTools.map((tool) => (
            <div key={tool.id} className="tool-banner">
              <div className="tool-banner-row">
                <span className="tool-banner-main">
                  <span className="tool-banner-dot" aria-hidden="true" />
                  <span>{tool.label}</span>
                </span>
                <span className="tool-banner-name">{tool.name}</span>
              </div>
              {tool.argSummary && (
                <span className="tool-banner-arg">{tool.argSummary}</span>
              )}
              <div className="tool-progress-track" aria-hidden="true">
                <div className="tool-progress-bar" />
              </div>
            </div>
          ))}
        </div>
      )}

      <div className="coach-transcript" ref={listRef}>
        {transcript.length === 0 ? (
          <div className="turn coach">
            <span className="turn-speaker">Coach</span>
            <div className="turn-bubble">
              Start the voice coach to practice hands-free, or tap a prompt below to hear a passage, run a take, and review your chords.
            </div>
            <div className="coach-suggestions">
              {STARTER_PROMPTS.map((prompt) => (
                <button
                  key={prompt}
                  type="button"
                  className="suggestion-chip"
                  onClick={() => onSendText(prompt)}
                >
                  {prompt}
                </button>
              ))}
            </div>
          </div>
        ) : (
          transcript.map((item) => {
            if (item.role === 'tool') {
              const ok = item.ok !== false;
              return (
                <div key={item.id} className="turn tool">
                  <div className={`tool-pill${ok ? '' : ' err'}`}>
                    <span className="tool-pill-icon" aria-hidden="true">
                      {ok ? '✓' : '!'}
                    </span>
                    <span className="tool-pill-name">{item.toolName || item.text}</span>
                    {item.argSummary && (
                      <>
                        <span className="tool-pill-sep" aria-hidden="true">·</span>
                        <span>{item.argSummary}</span>
                      </>
                    )}
                    {typeof item.durationMs === 'number' && (
                      <>
                        <span className="tool-pill-sep" aria-hidden="true">·</span>
                        <span className="tabular">{item.durationMs} ms</span>
                      </>
                    )}
                  </div>
                </div>
              );
            }
            return (
              <div key={item.id} className={`turn ${item.role}`}>
                {item.role !== 'system' && (
                  <span className="turn-speaker">{item.role === 'user' ? 'You' : 'Coach'}</span>
                )}
                <div className="turn-bubble">{item.text}</div>
              </div>
            );
          })
        )}
      </div>

      <form className="coach-composer" onSubmit={handleSubmit}>
        <div className="composer-box">
          <input
            type="text"
            value={draft}
            onChange={(e) => setDraft(e.target.value)}
            placeholder="Ask the coach or type a cue…"
            aria-label="Message guitar coach"
          />
          <button
            type="submit"
            className="composer-send"
            disabled={!draft.trim()}
            aria-label="Send message"
          >
            <SendIcon size={16} />
          </button>
        </div>
      </form>
    </aside>
  );
}
