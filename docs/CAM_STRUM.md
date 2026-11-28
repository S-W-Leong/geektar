# On-Device ESP-Mosaico Camera + Quantized Tiny-YOLO Fist Strumming (`airguitar-cam-strum`)

`airguitar-cam-strum` runs **directly on ESP-Mosaico (`esp32-d1177a`)** alongside `airguitar-neck` (dual-core `PODCORES=2`, 28.5 MiB free PSRAM, separate `hardware.kube32.io/camera` grant) to detect right-hand fist strumming on-device with **zero Mac camera** and **zero serial-gateway image transfer bottleneck**.

## On-Device Pipeline (ESP-Mosaico `esp32-d1177a`)

```
ESP-Mosaico Left-Slot DVP CameraBoard (1280x720 YUV422)
        │  k32_camera_capture_jpeg(quality=15)  (~25 KiB hardware JPEG)
        ▼
┌─────────────────────────────────────────────────────────────────────────┐
│ Pod: airguitar-cam-strum (Wasm on esp32-d1177a, 512 KiB PSRAM)         │
│  1. jpeg_dc.h     — Baseline JPEG DC-only decoder (0 IDCT, 0 AC math)  │
│                     -> 48x32x3 int8 YCbCr (MAE ~1.1/255 vs OpenCV)     │
│  2. tiny_yolo.h   — 5-layer quantized Tiny-YOLO-Fist-Int8 (15.1 KiB)   │
│                     3->12->24->24->24->5 (6x4 YOLO grid, 0.56 MMACs)   │
│                     Native 320 MHz k32_conv3x3_i8 + k32_quantize_i8    │
│  3. cam_strum.c   — 1-Euro velocity filter (vy) + strum-zone crossing  │
│                     + velocity gate + debounce + re-arm hysteresis     │
│  4. k32_event_emit("airguitar.strum") -> <1 ms local to airguitar-neck │
└─────────────────────────────────┬───────────────────────────────────────┘
                                  ▼
     airguitar-neck (esp32-d1177a: AMOLED flash + fret/string latch -> airguitar.play)
                                  ▼
     airguitar-synth (mac-audio: Karplus-Strong 6-string Mac CoreAudio sound)
```

## Model Details (`Tiny-YOLO-Fist-Int8`)

- **Input**: `48 x 32 x 3` signed `int8` YCbCr (`[-127..+127]`, `in_scale = 1/127`). Using YCbCr straight from JPEG DC skips color conversion and gives lighting-invariant skin/fist chroma (`Cb`, `Cr`).
- **Backbone + YOLO Head** (all executed via kube32 native `k32_conv3x3_i8` + `k32_quantize_i8` host kernels):
  1. `Conv3x3(3 -> 12, s=2, p=1) + ReLU` (`24x16x12`)
  2. `Conv3x3(12 -> 24, s=2, p=1) + ReLU` (`12x8x24`)
  3. `Conv3x3(24 -> 24, s=2, p=1) + ReLU` (`6x4x24`)
  4. `Conv3x3(24 -> 24, s=1, p=1) + ReLU` (`6x4x24`)
  5. `Conv3x3(24 -> 5, s=1, p=1)` (`6x4x5` grid: `[obj_logit, tx, ty, tw, th]`)
- **Size**: `15,100 B` packed int8 weights + per-channel float32 scales & biases — embedded directly in `airguitar-cam-strum.wasm` (`< 38 KiB` total Wasm, `< 52 KiB` rendered YAML — safely under the 60 KiB serial gateway request limit!).
- **Hot-swappable Flash Blob**: On startup (or via `POST /config?reload_model=1`), the pod checks `k32_blob_open("fist-yolo-weights")` first and falls back automatically to the embedded trained weights.

## Build & Deploy to ESP-Mosaico

```bash
# 1. Build on-device Wasm pod
make -C pods/cam-strum KUBE32_ROOT=/Users/arterialist/Projects/kube32/.agents/session/mosaico/wt-kit

# 2. Render inline base64 manifest -> build/airguitar-cam-strum.yaml
python3 -c 'import base64; b=base64.b64encode(open("build/airguitar-cam-strum.wasm","rb").read()).decode(); open("build/airguitar-cam-strum.yaml","w").write(open("manifests/airguitar-cam-strum.yaml").read().replace("@airguitar-cam-strum.wasm",b))'

# 3. Deploy onto esp32-d1177a (replace any old copy first)
kubectl --context mosaico delete pod airguitar-cam-strum --ignore-not-found
kubectl --context mosaico create -f build/airguitar-cam-strum.yaml
kubectl --context mosaico get pods -o wide
```

## Pod HTTP API (`http://127.0.0.1:17000`, `-H "X-Kube32-Pod: default/airguitar-cam-strum"`)

| Endpoint | Description |
|---|---|
| `GET /status` (or `/`) | Live `fps`, `capture_ms`, `decode_ms`, `infer_ms`, `total_ms`, `frames`, `model_loaded`, `model_source`, `last_conf`, `cx`, `cy`, `vy`, `strum_count`, `armed_down`, `armed_up`, `config`, `camera` |
| `GET /frame.jpg` | Returns the last captured Mosaico hardware JPEG (`?fresh=1&quality=50` for an on-demand snapshot) |
| `POST /config` | Live-tune `auto_cam` (`0/1`), `jpeg_q` (`10..90`), `cam_rot` (`0/90/180/270`), `zone_y`, `hyst_y`, `min_vy`, `min_conf`, `debounce_ms`, `track_timeout_ms`, `up_strum`, `log_every`, `reload_model=1` |
| `POST /detect` | External/manual detection override `{cx, cy, w, h, conf, t_ms, present}` |
| `POST /reset` | Reset 1-Euro filter & re-arm (`?emit_ctrl=1` to emit `airguitar.control` reset) |
| `POST /strum` | Direct test strum trigger (`?up=1` for up-strum) |

## 60-Second Fine-Tuning on Your Own Right Fist (ESP-Mosaico)

```bash
cd ml/fist-yolo
source .venv/bin/activate

# 1. Capture & auto-label ~60 frames of your right fist from Mosaico's CameraBoard
python capture_mosaico_dataset.py --count 60 --show

# 2. Fine-tune Tiny-YOLO-Fist-Int8 on Apple Silicon MPS (~15s) -> exports .h and .bin
python train_tiny_mosaico.py --data dataset_mosaico/dataset.yaml

# 3a. Hot-swap weights into Mosaico flash blob (no Wasm rebuild required!):
curl -X PUT --data-binary @runs/tiny_mosaico/fist_yolo_mosaico.bin \
  http://127.0.0.1:6443/api/v1/nodes/esp32-d1177a/proxy/blobs/fist-yolo-weights
curl -X POST http://127.0.0.1:17000/config?reload_model=1 \
  -H "X-Kube32-Pod: default/airguitar-cam-strum"

# 3b. Or bake into Wasm and redeploy:
#     make -C ../../pods/cam-strum ... && kubectl --context mosaico create -f ...
```

## Optional Mac Webcam Mode (`ml/fist-yolo/detector.py`)

`detector.py` (with `capture_dataset.py` + `train_fist_yolo.py` for full YOLO11n MPS/ONNX on Mac) also remains available and can feed `POST /detect` into `airguitar-cam-strum` whenever you want 30 FPS Mac-webcam strumming:

```bash
cd ml/fist-yolo && source .venv/bin/activate
python detector.py --source webcam --flip --show \
  --pod-url http://127.0.0.1:17000 --pod-header default/airguitar-cam-strum
```
