# Run the Geektar coach in Agora

Agora handles the microphone, conversation and spoken feedback. The Geektar MCP adapter sends musical cues to the kube32 synth on the Mac and reads the learner's played notes. Keep the synth and adapter running on that Mac for the session.

## Start and connect the MCP adapter

1. Start the synth using the [Geektar setup](../README.md). Confirm `curl -fsS http://127.0.0.1:17001/status` reaches it. The USB gateway setup uses port 17001 and the standalone setup uses 17000. Pass the address that responds as `--synth-url`.
2. From Geektar's repo root, install the MCP SDK, set a bearer token for this session and start the adapter.

   ```sh
   python3 -m venv .venv-coach
   .venv-coach/bin/python -m pip install -r requirements-coach.txt
   export GEEKTAR_MCP_TOKEN="$(openssl rand -hex 32)"
   .venv-coach/bin/python scripts/geektar_coach.py --synth-url http://127.0.0.1:17001
   ```

   This local discovery check returns the two coach tools even before the synth is ready. Run it in a shell with the same token exported.

   ```sh
   curl -fsS http://127.0.0.1:8765/mcp \
     -H "Authorization: Bearer $GEEKTAR_MCP_TOKEN" \
     -H 'Content-Type: application/json' \
     -H 'Accept: application/json, text/event-stream' \
     -d '{"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}}'
   ```

3. Point your team's HTTPS tunnel at the MCP adapter. Rewrite the upstream Host to loopback so the MCP SDK accepts the request. Use the resulting HTTPS URL followed by `/mcp`. The synth and kube32 management endpoints stay local.

   ```sh
   cloudflared tunnel --url http://127.0.0.1:8765 --http-host-header 127.0.0.1:8765
   ```
4. In [Agora Console](https://console.agora.io/), select your existing project with Conversational AI enabled. In Agent Studio's **Integrations → MCPs**, create an MCP server with the following settings. [Main Studio integration guide](https://docs.agora.io/en/ai/studio/build/integrations#mcp-servers)

   | Setting | Value |
   |---|---|
   | Name | `Geektar` |
   | Endpoint | `https://<your-tunnel-host>/mcp` |
   | Protocol | `Streamable HTTP` |
   | HTTP header name | `Authorization` |
   | HTTP header value | `Bearer <value of GEEKTAR_MCP_TOKEN>` |
   | Timeout | `10000` ms |

## Start a test conversation

1. Open an agent in the same project, or create an agent from the Blank Template. Paste the [coach prompt](GEEKTAR_COACH_PROMPT.md) into **Prompt**. The default template uses Agora-managed models. [Agent Studio quickstart](https://docs.agora.io/en/ai/studio/quickstart)
2. In **Actions → Add MCP Server**, attach **Geektar**. Open **Configure tools**, enable `start_practice` and `review_take`, and select **Save MCP tools**. The server card should read **2 tools selected**. [Customize the agent](https://docs.agora.io/en/ai/studio/build/customize-agent)
3. In the right-hand **Test** tab, select **Start Call** and allow microphone access. Ask “Play the second bar of the chorus.” The guitar cue should come from the Mac's synth. After it ends, ask “Let me try it.” Play after the three high count-in notes and ask “How did I do?” Confirm the reply uses the notes the synth actually captured. Select **Hang Up** after the call. [Studio test calls](https://docs.agora.io/en/ai/studio/build/test-agent)

If tool discovery fails, confirm the external URL ends in `/mcp` and that the header value has the `Bearer ` prefix. The Main Studio path above documents saving authentication headers. If your console shows the Platform Preview setup, check its header-storage support before using it. [Preview Studio MCP settings](https://docs.agora.io/en/ai/platform/studio/build/mcp-servers)

## Load the team's arrangement

The [bundled score](../fixtures/geektar-score.example.json) has a four-chord chorus cue and an original warmup for testing single-note selection. Copy it to your arrangement file and enter the team's melody in `passages.chorus.melody`. Each event has a zero-based `start_beat`, a `duration_beats`, and a `sound` such as `E4`. Launch the adapter with `--score path/to/arrangement.json`. The synth preserves the scheduled note onsets and uses its own plucked decay.

## Official Python quickstart for a separate browser client

Use the upstream client and backend if you need a dedicated browser page. The official backend in `server/src/agent.py` owns managed model configuration and agent start/stop, `server/src/server.py` owns the API and token setup, and `web/src/services/api.ts` calls that API. The existing SDK accepts an MCP server configuration on the LLM with `transport: streamable_http`, an `Authorization` header and an allowlist of `start_practice` and `review_take`. The sample's `advanced_features` already enables tools. [Agora quickstart source](https://github.com/AgoraIO-Conversational-AI/agent-quickstart-python) · [Agora MCP SDK configuration](https://docs.agora.io/en/ai/build/tools/mcp-tools)

```sh
git clone https://github.com/AgoraIO-Conversational-AI/agent-quickstart-python.git
cd agent-quickstart-python
agora login
agora project use <your-project>
bun run setup
agora quickstart env write .
bun run doctor:local
bun run dev
```

The quickstart's `server/.env.example` names `AGORA_APP_ID` and `AGORA_APP_CERTIFICATE`. Open [the local client](http://localhost:3000), select **Start conversation**, and confirm the stock agent responds before attaching the Geektar MCP configuration and prompt to that sample.
