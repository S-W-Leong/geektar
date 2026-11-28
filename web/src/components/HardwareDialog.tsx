import { useEffect, useState } from 'react';
import type {
  ConnectionPreset,
  HardwareNodeStatus,
  McpLogEntry,
  McpToolSchema,
} from '../lib/types';
import { CloseIcon, RefreshIcon } from './Icons';

interface HardwareDialogProps {
  open: boolean;
  preset: ConnectionPreset;
  customUrl: string;
  endpointDisplay: string;
  hardwareConnected: boolean;
  nodes: HardwareNodeStatus[];
  tools: McpToolSchema[];
  logs: McpLogEntry[];
  loadingTools: boolean;
  onClose: () => void;
  onSelectPreset: (preset: ConnectionPreset) => void;
  onSaveCustomUrl: (url: string) => void;
  onRefresh: () => void;
}

function nodeBadgeTone(status: HardwareNodeStatus['status']): string {
  switch (status) {
    case 'online':
      return 'success';
    case 'simulated':
      return 'active';
    case 'standby':
      return 'warning';
    default:
      return '';
  }
}

function nodeStatusLabel(status: HardwareNodeStatus['status']): string {
  switch (status) {
    case 'online':
      return 'Online';
    case 'simulated':
      return 'Browser synth';
    case 'standby':
      return 'Standby';
    default:
      return 'Offline';
  }
}

export function HardwareDialog({
  open,
  preset,
  customUrl,
  endpointDisplay,
  hardwareConnected,
  nodes,
  tools,
  logs,
  loadingTools,
  onClose,
  onSelectPreset,
  onSaveCustomUrl,
  onRefresh,
}: HardwareDialogProps) {
  const [urlDraft, setUrlDraft] = useState(customUrl);
  const [expandedLogId, setExpandedLogId] = useState<string | null>(null);

  useEffect(() => {
    setUrlDraft(customUrl);
  }, [customUrl]);

  useEffect(() => {
    if (!open) return;
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') onClose();
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [open, onClose]);

  if (!open) return null;

  return (
    <div
      className="dialog-backdrop"
      role="dialog"
      aria-modal="true"
      aria-labelledby="hw-dialog-title"
      onClick={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div className="dialog-card">
        <div className="dialog-head">
          <div className="dialog-head-copy">
            <h2 id="hw-dialog-title">Hardware &amp; MCP</h2>
            <p>
              {hardwareConnected
                ? 'Connected to live kube32 air guitar bridge'
                : 'Running in browser guitar mode with cloud MCP & Karplus-Strong audio'}
            </p>
          </div>
          <button
            type="button"
            className="icon-button"
            onClick={onClose}
            aria-label="Close dialog"
          >
            <CloseIcon size={18} />
          </button>
        </div>

        <div className="dialog-body">
          {/* Connection Preset */}
          <div className="dialog-section">
            <div className="dialog-section-head">
              <h3>Connection mode</h3>
              <span className="badge active mono">{endpointDisplay}</span>
            </div>

            <div className="segmented" role="group" aria-label="Connection preset">
              <button
                type="button"
                aria-pressed={preset === 'vercel'}
                onClick={() => onSelectPreset('vercel')}
              >
                Vercel standalone
              </button>
              <button
                type="button"
                aria-pressed={preset === 'local'}
                onClick={() => onSelectPreset('local')}
              >
                Local bridge (8785)
              </button>
              <button
                type="button"
                aria-pressed={preset === 'custom'}
                onClick={() => onSelectPreset('custom')}
              >
                Custom URL
              </button>
            </div>

            {preset === 'local' && (
              <p className="fretboard-sub">
                Over HTTPS in Chrome, allow the Local Network Access prompt for 127.0.0.1, or paste an ngrok / Cloudflare tunnel URL in Custom URL.
              </p>
            )}

            {preset === 'custom' && (
              <div className="field-group">
                <label htmlFor="custom-mcp-url">Bridge or tunnel URL</label>
                <div className="field-row">
                  <input
                    id="custom-mcp-url"
                    className="field-input"
                    type="url"
                    value={urlDraft}
                    onChange={(e) => setUrlDraft(e.target.value)}
                    placeholder="https://your-tunnel.trycloudflare.com"
                  />
                  <button
                    type="button"
                    className="button secondary"
                    onClick={() => onSaveCustomUrl(urlDraft)}
                  >
                    Connect
                  </button>
                </div>
              </div>
            )}
          </div>

          {/* Live Cluster Nodes */}
          <div className="dialog-section">
            <div className="dialog-section-head">
              <h3>Cluster nodes</h3>
              <button
                type="button"
                className="button outlined sm"
                onClick={onRefresh}
                disabled={loadingTools}
              >
                <RefreshIcon size={14} />
                <span>{loadingTools ? 'Checking…' : 'Refresh'}</span>
              </button>
            </div>

            <div className="dialog-list">
              {nodes.map((node) => (
                <div key={node.id} className="dialog-row">
                  <div className="dialog-row-main">
                    <strong>{node.name}</strong>
                    <small>
                      {node.role} · {node.detail}
                    </small>
                  </div>
                  <span className={`badge ${nodeBadgeTone(node.status)}`}>
                    {nodeStatusLabel(node.status)}
                  </span>
                </div>
              ))}
            </div>
          </div>

          {/* Discovered MCP Tools */}
          <div className="dialog-section">
            <div className="dialog-section-head">
              <h3>MCP tools ({tools.length})</h3>
              <span className="fretboard-sub">Streamable HTTP JSON-RPC 2.0</span>
            </div>

            <div className="dialog-list">
              {tools.length === 0 ? (
                <div className="dialog-row">
                  <div className="dialog-row-main">
                    <strong>No tools discovered yet</strong>
                    <small>Click Refresh to run initialize and tools/list.</small>
                  </div>
                </div>
              ) : (
                tools.map((tool) => (
                  <div key={tool.name} className="dialog-row">
                    <div className="dialog-row-main">
                      <strong className="mono">{tool.name}</strong>
                      <small>{tool.description || 'MCP tool'}</small>
                    </div>
                    <span className="badge active">Ready</span>
                  </div>
                ))
              )}
            </div>
          </div>

          {/* Recent MCP JSON-RPC Log */}
          <div className="dialog-section">
            <div className="dialog-section-head">
              <h3>Recent MCP calls ({logs.length})</h3>
              <span className="fretboard-sub">Tap a row to inspect JSON-RPC</span>
            </div>

            <div className="dialog-list">
              {logs.length === 0 ? (
                <div className="dialog-row">
                  <div className="dialog-row-main">
                    <strong>No calls yet</strong>
                    <small>Tool calls from the studio and voice coach appear here.</small>
                  </div>
                </div>
              ) : (
                logs.slice(0, 10).map((entry) => {
                  const isOpen = expandedLogId === entry.id;
                  return (
                    <div key={entry.id} style={{ borderTop: '1px solid var(--soft-line)' }}>
                      <div
                        className="dialog-row"
                        style={{ cursor: 'pointer' }}
                        onClick={() => setExpandedLogId(isOpen ? null : entry.id)}
                      >
                        <div className="dialog-row-main">
                          <strong className="mono">
                            {entry.toolName ? `tools/call · ${entry.toolName}` : entry.method}
                          </strong>
                          <small className="tabular">
                            {new Date(entry.timestamp).toLocaleTimeString()} · {entry.durationMs} ms
                            {entry.error ? ` · ${entry.error}` : ''}
                          </small>
                        </div>
                        <span className={`badge ${entry.ok ? 'success' : 'error'}`}>
                          {entry.ok ? 'OK' : 'Error'}
                        </span>
                      </div>
                      {isOpen && (
                        <div style={{ padding: '0 16px 12px' }}>
                          <pre className="dialog-code">
                            {JSON.stringify(
                              {
                                request: entry.request,
                                response: entry.response ?? entry.error,
                              },
                              null,
                              2,
                            )}
                          </pre>
                        </div>
                      )}
                    </div>
                  );
                })
              )}
            </div>
          </div>
        </div>

        <div className="dialog-foot">
          <button type="button" className="button secondary" onClick={onClose}>
            Done
          </button>
        </div>
      </div>
    </div>
  );
}
