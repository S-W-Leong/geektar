import {
  LIVE_MODEL,
  LIVE_THINKING_LEVEL,
  getEnv,
  jsonResponse,
  optionsResponse,
} from './_geektar.js';

const AUTH_TOKENS_URL = 'https://generativelanguage.googleapis.com/v1alpha/auth_tokens';
const CONSTRAINED_WS_BASE =
  'wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1alpha.GenerativeService.BidiGenerateContentConstrained';

export async function OPTIONS(): Promise<Response> {
  return optionsResponse();
}

export async function GET(): Promise<Response> {
  return jsonResponse(
    { ok: false, error: 'Use POST /api/live-token to mint a single-use Gemini Live ephemeral token.' },
    405,
    { Allow: 'POST, OPTIONS' },
  );
}

export async function POST(): Promise<Response> {
  const apiKey = getEnv('GEMINI_API_KEY')?.trim();
  if (!apiKey) {
    return jsonResponse(
      { ok: false, error: 'GEMINI_API_KEY is not configured on the server.' },
      500,
      { 'Cache-Control': 'no-store' },
    );
  }

  const now = Date.now();
  const expireTime = new Date(now + 30 * 60 * 1000).toISOString();
  const newSessionExpireTime = new Date(now + 2 * 60 * 1000).toISOString();

  try {
    const upstream = await fetch(`${AUTH_TOKENS_URL}?key=${encodeURIComponent(apiKey)}`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        uses: 1,
        expireTime,
        newSessionExpireTime,
      }),
    });

    if (!upstream.ok) {
      const detail = await upstream.text().catch(() => '');
      return jsonResponse(
        {
          ok: false,
          error: `Failed to mint Gemini Live ephemeral token (HTTP ${upstream.status}).`,
          detail: detail.slice(0, 240),
        },
        502,
        { 'Cache-Control': 'no-store' },
      );
    }

    const payload = (await upstream.json()) as { name?: string };
    const token = payload?.name;
    if (!token || typeof token !== 'string') {
      return jsonResponse(
        { ok: false, error: 'Gemini auth_tokens response did not include a token name.' },
        502,
        { 'Cache-Control': 'no-store' },
      );
    }

    const wsUrl = `${CONSTRAINED_WS_BASE}?access_token=${encodeURIComponent(token)}`;
    return jsonResponse(
      {
        ok: true,
        token,
        wsUrl,
        model: LIVE_MODEL,
        thinkingLevel: LIVE_THINKING_LEVEL,
        expiresAt: expireTime,
        newSessionExpiresAt: newSessionExpireTime,
      },
      200,
      { 'Cache-Control': 'no-store' },
    );
  } catch (err) {
    return jsonResponse(
      {
        ok: false,
        error: err instanceof Error ? err.message : 'Unexpected error minting ephemeral token.',
      },
      502,
      { 'Cache-Control': 'no-store' },
    );
  }
}
