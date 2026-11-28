import { executeLocalMcpTool, jsonResponse, optionsResponse } from './_geektar.js';

export async function OPTIONS(): Promise<Response> {
  return optionsResponse();
}

export async function GET(): Promise<Response> {
  return jsonResponse(executeLocalMcpTool('get_live_state'), 200, {
    'Cache-Control': 'no-store',
  });
}
