import type { ConnectionPreset, McpLogEntry, McpToolSchema } from './types';

export interface McpEndpointConfig {
  preset: ConnectionPreset;
  customUrl: string;
}

export interface HealthResponse {
  ok: boolean;
  mode?: string;
  model?: string;
  hasGeminiKey?: boolean;
  hardwareConnected?: boolean;
  mcpUrl?: string;
  synthUrl?: string;
  upstreamConfigured?: boolean;
  mcpTools?: string[];
}

function normalizeBaseUrl(raw: string): string {
  return raw.trim().replace(/\/+$/, '');
}

function localBridgeOrigin(): string {
  try {
    if (
      (window.location.hostname === '127.0.0.1' || window.location.hostname === 'localhost') &&
      window.location.port === '8785'
    ) {
      return window.location.origin;
    }
  } catch {
    // ignore
  }
  return 'http://127.0.0.1:8785';
}

export function resolveBaseUrl(config: McpEndpointConfig): string {
  if (config.preset === 'local') return localBridgeOrigin();
  if (config.preset === 'custom' && config.customUrl.trim()) {
    return normalizeBaseUrl(config.customUrl).replace(/\/mcp$/, '');
  }
  return '';
}

export function resolveMcpTarget(config: McpEndpointConfig): {
  fetchUrl: string;
  upstreamHeader?: string;
  displayUrl: string;
} {
  if (config.preset === 'local') {
    const base = localBridgeOrigin();
    return {
      fetchUrl: `${base}/mcp`,
      displayUrl: `${base}/mcp`,
    };
  }
  if (config.preset === 'custom' && config.customUrl.trim()) {
    const cleaned = normalizeBaseUrl(config.customUrl);
    const mcpUrl = cleaned.endsWith('/mcp') ? cleaned : `${cleaned}/mcp`;
    // When running on HTTPS (e.g. Vercel), proxy through /api/mcp with X-Geektar-Upstream
    // to avoid CORS issues if targeting a remote tunnel, while still letting localhost hit directly.
    const isLocalHost = /^https?:\/\/(127\.0\.0\.1|localhost)(:\d+)?/i.test(mcpUrl);
    if (!isLocalHost && window.location.protocol === 'https:') {
      return {
        fetchUrl: '/api/mcp',
        upstreamHeader: mcpUrl,
        displayUrl: mcpUrl,
      };
    }
    return {
      fetchUrl: mcpUrl,
      displayUrl: mcpUrl,
    };
  }
  return {
    fetchUrl: '/api/mcp',
    displayUrl: `${window.location.origin}/api/mcp`,
  };
}

export class GeektarMcpClient {
  private nextId = 1;
  private onLog: (entry: McpLogEntry) => void;

  constructor(onLog: (entry: McpLogEntry) => void) {
    this.onLog = onLog;
  }

  public async rpc<T = unknown>(
    config: McpEndpointConfig,
    method: string,
    params: Record<string, unknown> = {},
    toolName?: string,
  ): Promise<T> {
    const target = resolveMcpTarget(config);
    const id = this.nextId++;
    const payload = {
      jsonrpc: '2.0',
      id,
      method,
      params,
    };
    const headers: Record<string, string> = {
      'Content-Type': 'application/json',
      Accept: 'application/json',
    };
    if (target.upstreamHeader) {
      headers['X-Geektar-Upstream'] = target.upstreamHeader;
    }

    const started = performance.now();
    try {
      const res = await fetch(target.fetchUrl, {
        method: 'POST',
        headers,
        body: JSON.stringify(payload),
      });
      const text = await res.text();
      let json: { result?: T; error?: { code?: number; message?: string } };
      try {
        json = JSON.parse(text);
      } catch {
        throw new Error(`HTTP ${res.status}: non-JSON MCP response`);
      }
      if (!res.ok || json.error) {
        const msg = json.error?.message || `HTTP ${res.status}`;
        this.onLog({
          id: `${id}-${Date.now()}`,
          timestamp: Date.now(),
          method,
          toolName,
          endpoint: target.displayUrl,
          request: payload,
          response: json,
          error: msg,
          durationMs: Math.round(performance.now() - started),
          ok: false,
        });
        throw new Error(msg);
      }

      this.onLog({
        id: `${id}-${Date.now()}`,
        timestamp: Date.now(),
        method,
        toolName,
        endpoint: target.displayUrl,
        request: payload,
        response: json.result,
        durationMs: Math.round(performance.now() - started),
        ok: true,
      });
      return json.result as T;
    } catch (err) {
      const message = err instanceof Error ? err.message : String(err);
      this.onLog({
        id: `${id}-${Date.now()}`,
        timestamp: Date.now(),
        method,
        toolName,
        endpoint: target.displayUrl,
        request: payload,
        error: message,
        durationMs: Math.round(performance.now() - started),
        ok: false,
      });
      throw err;
    }
  }

  public async initialize(config: McpEndpointConfig): Promise<unknown> {
    return this.rpc(config, 'initialize', {
      protocolVersion: '2025-11-25',
      capabilities: {},
      clientInfo: { name: 'geektar-web', version: '1.0.0' },
    });
  }

  public async listTools(config: McpEndpointConfig): Promise<McpToolSchema[]> {
    const result = await this.rpc<{ tools?: McpToolSchema[] }>(config, 'tools/list', {});
    return Array.isArray(result?.tools) ? result.tools : [];
  }

  public async callTool<T = Record<string, unknown>>(
    config: McpEndpointConfig,
    name: string,
    args: Record<string, unknown> = {},
  ): Promise<T> {
    const result = await this.rpc<{
      content?: Array<{ type?: string; text?: string }>;
      structuredContent?: T;
      isError?: boolean;
    }>(config, 'tools/call', { name, arguments: args }, name);

    if (result?.structuredContent && typeof result.structuredContent === 'object') {
      return result.structuredContent;
    }

    const text = (result?.content ?? [])
      .filter((c) => c.type === 'text' && typeof c.text === 'string')
      .map((c) => c.text)
      .join('\n');

    if (result?.isError) {
      throw new Error(text || `Tool ${name} failed`);
    }

    if (!text) return {} as T;
    try {
      return JSON.parse(text) as T;
    } catch {
      return { text } as unknown as T;
    }
  }

  public async checkHealth(config: McpEndpointConfig): Promise<HealthResponse> {
    const base = resolveBaseUrl(config);
    const url = base ? `${base}/api/health` : '/api/health';
    const res = await fetch(url, { headers: { Accept: 'application/json' } });
    if (!res.ok) {
      throw new Error(`Health check failed (HTTP ${res.status})`);
    }
    return (await res.json()) as HealthResponse;
  }
}
