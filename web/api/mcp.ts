import {
  CORS_HEADERS,
  MCP_PROTOCOL_VERSION,
  MCP_TOOLS,
  executeLocalMcpTool,
  getEnv,
  jsonResponse,
  optionsResponse,
} from './_geektar.js';

interface JsonRpcRequest {
  jsonrpc?: string;
  id?: string | number | null;
  method?: string;
  params?: Record<string, unknown>;
}

interface JsonRpcResponse {
  jsonrpc: '2.0';
  id: string | number | null;
  result?: unknown;
  error?: { code: number; message: string; data?: unknown };
}

function isValidUpstreamUrl(raw: string): boolean {
  try {
    const parsed = new URL(raw);
    return parsed.protocol === 'http:' || parsed.protocol === 'https:';
  } catch {
    return false;
  }
}

async function forwardToUpstream(
  upstreamUrl: string,
  rawBody: string,
  authHeader?: string | null,
): Promise<Response> {
  const controller = new AbortController();
  const timeout = setTimeout(() => controller.abort(), 12_000);
  try {
    const headers: Record<string, string> = {
      'Content-Type': 'application/json',
      Accept: 'application/json',
    };
    if (authHeader) {
      headers.Authorization = authHeader;
    } else {
      const envToken = getEnv('GEEKTAR_UPSTREAM_MCP_TOKEN')?.trim();
      if (envToken) {
        headers.Authorization = envToken.startsWith('Bearer ') ? envToken : `Bearer ${envToken}`;
      }
    }

    const res = await fetch(upstreamUrl, {
      method: 'POST',
      headers,
      body: rawBody,
      signal: controller.signal,
    });
    const text = await res.text();
    return new Response(text, {
      status: res.status,
      headers: {
        'Content-Type': res.headers.get('content-type') || 'application/json; charset=utf-8',
        'X-Geektar-Mode': 'upstream-proxy',
        ...CORS_HEADERS,
      },
    });
  } catch (err) {
    return jsonResponse(
      {
        jsonrpc: '2.0',
        id: null,
        error: {
          code: -32002,
          message: `Upstream Geektar MCP unreachable: ${err instanceof Error ? err.message : 'network error'}`,
        },
      },
      502,
    );
  } finally {
    clearTimeout(timeout);
  }
}

function handleSingleRpc(msg: JsonRpcRequest): JsonRpcResponse | null {
  const hasId = msg.id !== undefined;
  const id = msg.id ?? null;

  if (!msg || typeof msg !== 'object' || typeof msg.method !== 'string') {
    return {
      jsonrpc: '2.0',
      id,
      error: { code: -32600, message: 'Invalid Request: missing method' },
    };
  }

  const method = msg.method;
  const params = (msg.params && typeof msg.params === 'object' ? msg.params : {}) as Record<
    string,
    unknown
  >;

  if (method === 'notifications/initialized' || method.startsWith('notifications/')) {
    return hasId ? { jsonrpc: '2.0', id, result: {} } : null;
  }

  if (method === 'initialize') {
    return {
      jsonrpc: '2.0',
      id,
      result: {
        protocolVersion:
          typeof params.protocolVersion === 'string' && params.protocolVersion
            ? params.protocolVersion
            : MCP_PROTOCOL_VERSION,
        capabilities: {
          tools: { listChanged: false },
        },
        serverInfo: {
          name: 'geektar-mcp',
          version: '1.0.0',
        },
      },
    };
  }

  if (method === 'ping') {
    return { jsonrpc: '2.0', id, result: {} };
  }

  if (method === 'tools/list') {
    return {
      jsonrpc: '2.0',
      id,
      result: {
        tools: MCP_TOOLS,
      },
    };
  }

  if (method === 'tools/call') {
    const toolName = typeof params.name === 'string' ? params.name : '';
    const toolArgs =
      params.arguments && typeof params.arguments === 'object'
        ? (params.arguments as Record<string, unknown>)
        : {};

    if (!toolName) {
      return {
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'Missing params.name in tools/call' },
      };
    }

    try {
      const output = executeLocalMcpTool(toolName, toolArgs);
      return {
        jsonrpc: '2.0',
        id,
        result: {
          content: [{ type: 'text', text: JSON.stringify(output) }],
          structuredContent: output,
          isError: false,
        },
      };
    } catch (err) {
      const message = err instanceof Error ? err.message : 'Tool execution error';
      return {
        jsonrpc: '2.0',
        id,
        result: {
          content: [{ type: 'text', text: JSON.stringify({ ok: false, error: message }) }],
          isError: true,
        },
      };
    }
  }

  return {
    jsonrpc: '2.0',
    id,
    error: { code: -32601, message: `Method not found: ${method}` },
  };
}

export async function OPTIONS(): Promise<Response> {
  return optionsResponse();
}

export async function GET(): Promise<Response> {
  return jsonResponse({
    ok: true,
    name: 'geektar-mcp',
    transport: 'streamable-http',
    protocolVersion: MCP_PROTOCOL_VERSION,
    tools: MCP_TOOLS.map((t) => t.name),
    upstreamConfigured: Boolean(getEnv('GEEKTAR_UPSTREAM_MCP_URL')?.trim()),
  });
}

export async function POST(request: Request): Promise<Response> {
  const rawBody = await request.text();

  const headerUpstream = request.headers.get('x-geektar-upstream')?.trim();
  const envUpstream = getEnv('GEEKTAR_UPSTREAM_MCP_URL')?.trim();
  const upstreamUrl = headerUpstream || envUpstream;

  if (upstreamUrl) {
    if (!isValidUpstreamUrl(upstreamUrl)) {
      return jsonResponse(
        {
          jsonrpc: '2.0',
          id: null,
          error: { code: -32602, message: 'Invalid X-Geektar-Upstream URL.' },
        },
        400,
      );
    }
    return forwardToUpstream(
      upstreamUrl,
      rawBody,
      request.headers.get('x-geektar-upstream-auth'),
    );
  }

  let parsed: unknown;
  try {
    parsed = JSON.parse(rawBody);
  } catch {
    return jsonResponse(
      {
        jsonrpc: '2.0',
        id: null,
        error: { code: -32700, message: 'Parse error: invalid JSON body' },
      },
      400,
    );
  }

  if (Array.isArray(parsed)) {
    const responses = parsed
      .map((item) => handleSingleRpc(item as JsonRpcRequest))
      .filter((r): r is JsonRpcResponse => r !== null);
    if (responses.length === 0) {
      return new Response(null, { status: 202, headers: CORS_HEADERS });
    }
    return jsonResponse(responses, 200, { 'X-Geektar-Mode': 'vercel-standalone' });
  }

  const result = handleSingleRpc(parsed as JsonRpcRequest);
  if (result === null) {
    return new Response(null, { status: 202, headers: CORS_HEADERS });
  }
  return jsonResponse(result, 200, { 'X-Geektar-Mode': 'vercel-standalone' });
}
