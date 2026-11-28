# Camera + Fine-Tuned YOLO Fist-Movement Strumming (`airguitar-cam-strum`)

`airguitar-cam-strum` adds a 4th WebAssembly pod and an Apple Silicon MPS-accelerated YOLO fist-tracking pipeline to the `geektar` air guitar cluster, allowing the player to strum by moving their right fist vertically through a virtual guitar-string zone instead of (or alongside) clicking AtomS3 Lite.

## Hardware & Topology Findings

1. **ESP-Mosaico Camera Module (`esp32-d1177a`)**:
   - The left-slot DVP CameraBoard (`hardware.kube32.io/camera: "true"`, `mosaico.kube32.io/slot-left: "camera"`, EEPROM `0x50`) is attached and healthy, with `hardware.kube32.io/camera` allocatable (`64`) completely independent of `airguitar-neck`'s `tft-display`/`touch`/`i2c-bus-0` claims.
   - `default/mosaico-camera` Device serves live `1280x720` hardware-encoded JPEGs at:
     `GET http://127.0.0.1:6443/api/v1/nodes/esp32-d1177a/proxy/camera/snapshot?quality=60`
   - Measured latency over the USB serial gateway: **~950–1080 ms/frame** (~1 FPS, since Mosaico opens/closes DVP DMA per snapshot and transfers JPEG bytes over serial).
2. **Mac Webcam (`mac-audio`)**:
   - Captures at **30 FPS** (`640x480`), YOLO11n inference runs in **~8–14 ms** on Apple Silicon MPS, and `POST /detect` to `airguitar-cam-strum` on `mac-audio` (`127.0.0.1:17001`) has **0.6 ms average RTT** (vs ~171 ms RTT to `esp32-d1177a` over the serial gateway).
3. **Pod Placement**:
   - `manifests/airguitar-cam-strum.yaml` schedules `airguitar-cam-strum` onto `mac-audio` (`kube32.io/board: macos`) so real-time 30–60 FPS `POST /detect` kinematics run at sub-millisecond RTT with zero impact on `airguitar-neck` (`esp32-d1177a`).
   - `airguitar-cam-strum` emits standard `airguitar.strum` events (`pods/common/airguitar_proto.h`) with `seq >= 100000` (preventing dedup-ring collisions with AtomS3 Lite's `1..99999` sequence space in `airguitar-synth`).
   - On `mac-audio`, `airguitar-synth` receives `airguitar.strum` immediately and synthesizes the live fretted chord/strings streamed from `airguitar-neck` (`airguitar.state`, or `airguitar.play` when on a direct LAN/hotspot).
   - The same Wasm binary also includes `GET /frame.jpg` via `k32_camera_capture_jpeg` if you ever re-target its `nodeSelector` to `kube32.io/board: esp-mosaico` with `hardware.kube32.io/camera: "1"` and capability `CAMERA`.

## Architecture

```
Mac Webcam (30 FPS) ─┐
                     ├─► ml/fist-yolo/detector.py (YOLO11n fine-tuned fist or pose fallback on MPS/ONNX)
Mosaico CameraBoard ─┘            │  POST /detect {cx, cy, w, h, conf, t_ms}  (0.6 ms RTT)
(GET /proxy/camera/snapshot)      ▼
                     ┌──────────────────────────────────────┐
                     │ Pod: airguitar-cam-strum (Wasm)      │
                     │  • 1-Euro filter on (cx, cy) -> vy   │
                     │  • Strum zone crossing (down & up)   │
                     │  • Velocity gate + debounce + hyst   │
                     │  • k32_event_emit("airguitar.strum") │
                     └──────────────────┬───────────────────┘
                                        │ kube32 CHANNEL_IPC (airguitar.strum)
                                        ▼
                      airguitar-neck (ESP-Mosaico) + airguitar-synth (Mac CoreAudio)
```

## Build & Deploy the 4th Pod

```bash
# 1. Compile pods/cam-strum -> build/airguitar-cam-strum.wasm
make -C pods/cam-strum KUBE32_ROOT=/Users/arterialist/Projects/kube32/.agents/session/mosaico/wt-kit

# 2. Render inline base64 manifest -> build/airguitar-cam-strum.yaml
python3 -c 'import base64; b=base64.b64encode(open("build/airguitar-cam-strum.wasm","rb").read()).decode(); open("build/airguitar-cam-strum.yaml","w").write(open("manifests/airguitar-cam-strum.yaml").read().replace("@airguitar-cam-strum.wasm",b))'

# 3. Deploy alongside existing 3 pods (non-disruptive)
kubectl --context mosaico apply -f build/airguitar-cam-strum.yaml
kubectl --context mosaico get pods -o wide
```

## Pod HTTP API (`http://127.0.0.1:17001`, `Host: airguitar-cam-strum`)

| Endpoint | Description |
|---|---|
| `GET /status` (or `/`) | Live fist tracking state, filtered `(cx, cy)`, `vy`, arming flags (`armed_down`, `armed_up`), strum counters, active config, camera info |
| `POST /detect` | Ingest `{cx, cy, w, h, conf, t_ms, present}` (JSON body or query params), run 1-Euro kinematics, emit `airguitar.strum` on crossing |
| `POST /config` | Live-tune `zone_y`, `hyst_y`, `min_vy`, `debounce_ms`, `up_strum`, `min_conf`, `min_cutoff`, `beta`, `d_cutoff`, `zone_x_min`, `zone_x_max`, `log_every` |
| `POST /reset` | Reset 1-Euro filter & re-arm detector (`?emit_ctrl=1` to also emit `airguitar.control` reset) |
| `POST /strum` | Direct test strum trigger (`?up=1` for up-strum) |
| `GET /frame.jpg` | Capture hardware JPEG via `k32_camera_capture_jpeg` when running on ESP-Mosaico (HTTP 503 hint on Mac) |

## Running Real-Time Fist Strumming

```bash
cd ml/fist-yolo
source .venv/bin/activate

# Real-time 30+ FPS Mac webcam with live OpenCV HUD overlay:
python detector.py --source webcam --flip --show

# Pull frames from ESP-Mosaico's left-slot CameraBoard instead:
python detector.py --source mosaico --show
```

If no fine-tuned weights exist yet, `detector.py` automatically falls back to `yolo11n-pose.pt` on Apple Silicon MPS (tracking right-elbow -> right-wrist projected onto the right fist) so strumming works immediately out of the box.

## 2-Minute Right-Fist Fine-Tuning Workflow

```bash
cd ml/fist-yolo
source .venv/bin/activate

# 1. Auto-capture & auto-label ~150 frames of YOUR right fist (15-20 seconds)
python capture_dataset.py --source webcam --flip --count 150 --show

# 2. Fine-tune YOLO11n on Apple Silicon MPS (~60-90 seconds) + export ONNX
python train_fist_yolo.py --base yolo11n.pt --epochs 25 --imgsz 320

# 3. Run detector (automatically loads runs/fist/weights/best.pt!)
python detector.py --source webcam --flip --show
# Or run the exported ONNX model explicitly:
python detector.py --source webcam --weights runs/fist/weights/best.onnx --show
```
