# Geektar Air Guitar — `kube32 mcp` Coach Integration Guide

Handoff guide for connecting an **Agora Conversational AI voice coach** (or any MCP client) to the 3-node kube32 air guitar cluster over Streamable HTTP (`JSON-RPC 2.0`).

---

## 1. Launch `kube32 mcp --http`

Start the MCP server on the Mac running `airguitar-synth` (pointing at the active cluster context):

```sh
# Localhost (same machine or behind ngrok / cloudflared tunnel):
PYTHONPATH=python/src python3 -m kube32 mcp \
  --http 127.0.0.1:8765 \
  --context kube32 \
  --allow-writes

# Network-accessible (required when binding to 0.0.0.0 — clients send Authorization: Bearer <token>):
PYTHONPATH=python/src python3 -m kube32 mcp \
  --http 0.0.0.0:8765 \
  --token "$KUBE32_MCP_TOKEN" \
  --context kube32 \
  --allow-writes
```

> **Isolated Wi-Fi / USB gateway note:** When `airguitar-neck` or `airguitar-strum` runs on ESP32 boards behind Mosaico's USB serial gateway (`http://127.0.0.1:18080`), also set `KUBE32_INGRESS_URL=http://127.0.0.1:18080` so `call_service` automatically falls back to the Ingress route if a board's Wi-Fi IP is isolated. `airguitar-synth` runs locally on the Mac (`kubeletEndpoint.Port` `17000`/`17001`) and is always reachable directly in <5 ms.

- **Endpoint:** `POST http://127.0.0.1:8765/mcp`
- **Transport:** MCP Streamable HTTP (`JSON-RPC 2.0`), `Content-Type: application/json`, supports standard `Content-Length`, `Transfer-Encoding: chunked`, and local CORS `OPTIONS` preflight.
- **Flags:** `--allow-writes` is required for sound injection (`airguitar_play_example` / `POST` via `call_service`). Without `--allow-writes`, all read tools still work.

---

## 2. MCP Tools Exposed in `tools/list`

`kube32 mcp` exposes **generic cluster tools** plus any **Service-declared tools** annotated via `kube32.io/mcp-tools` on `Service` manifests (`airguitar.yaml` declares the two coach tools below on `Service/airguitar-synth`):

### Recommended Coach Tools (declared on `Service/airguitar-synth`)

| Tool | Read/Write | What it does |
| --- | --- | --- |
| `airguitar_read_notes` | Read-only | Reads precise recent played events (`seq`, `source`, `t_atom_ms`, `t_mosaico_ms`, `t_synth_ms`, `latency_ms`, `fret`, `frets[6]`, `strings_mask`, `strings`, `notes`, `freqs_hz`, `x_mm`) + current `live_state` from `airguitar-synth` (`GET /history`). Filter `source="player"` to see only student strums. |
| `airguitar_play_example` | Requires `--allow-writes` | Synthesizes and plays an example chord, single note, custom 6-string fingering, arpeggio, or multi-step chord progression/riff out loud through the Mac speaker (`POST /play`). Always records `source="coach"` so student history stays clean. |

### Generic `kube32 mcp` Cluster Tools

| Tool | Read/Write | Useful for the Coach |
| --- | --- | --- |
| `list_workloads` | Read-only | Discovers `airguitar-strum`, `airguitar-neck`, `airguitar-synth` pods, resolved pod HTTP ports, services, declared `mcp_tools`, and Ingress routes. |
| `call_service` | `GET` read-only; `POST`/`PUT`/`DELETE` require `--allow-writes` | Calls any HTTP endpoint on any Service or Pod (`airguitar-synth`, `airguitar-neck`, `airguitar-strum`), automatically resolving `node.status.daemonEndpoints.kubeletEndpoint.Port`. |
| `pod_logs` | Read-only | Returns the latest structured `k32_log` lines from `airguitar-synth`, `airguitar-neck`, or `airguitar-strum`. |
| `workload_status` | Read-only | Full pod phase, node placement, restart count, Kubernetes events, and tail logs. |
| `list_devices` / `read_device` / `write_device` | `write_device` requires `--allow-writes` | Hardware `Device` discovery/control (e.g. Mosaico interaction LEDs or sensors). |

---

## 3. Tool Schemas

### `airguitar_read_notes` (backed by `GET airguitar-synth/history`)

```json
{
  "type": "object",
  "properties": {
    "source": {
      "type": "string",
      "enum": ["player", "coach", "all"],
      "description": "Filter events: 'player' (default, student only), 'coach' (demos), or 'all'"
    },
    "limit": {
      "type": "integer",
      "description": "Max recent events to return (1-32, default 20)"
    },
    "since_seq": {
      "type": "integer",
      "description": "Return only events with seq > since_seq (pass previous latest_seq for incremental polling)"
    }
  },
  "required": []
}
```

### `airguitar_play_example` (backed by `POST airguitar-synth/play`)

```json
{
  "type": "object",
  "properties": {
    "chord": {
      "type": "string",
      "description": "Named chord preset (Em, E, Am, A, C, G, D, Dm, F, Bm, E7, A7, G7, D7, C7, open) or single note (e.g. E2, F#3, Bb3, E4)"
    },
    "frets": {
      "type": "array",
      "items": { "type": "integer" },
      "description": "Custom 6-string fingering [E2, A2, D3, G3, B3, E4], -1 for muted string, 0-20 for fret (e.g. [0, 2, 2, 0, 0, 0] for Em)"
    },
    "fret": {
      "type": "integer",
      "description": "Single fret (0-20) applied across strings_mask"
    },
    "strings_mask": {
      "type": "integer",
      "description": "6-bit string mask (1=E2, 2=A2, 4=D3, 8=G3, 16=B3, 32=E4, 63=all)"
    },
    "stagger_ms": {
      "type": "integer",
      "description": "Delay between strings in ms: 15 (default down-strum) or 140-200 (slow arpeggio)"
    },
    "sequence": {
      "type": "array",
      "items": { "type": "string" },
      "description": "Up to 9 chords or notes played in sequence, e.g. [\"G\", \"D\", \"Em\", \"C\"] or [\"E2\", \"G2\", \"A2\", \"B2\"]"
    },
    "step_ms": {
      "type": "integer",
      "description": "Time between steps in sequence (120-1500 ms, default 500)"
    },
    "volume": {
      "type": "integer",
      "description": "Output gain percentage (1-100, default 100)"
    }
  },
  "required": []
}
```

---

## 4. JSON-RPC 2.0 Examples

### Initialize & Discover Tools

```sh
curl -s http://127.0.0.1:8765/mcp \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"agora-coach","version":"1.0"}}}'

curl -s http://127.0.0.1:8765/mcp \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}}'
```

### Read Student's Played Notes (Excluding Coach Demos)

```sh
curl -s http://127.0.0.1:8765/mcp \
  -H 'Content-Type: application/json' \
  -d '{
    "jsonrpc": "2.0",
    "id": 3,
    "method": "tools/call",
    "params": {
      "name": "airguitar_read_notes",
      "arguments": {"source": "player", "limit": 10, "since_seq": 0}
    }
  }'
```

Parsed `content[0].text` payload:

```json
{
  "ok": true,
  "pod": "airguitar-synth",
  "source_filter": "player",
  "uptime_ms": 48210,
  "total_events": 4,
  "latest_seq": 4,
  "count": 2,
  "live_state": {
    "calibrated": true,
    "have_state": true,
    "fret": 5,
    "strings_mask": 7,
    "strings": ["E2", "A2", "D3"],
    "x_mm": 150,
    "t_mosaico_ms": 48190
  },
  "events": [
    {
      "seq": 3,
      "strum_seq": 2,
      "source": "player",
      "origin": "mosaico-play",
      "chord": "",
      "t_atom_ms": 45100,
      "t_mosaico_ms": 45112,
      "t_synth_ms": 45118,
      "latency_ms": 18,
      "synth_ms": 4,
      "calibrated": true,
      "fret": 5,
      "frets": [5, 5, 5, -1, -1, -1],
      "pressed_mask": 7,
      "strings_mask": 7,
      "strings": ["E2", "A2", "D3"],
      "notes": ["A2", "D3", "G3"],
      "freqs_hz": [110.0, 146.8, 196.0],
      "x_mm": 150,
      "stagger_ms": 15,
      "audio_rc": 22050,
      "samples": 22050
    }
  ]
}
```

> **Incremental polling:** Save `latest_seq` before the learner starts a take, then query `since_seq: <saved_seq>` after the take to inspect ONLY the new strums from that attempt!

### Inject Example Sounds (Coach Audio Out Loud on Mac Speaker)

**Play a named chord (`Em`):**

```sh
curl -s http://127.0.0.1:8765/mcp \
  -H 'Content-Type: application/json' \
  -d '{
    "jsonrpc": "2.0",
    "id": 4,
    "method": "tools/call",
    "params": {
      "name": "airguitar_play_example",
      "arguments": {"chord": "Em", "stagger_ms": 15}
    }
  }'
```

**Play a slow C-major arpeggio (custom 6-string fingering, muted low E):**

```sh
curl -s http://127.0.0.1:8765/mcp \
  -H 'Content-Type: application/json' \
  -d '{
    "jsonrpc": "2.0",
    "id": 5,
    "method": "tools/call",
    "params": {
      "name": "airguitar_play_example",
      "arguments": {"frets": [-1, 3, 2, 0, 1, 0], "stagger_ms": 160}
    }
  }'
```

**Play a 4-chord lead-in progression (e.g. *Perfect* chorus `G -> Em -> C -> D`):**

```sh
curl -s http://127.0.0.1:8765/mcp \
  -H 'Content-Type: application/json' \
  -d '{
    "jsonrpc": "2.0",
    "id": 6,
    "method": "tools/call",
    "params": {
      "name": "airguitar_play_example",
      "arguments": {"sequence": ["G", "Em", "C", "D"], "step_ms": 650, "stagger_ms": 18}
    }
  }'
```

### Generic `call_service` & `pod_logs` Equivalents

Any tool above can also be called through the generic kube32 tools:

```json
// Read history generically:
{"name": "call_service", "arguments": {"service": "airguitar-synth", "method": "GET", "path": "/history", "query": {"source": "player", "limit": 10}}}

// Play chord generically:
{"name": "call_service", "arguments": {"service": "airguitar-synth", "method": "POST", "path": "/play", "body": {"chord": "Em", "stagger_ms": 15}}}

// Read live neck state on ESP-Mosaico:
{"name": "call_service", "arguments": {"service": "airguitar-neck", "method": "GET", "path": "/status"}}

// Read structured logs from any pod:
{"name": "pod_logs", "arguments": {"name": "airguitar-synth", "tail_lines": 30}}
```

---

## 5. Minimal Python Client Snippet (for Agora Server / Custom Tool Bridge)

```python
import json, urllib.request

class Kube32McpClient:
    def __init__(self, url="http://127.0.0.1:8765/mcp", token=None):
        self.url = url
        self.token = token
        self._id = 0
        self.rpc("initialize", {
            "protocolVersion": "2025-11-25",
            "capabilities": {},
            "clientInfo": {"name": "agora-geektar-coach", "version": "1.0"},
        })

    def rpc(self, method, params=None):
        self._id += 1
        headers = {"Content-Type": "application/json", "Accept": "application/json"}
        if self.token:
            headers["Authorization"] = f"Bearer {self.token}"
        body = json.dumps({"jsonrpc": "2.0", "id": self._id, "method": method, "params": params or {}}).encode()
        req = urllib.request.Request(self.url, data=body, headers=headers, method="POST")
        with urllib.request.urlopen(req, timeout=15) as r:
            res = json.loads(r.read().decode())
        if "error" in res:
            raise RuntimeError(res["error"]["message"])
        return res["result"]

    def call(self, tool, **arguments):
        res = self.rpc("tools/call", {"name": tool, "arguments": arguments})
        text = "\n".join(c["text"] for c in res.get("content", []) if c.get("type") == "text")
        if res.get("isError"):
            raise RuntimeError(text)
        return json.loads(text)

# Usage:
mcp = Kube32McpClient("http://127.0.0.1:8765/mcp")
take = mcp.call("airguitar_read_notes", source="player", limit=10)
mcp.call("airguitar_play_example", sequence=["G", "Em", "C", "D"], step_ms=650)
```
