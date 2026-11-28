# Geektar Air Guitar — MCP Coach & Gemini 3.8 Live Bridge Guide

Canonical MCP Streamable HTTP (`JSON-RPC 2.0`) contract and local Gemini 3.8 Live bridge for the 3-node kube32 air guitar (`ESP-Mosaico` fretboard, `AtomS3 Lite` / `Camera` strummer, `macOS CoreAudio` Karplus-Strong synth) and the Geektar web practice studio.

---

## 1. Architecture Overview

```text
  [ESP-Mosaico / AtomS3 / Mac CoreAudio]
            │
            ├── airguitar-synth HTTP (127.0.0.1:17001)
            └── kube32 mcp --http    (127.0.0.1:8765/mcp)
                      │
                      ▼
  [Geektar Local Bridge — scripts/geektar_live_bridge.py :8785]
    ├── POST /mcp          (Canonical 6-tool Streamable HTTP MCP)
    ├── WS   /live         (Full-duplex Gemini 3.8 Live voice coach)
    ├── GET  /api/state    (Live fretboard, pods, takes, passages)
    ├── GET  /api/stream   (SSE: state, strum, take, tool events)
    ├── POST /api/strum    (Browser/simulated strum into active take)
    └── GET  /api/health   (Health, model, hardware & MCP status)
```

Launch the local bridge (uses the Python environment with `aiohttp` + `websockets`):

```sh
python3 scripts/geektar_live_bridge.py \
  --mcp-url http://127.0.0.1:8765/mcp \
  --synth-url http://127.0.0.1:17001 \
  --port 8785
```

Or run the standalone MCP-only server:

```sh
python3 scripts/geektar_coach.py \
  --mcp-url http://127.0.0.1:8765/mcp \
  --synth-url http://127.0.0.1:17001 \
  --port 8766
```

`GEMINI_API_KEY` is loaded from the environment (or interactive `zsh` login shell on macOS) and is never logged or exposed to clients.

---

## 2. Canonical 6-Tool MCP Contract (`POST /mcp` & Vercel `POST /api/mcp`)

Transport: MCP Streamable HTTP (`JSON-RPC 2.0`, protocol version `2025-11-25`) supporting `initialize`, `notifications/initialized`, `ping`, `tools/list`, and `tools/call`. Full CORS `OPTIONS` preflight is enabled.

| Tool | Purpose |
| --- | --- |
| `list_passages` | Lists available passages (`chorus` = *Perfect* `G -> Em -> C -> D` with 13 playable melody notes, `warmup`, `test-g-to-c`), BPM, bars, chord targets, and Mosaico one-fret shapes. |
| `start_practice` | Plays an example range in `listen` mode (melody or chords) or cues chords, counts in, snapshots synth `latest_seq`, opens a fresh `take_id`, and returns targets in `practice` mode. |
| `review_take` | Reviews `take_id` (or the latest take if omitted) by comparing expected vs played chord, frets, timing offset, and strength per bar. Returns verdict, single actionable coaching cue, and side-by-side comparison with the previous take. |
| `airguitar_read_notes` | Reads recent played events (`seq`, `source`, `fret`, `frets`, `strings`, `notes`, `played_chord`) and live fretboard state from `kube32 mcp` (`127.0.0.1:8765/mcp`) with direct `airguitar-synth` (`127.0.0.1:17001`) fallback. |
| `airguitar_play_example` | Plays a named chord, single note, custom 6-string fingering, arpeggio, or sequence out loud through Mac CoreAudio (`source="coach"`). |
| `get_live_state` | Returns live fretboard fret, pressed strings, detected chord, calibration status, connected kube32 pods, active take, take history, and passages. |

---

## 3. Tool Input Schemas

### `list_passages`
```json
{ "type": "object", "properties": {}, "required": [] }
```

### `start_practice`
```json
{
  "type": "object",
  "properties": {
    "passage_id": { "type": "string", "enum": ["chorus", "warmup", "test-g-to-c"] },
    "mode": { "type": "string", "enum": ["listen", "practice"] },
    "bar_range": { "type": "array", "items": { "type": "integer" } },
    "note_range": { "type": "array", "items": { "type": "integer" } },
    "speed": { "type": "number" },
    "repeats": { "type": "integer" }
  },
  "required": []
}
```

### `review_take`
```json
{
  "type": "object",
  "properties": {
    "take_id": { "type": "string" },
    "strokes": {
      "type": "array",
      "items": {
        "type": "object",
        "properties": {
          "bar": { "type": "integer" },
          "at_ms": { "type": "integer" },
          "played_chord": { "type": "string" },
          "notes": { "type": "array", "items": { "type": "string" } },
          "frets": { "type": "array", "items": { "type": "integer" } },
          "fret": { "type": "integer" },
          "strings": { "type": "array", "items": { "type": "string" } },
          "strength": { "type": "number" }
        }
      }
    }
  },
  "required": []
}
```

### `airguitar_read_notes`
```json
{
  "type": "object",
  "properties": {
    "source": { "type": "string", "enum": ["player", "coach", "all"] },
    "limit": { "type": "integer" },
    "since_seq": { "type": "integer" }
  },
  "required": []
}
```

### `airguitar_play_example`
```json
{
  "type": "object",
  "properties": {
    "chord": { "type": "string" },
    "frets": { "type": "array", "items": { "type": "integer" } },
    "fret": { "type": "integer" },
    "strings_mask": { "type": "integer" },
    "stagger_ms": { "type": "integer" },
    "sequence": { "type": "array", "items": { "type": "string" } },
    "step_ms": { "type": "integer" },
    "volume": { "type": "integer" }
  },
  "required": []
}
```

### `get_live_state`
```json
{ "type": "object", "properties": {}, "required": [] }
```

---

## 4. Local Bridge HTTP, SSE & Gemini Live WebSocket Protocol

- **`GET /api/health`**: `{ ok, mode, model, voice, hasGeminiKey, mcpUrl, synthUrl, hardwareConnected, mcpConnected, mcpTools }`
- **`GET /api/state`**: `{ ok, mode, hardware_connected, mcp_connected, live_state, latest_seq, recent_events, pods, active_take, takes, passages }`
- **`GET /api/stream`**: Server-Sent Events emitting `state`, `strum`, `take`, and `tool` JSON payloads.
- **`POST /api/strum`**: `{ chord?, fret?, frets?, strings_mask?, strength?, play_audio? }` plays on the synth and records a strum into the active practice take.
- **`WS /live?voice=Aoede`**:
  - Connects upstream to `models/gemini-3.8-live-extended-thinking` with `thinkingConfig: {"thinkingLevel": "low"}` and `behavior: "NON_BLOCKING"` on all 6 tools.
  - Client -> Server: binary 16 kHz Int16 PCM mic frames; JSON `{"type": "text", "text": "..."}` or `{"type": "audio_end"}`.
  - Server -> Client: binary 24 kHz Int16 PCM coach voice audio; JSON events `ready`, `input_transcript`, `output_transcript`, `interrupted`, `turn_complete`, `interaction_status`, `tool_start`, `tool_done`, `error`, `closed`.

---

## 5. Quick JSON-RPC Smoke Test

```sh
# Initialize & list all 6 tools
curl -s http://127.0.0.1:8785/mcp \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"geektar-ui","version":"1.0"}}}'

curl -s http://127.0.0.1:8785/mcp \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}}'

# Read live hardware notes (routed through kube32 mcp :8765 with :17001 fallback)
curl -s http://127.0.0.1:8785/mcp \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"airguitar_read_notes","arguments":{"source":"player","limit":5}}}'
```
