import {
  LIVE_MODEL,
  LIVE_THINKING_LEVEL,
  MCP_TOOL_NAMES,
  getEnv,
  jsonResponse,
  optionsResponse,
} from './_geektar.js';

export async function OPTIONS(): Promise<Response> {
  return optionsResponse();
}

export async function GET(): Promise<Response> {
  return jsonResponse(
    {
      ok: true,
      service: 'geektar-vercel-api',
      model: LIVE_MODEL,
      thinkingLevel: LIVE_THINKING_LEVEL,
      mcpTools: [...MCP_TOOL_NAMES],
      hasGeminiKey: Boolean(getEnv('GEMINI_API_KEY')?.trim()),
      upstreamConfigured: Boolean(getEnv('GEEKTAR_UPSTREAM_MCP_URL')?.trim()),
    },
    200,
    { 'Cache-Control': 'no-store' },
  );
}
