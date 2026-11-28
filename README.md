# Geektar — 3-Node kube32 Air Guitar + Agora Voice Coach

A distributed 3-node [kube32](https://github.com/arterialist/kube32) pocket air guitar built for the Physical AI Hackathon Malaysia (**Track 2: Best Innovation**, [team strategy](hackathon-strategy.md)). It combines an **ESP-Mosaico (ESP32-S31)** fretboard, a wireless **M5Stack AtomS3 Lite** strummer, a **macOS CoreAudio** Karplus-Strong guitar synthesizer, and an **Agora Conversational AI** coach connected to the synth over MCP.

## Architecture

```text
  [AtomS3 Lite: airguitar-strum]            [ESP-Mosaico: airguitar-neck]
   GPIO 41 button + GPIO 35 LED              480x480 AMOLED (6 strings)
   1st click -> calibrate                    5-point touch + BMI270 IMU
   clicks    -> strum                        gravity-compensated local-X fret
   hold 1.5s -> recalibrate                           │
              │                                       │ airguitar.play
              └── airguitar.control / airguitar.strum ┘ (latched fret+strings)
                                                      │
                                                      ▼
                                        [macOS: airguitar-synth]
                                         Karplus-Strong 6-string PCM synth
                                         CoreAudio 48 kHz speakers
                                         GET /history & POST /play
                                                      ▲
                                                      │ Geektar MCP adapter
                                                      │ (start_practice /
                                                      │  review_take)
                                                      ▼
                                            [Agora Voice Coach]
```

All cross-node events use compact ASCII JSON (`<= 160` bytes, under `K32_MAX_EVENT_BYTES = 200` for ESP-NOW & UDP bridging) defined in `pods/common/airguitar_proto.h`.

| Node | Pod | Hardware / Budget | Emits | Subscribes |
| --- | --- | --- | --- | --- |
| AtomS3 Lite (`kube32.io/board: atoms3-lite`) | `airguitar-strum` | GPIO 41 button, GPIO 35 WS2812C LED (`6.6 KiB` wasm, `4 KiB` linear, `33 KiB` admission in 80 KiB pool) | `airguitar.control`, `airguitar.strum` | — |
| ESP-Mosaico (`kube32.io/board: esp-mosaico`) | `airguitar-neck` | 480×480 AMOLED, 5-point touch, BMI270 I2C0 (`29.2 KiB` wasm, `64 KiB` linear) | `airguitar.state`, `airguitar.play` | `airguitar.control`, `airguitar.strum` |
| macOS (`kube32.io/board: macos`) | `airguitar-synth` | CoreAudio speaker (`hardware.kube32.io/speaker`, `24.0 KiB` wasm, `256 KiB` linear) | — | `airguitar.control`, `airguitar.state`, `airguitar.strum`, `airguitar.play` |

Standard 6-string tuning (bits `0..5`): `E2 (82.41 Hz)`, `A2 (110.00 Hz)`, `D3 (146.83 Hz)`, `G3 (196.00 Hz)`, `B3 (246.94 Hz)`, `E4 (329.63 Hz)`.

## Repository Layout

- `pods/common/airguitar_proto.h` — shared freestanding JSON event codec & guitar tuning/note helpers
- `pods/strum/` — AtomS3 Lite button/LED pod (`strum.c`, `Makefile`)
- `pods/neck/` — ESP-Mosaico AMOLED + 5-point touch + Mahony IMU local-X neck pod (`airguitar_neck.c`, `bmi270_wasm.h`, `neck_tracker.h`, `Makefile`)
- `pods/synth/` — macOS Karplus-Strong guitar synth + 32-event ring buffer + coach chord/progression playback (`airguitar_synth.c`, `Makefile`)
- `manifests/airguitar.yaml` — 3 Pods, 3 Services (with `kube32.io/mcp-tools` on `airguitar-synth`), and `airguitar` Ingress (`/airguitar/events` SSE)
- `scripts/airguitar_sse_bridge.py` — SSE-to-UDP `:7400` bridge when venue Wi-Fi enforces AP client isolation
- `scripts/geektar_coach.py` and `scripts/geektar_score.py` — Agora MCP adapter and score selection
- `docs/MCP_COACH.md` — Agora voice coach integration guide (`kube32 mcp --http`, tool schemas, JSON-RPC examples)

## Build

Requires `clang` (`--target=wasm32`), `rust-lld` / `wasm-ld`, Python 3, and a local `kube32` checkout (with `local/kit` ESP-Mosaico HAL + macOS CoreAudio):

```sh
# 1. Build kube32-sim on macOS (inside your kube32 checkout)
cmake -B build && cmake --build build --target kube32-sim -j

# 2. Build all 3 Geektar Wasm pods and render build/airguitar.yaml
make
# (or specify kube32 path explicitly: make KUBE32_ROOT=/path/to/kube32)
```

## Cluster Bring-Up & Deploy

### Option A — Direct LAN / Phone Hotspot (Recommended for Wireless Demo)

Connect the Mac, unplugged ESP-Mosaico, and unplugged AtomS3 Lite to the same 2.4 GHz network without AP client isolation:

```sh
# Start Mac control plane with CoreAudio speaker (--pod-port 17000 avoids macOS AirPlay on :7000)
./build/kube32-sim --role standalone --kubelet-name mac-audio --board macos \
  --workers "" --bind 0.0.0.0 --node-ip auto --port 6443 --pod-port 17000
```

Provision both boards once over serial (`K32_CMD:WIFI:<SSID>:<PASS>`, `K32_CMD:ROLE:worker`, `K32_CMD:API:<MAC_IP>`, `K32_CMD:BOARD:esp-mosaico` / `atoms3-lite`, `K32_CMD:AP:off`), then deploy:

```sh
kubectl --context kube32 apply -f build/airguitar.yaml
```

### Option B — Venue Wi-Fi with AP Client Isolation (Mosaico SoftAP + USB Gateway)

Keep the Mac on venue Wi-Fi for Agora internet access, run ESP-Mosaico as control plane with its built-in `Kube32-Cluster` SoftAP (`192.168.4.1`) for wireless AtomS3 Lite, and join the Mac as a worker over the serial gateway:

```sh
# 1. Serial gateway to ESP-Mosaico
python3 "$KUBE32_ROOT/tools/kube32_serial_gateway.py" \
  --port /dev/cu.usbmodem1234561 --map 6443:6443 --map 18080:80 --map 17000:7000

# 2. Mac CoreAudio worker node
"$KUBE32_ROOT/build/kube32-sim" --role worker --node-name mac-audio --board macos \
  --join http://127.0.0.1:6443 --pod-port 17001 --ipc-port 7400

# 3. Deploy manifests (use `create -f` over the serial gateway because `apply`
#    duplicates last-applied-configuration and can exceed the 60 KiB gateway body cap)
kubectl --context mosaico create -f build/airguitar.yaml

# 4. Bridge Mosaico Ingress SSE events -> Mac kube32-sim UDP :7400
python3 scripts/airguitar_sse_bridge.py \
  --sse-url http://127.0.0.1:18080/airguitar/events --udp-host 127.0.0.1 --udp-port 7400
```

## Playing the Air Guitar

1. **Amber pulsing LED on AtomS3 Lite (`waiting_ref`):** hold the ESP-Mosaico at your starting neck position.
2. **First click on AtomS3 Lite:** locks Mosaico reference (`fret = 0`, `x = 0 mm`). LED flashes cyan then turns steady **green**; Mac plays an A4→E5 confirmation chime.
3. **Slide & Fret:** slide ESP-Mosaico along its **device-local X axis** (gravity-compensated at any tilt/rotation) to select frets `0..20`, and touch up to 5 of the 6 string lines on the 480×480 AMOLED.
4. **Click AtomS3 Lite to strum:** LED flashes gold, Mosaico latches the current fret and pressed strings into `airguitar.play`, and the Mac plays the plucked 6-string chord through its speakers.
5. **Unlock & reposition from scratch anytime:**
   - **Fast front-button hold (`>= 700 ms`):** unlocks Mosaico back to `WAIT FOR REF` (LED flashes **magenta**, then pulses **amber**) without adding any double-click delay to normal strumming — move Mosaico to your new starting position and click once to re-lock!
   - **Side hardware `RST` button on AtomS3 Lite:** hardware-reboots the ESP32-S3 (the side button is wired to `EN`/`RST`, not a GPIO), and `airguitar-strum` automatically emits an unlock `reset` event on boot so Mosaico returns to `WAIT FOR REF` automatically.

## Agora Voice Coach (MCP)

The [Agora setup guide](docs/AGORA_SETUP.md) connects Agent Studio to a dedicated MCP adapter. It exposes `start_practice` to cue the selected score range and `review_take` to compare the learner's strums with the chord targets. The adapter uses the existing synth's `/play` and `/history` routes. The [coach prompt](docs/GEEKTAR_COACH_PROMPT.md) includes a one-bar retry the judges can play.

For direct synth access through kube32, use the [low-level MCP guide](docs/MCP_COACH.md):

```sh
PYTHONPATH="$KUBE32_ROOT/python/src" KUBE32_INGRESS_URL=http://127.0.0.1:18080 \
  python3 -m kube32 mcp --http 127.0.0.1:8765 --context mosaico --allow-writes
```

This exposes `airguitar_read_notes` (reads student strums/notes/frets/timings from `GET /history?source=player`) and `airguitar_play_example` (plays chords, custom fingerings, arpeggios, or progressions via `POST /play` tagged `source=coach`).

## HTTP Diagnostics

- **Strum (`airguitar-strum`):** `GET /status`, `POST /click`, `POST /calibrate`, `POST /strum`, `POST /long-press`, `POST /reset`
- **Neck (`airguitar-neck`):** `GET /status`, `POST /calibrate` (`?action=reset`), `POST /sim?fret=<f>&strings=<mask>&x_mm=<mm>`
- **Synth (`airguitar-synth`):** `GET /status`, `GET /history?limit=20&since_seq=0&source=player|coach|all`, `POST /play` (or `/inject`), `POST /test-strum?fret=<f>&strings=<mask>`
