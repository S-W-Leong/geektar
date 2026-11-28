#!/usr/bin/env python3
"""Real-time YOLO right-fist detector -> airguitar-cam-strum kube32 pod.

Supports two detector modes automatically:
  1. Fine-tuned YOLO fist detector (`runs/fist/weights/best.pt` or `best.onnx`),
     trained specifically on the player's right fist via `capture_dataset.py` +
     `train_fist_yolo.py` (single class: 0 = fist).
  2. Immediate zero-shot fallback using Ultralytics `yolo11n-pose.pt` on Apple
     Silicon MPS: locates the player's right wrist (#10) and right elbow (#8)
     keypoints and projects the right-fist bounding box at 30-60+ FPS with zero
     training required.

Supports two camera sources:
  - `--source webcam`  (default): Mac webcam via OpenCV (30+ FPS, lowest latency)
  - `--source mosaico`: ESP-Mosaico left-slot DVP CameraBoard via kube32 API
    proxy (`GET /api/v1/nodes/esp32-d1177a/proxy/camera/snapshot?quality=60`),
    with automatic webcam fallback unless `--no-fallback` is passed.

Posts detections (`{cx, cy, w, h, conf, t_ms, present}`) over persistent HTTP
keep-alive to `airguitar-cam-strum` (`POST /detect`), which runs the 1-Euro
velocity filter + strum-zone crossing state machine and emits `airguitar.strum`
on the kube32 event bus.
"""
from __future__ import annotations

import argparse
import os
import sys
import time
from pathlib import Path
from typing import Optional, Tuple

import cv2
import numpy as np
import requests

SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_FT_PT = SCRIPT_DIR / "runs" / "fist" / "weights" / "best.pt"
DEFAULT_FT_ONNX = SCRIPT_DIR / "runs" / "fist" / "weights" / "best.onnx"
DEFAULT_POSE_MODEL = "yolo11n-pose.pt"


def pick_device(requested: str) -> str:
    if requested != "auto":
        return requested
    try:
        import torch

        if torch.backends.mps.is_available():
            return "mps"
        if torch.cuda.is_available():
            return "cuda:0"
    except Exception:
        pass
    return "cpu"


def resolve_weights(weights_arg: Optional[str]) -> Tuple[str, str]:
    """Return (weights_path, mode) where mode is 'fist' or 'pose'."""
    if weights_arg:
        p = Path(weights_arg)
        mode = "pose" if "pose" in p.name.lower() else "fist"
        return str(p), mode
    if DEFAULT_FT_PT.is_file():
        return str(DEFAULT_FT_PT), "fist"
    if DEFAULT_FT_ONNX.is_file():
        return str(DEFAULT_FT_ONNX), "fist"
    return DEFAULT_POSE_MODEL, "pose"


class OnnxFistDetector:
    """Lightweight ONNX Runtime detector for exported YOLOv8/YOLO11 single-class fist models."""

    def __init__(self, onnx_path: str, imgsz: int = 320, conf: float = 0.35):
        import onnxruntime as ort

        providers = []
        avail = ort.get_available_providers()
        if "CoreMLExecutionProvider" in avail:
            providers.append("CoreMLExecutionProvider")
        providers.append("CPUExecutionProvider")
        self.session = ort.InferenceSession(onnx_path, providers=providers)
        self.input_name = self.session.get_inputs()[0].name
        self.imgsz = imgsz
        self.conf = conf
        shape = self.session.get_inputs()[0].shape
        if len(shape) == 4 and isinstance(shape[2], int) and shape[2] > 0:
            self.imgsz = int(shape[2])

    def _letterbox(self, frame: np.ndarray) -> Tuple[np.ndarray, float, int, int]:
        h, w = frame.shape[:2]
        r = min(self.imgsz / w, self.imgsz / h)
        nw, nh = int(round(w * r)), int(round(h * r))
        resized = cv2.resize(frame, (nw, nh), interpolation=cv2.INTER_LINEAR)
        dw = (self.imgsz - nw) // 2
        dh = (self.imgsz - nh) // 2
        canvas = np.full((self.imgsz, self.imgsz, 3), 114, dtype=np.uint8)
        canvas[dh : dh + nh, dw : dw + nw] = resized
        rgb = cv2.cvtColor(canvas, cv2.COLOR_BGR2RGB).astype(np.float32) / 255.0
        blob = np.transpose(rgb, (2, 0, 1))[None, ...]
        return blob, r, dw, dh

    def detect(self, frame: np.ndarray) -> Optional[Tuple[float, float, float, float, float]]:
        h, w = frame.shape[:2]
        blob, r, dw, dh = self._letterbox(frame)
        out = self.session.run(None, {self.input_name: blob})[0]
        # Ultralytics ONNX output: (1, 4+nc, N) -> transpose to (N, 4+nc)
        preds = out[0]
        if preds.ndim == 2 and preds.shape[0] < preds.shape[1]:
            preds = preds.T
        if preds.shape[0] == 0:
            return None
        scores = preds[:, 4:].max(axis=1)
        best_idx = int(np.argmax(scores))
        best_conf = float(scores[best_idx])
        if best_conf < self.conf:
            return None
        cx_i, cy_i, bw_i, bh_i = preds[best_idx, :4]
        cx = ((cx_i - dw) / r) / float(w)
        cy = ((cy_i - dh) / r) / float(h)
        bw = (bw_i / r) / float(w)
        bh = (bh_i / r) / float(h)
        return (
            float(np.clip(cx, 0.0, 1.0)),
            float(np.clip(cy, 0.0, 1.0)),
            float(np.clip(bw, 0.02, 1.0)),
            float(np.clip(bh, 0.02, 1.0)),
            best_conf,
        )


class UltralyticsFistDetector:
    """Ultralytics YOLO detector supporting both fine-tuned fist bbox models and zero-shot pose fallback."""

    def __init__(
        self,
        weights: str,
        mode: str,
        device: str = "mps",
        imgsz: int = 320,
        conf: float = 0.35,
        hand: str = "right",
    ):
        from ultralytics import YOLO

        self.weights = weights
        self.mode = mode
        self.device = device
        self.imgsz = imgsz
        self.conf = conf
        self.hand = hand
        self.model = YOLO(weights)

    def detect(self, frame: np.ndarray) -> Optional[Tuple[float, float, float, float, float]]:
        h, w = frame.shape[:2]
        results = self.model.predict(
            frame,
            imgsz=self.imgsz,
            conf=self.conf,
            device=self.device,
            verbose=False,
        )
        if not results:
            return None
        r = results[0]

        if self.mode == "pose":
            return self._extract_pose_fist(r, w, h)

        if r.boxes is None or len(r.boxes) == 0:
            return None
        confs = r.boxes.conf.detach().cpu().numpy()
        xywhn = r.boxes.xywhn.detach().cpu().numpy()
        best = int(np.argmax(confs))
        cx, cy, bw, bh = xywhn[best]
        return float(cx), float(cy), float(bw), float(bh), float(confs[best])

    def _extract_pose_fist(
        self, r, frame_w: int, frame_h: int
    ) -> Optional[Tuple[float, float, float, float, float]]:
        """Project right (or left) fist bbox from COCO pose keypoints (elbow -> wrist)."""
        if r.keypoints is None or r.keypoints.xy is None or len(r.keypoints.xy) == 0:
            return None

        # COCO keypoint indices: 7=left_elbow, 8=right_elbow, 9=left_wrist, 10=right_wrist
        elbow_idx = 8 if self.hand == "right" else 7
        wrist_idx = 10 if self.hand == "right" else 9

        xy_all = r.keypoints.xy.detach().cpu().numpy()
        conf_all = (
            r.keypoints.conf.detach().cpu().numpy()
            if r.keypoints.conf is not None
            else np.ones((xy_all.shape[0], xy_all.shape[1]), dtype=np.float32)
        )

        best_det = None
        best_score = -1.0
        for p_idx in range(xy_all.shape[0]):
            w_conf = float(conf_all[p_idx, wrist_idx])
            if w_conf < self.conf:
                continue
            wx, wy = float(xy_all[p_idx, wrist_idx, 0]), float(xy_all[p_idx, wrist_idx, 1])
            if wx <= 0.0 and wy <= 0.0:
                continue

            e_conf = float(conf_all[p_idx, elbow_idx])
            ex, ey = float(xy_all[p_idx, elbow_idx, 0]), float(xy_all[p_idx, elbow_idx, 1])

            if e_conf >= 0.25 and (ex > 0.0 or ey > 0.0):
                dx, dy = wx - ex, wy - ey
                arm_len = float(np.hypot(dx, dy))
                # Project 20% past wrist along forearm vector onto closed fist center
                fx = wx + 0.20 * dx
                fy = wy + 0.20 * dy
                box_px = max(44.0, min(max(frame_w, frame_h) * 0.35, arm_len * 0.45))
            else:
                fx, fy = wx, wy
                box_px = max(56.0, min(frame_w, frame_h) * 0.16)

            if w_conf > best_score:
                best_score = w_conf
                best_det = (
                    float(np.clip(fx / frame_w, 0.0, 1.0)),
                    float(np.clip(fy / frame_h, 0.0, 1.0)),
                    float(np.clip(box_px / frame_w, 0.04, 0.50)),
                    float(np.clip(box_px / frame_h, 0.04, 0.50)),
                    w_conf,
                )
        return best_det


class FrameSource:
    """Unified frame reader for Mac webcam or ESP-Mosaico DVP CameraBoard HTTP snapshots."""

    def __init__(
        self,
        source: str,
        camera_id: int = 0,
        mosaico_url: str = "http://127.0.0.1:6443/api/v1/nodes/esp32-d1177a/proxy/camera/snapshot?quality=60",
        flip: bool = False,
        fallback_webcam: bool = True,
    ):
        self.source = source
        self.camera_id = camera_id
        self.mosaico_url = mosaico_url
        self.flip = flip
        self.fallback_webcam = fallback_webcam
        self.cap: Optional[cv2.VideoCapture] = None
        self.session = requests.Session()
        self.active_source = source
        self._init_source()

    def _open_webcam(self) -> bool:
        cap = cv2.VideoCapture(self.camera_id)
        if not cap.isOpened():
            return False
        cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
        cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
        cap.set(cv2.CAP_PROP_FPS, 30)
        self.cap = cap
        self.active_source = f"webcam:{self.camera_id}"
        return True

    def _probe_mosaico(self) -> bool:
        try:
            resp = self.session.get(self.mosaico_url, timeout=4.0)
            return resp.status_code == 200 and len(resp.content) > 256 and resp.content[:2] == b"\xff\xd8"
        except Exception:
            return False

    def _init_source(self) -> None:
        if self.source == "mosaico":
            if self._probe_mosaico():
                self.active_source = "mosaico"
                return
            if self.fallback_webcam and self._open_webcam():
                print(
                    f"[cam-strum] Mosaico camera unavailable at {self.mosaico_url}; fell back to Mac webcam",
                    file=sys.stderr,
                    flush=True,
                )
                return
            raise RuntimeError(f"Mosaico camera unavailable at {self.mosaico_url}")

        if self.source == "auto":
            if self._open_webcam():
                return
            if self._probe_mosaico():
                self.active_source = "mosaico"
                return
            raise RuntimeError("Neither Mac webcam nor ESP-Mosaico camera is reachable")

        if not self._open_webcam():
            raise RuntimeError(f"Failed to open webcam {self.camera_id}")

    def read(self) -> Optional[np.ndarray]:
        if self.active_source == "mosaico":
            try:
                resp = self.session.get(self.mosaico_url, timeout=4.0)
                if resp.status_code != 200:
                    return None
                arr = np.frombuffer(resp.content, dtype=np.uint8)
                frame = cv2.imdecode(arr, cv2.IMREAD_COLOR)
            except Exception:
                return None
        else:
            if self.cap is None:
                return None
            ok, frame = self.cap.read()
            if not ok or frame is None:
                return None

        if frame is not None and self.flip:
            frame = cv2.flip(frame, 1)
        return frame

    def close(self) -> None:
        if self.cap is not None:
            self.cap.release()
            self.cap = None
        self.session.close()


def draw_overlay(
    frame: np.ndarray,
    det: Optional[Tuple[float, float, float, float, float]],
    pod_resp: Optional[dict],
    zone_y: float,
    hyst_y: float,
    fps: float,
    infer_ms: float,
    mode_label: str,
    flash_until: float,
    last_dir: str,
) -> np.ndarray:
    vis = frame.copy()
    h, w = vis.shape[:2]

    zy = int(round(zone_y * h))
    yu = int(round((zone_y - hyst_y) * h))
    yl = int(round((zone_y + hyst_y) * h))

    # Hysteresis band + guitar string plane
    band = vis.copy()
    cv2.rectangle(band, (0, yu), (w, yl), (40, 120, 220), -1)
    vis = cv2.addWeighted(band, 0.16, vis, 0.84, 0.0)
    line_color = (0, 255, 255) if time.monotonic() < flash_until else (0, 200, 255)
    thickness = 4 if time.monotonic() < flash_until else 2
    cv2.line(vis, (0, zy), (w, zy), line_color, thickness)
    cv2.putText(vis, "STRUM ZONE", (12, max(20, zy - 8)), cv2.FONT_HERSHEY_SIMPLEX, 0.55, line_color, 2)

    if det is not None:
        cx, cy, bw, bh, conf = det
        x1 = int((cx - bw * 0.5) * w)
        y1 = int((cy - bh * 0.5) * h)
        x2 = int((cx + bw * 0.5) * w)
        y2 = int((cy + bh * 0.5) * h)
        pcx, pcy = int(cx * w), int(cy * h)
        cv2.rectangle(vis, (x1, y1), (x2, y2), (0, 255, 100), 2)
        cv2.circle(vis, (pcx, pcy), 6, (0, 255, 255), -1)
        cv2.putText(
            vis,
            f"FIST {conf:.2f}",
            (x1, max(20, y1 - 8)),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.6,
            (0, 255, 100),
            2,
        )

    vy = float(pod_resp.get("vy", 0.0)) if pod_resp else 0.0
    strums = int(pod_resp.get("strums", 0)) if pod_resp else 0
    armed = ""
    if pod_resp:
        armed = ("D" if pod_resp.get("armed_down") else "-") + ("U" if pod_resp.get("armed_up") else "-")

    # Velocity bar on right side
    bar_x = w - 28
    bar_mid = h // 2
    bar_len = int(np.clip(vy * 80.0, -h * 0.35, h * 0.35))
    cv2.line(vis, (bar_x, bar_mid - 100), (bar_x, bar_mid + 100), (90, 90, 90), 4)
    cv2.line(vis, (bar_x, bar_mid), (bar_x, bar_mid + bar_len), (0, 220, 255) if vy >= 0 else (255, 120, 0), 8)

    hud = f"{mode_label} | {fps:.1f} FPS ({infer_ms:.1f}ms) | vy={vy:+.2f} | armed={armed} | strums={strums}"
    cv2.rectangle(vis, (0, 0), (w, 34), (16, 16, 20), -1)
    cv2.putText(vis, hud, (10, 24), cv2.FONT_HERSHEY_SIMPLEX, 0.55, (240, 240, 240), 1)

    if time.monotonic() < flash_until:
        cv2.putText(
            vis,
            f"STRUM {last_dir.upper()}!",
            (w // 2 - 120, 80),
            cv2.FONT_HERSHEY_SIMPLEX,
            1.2,
            (0, 255, 255),
            3,
        )
    return vis


def main() -> int:
    ap = argparse.ArgumentParser(description="Real-time YOLO fist detector for airguitar-cam-strum")
    ap.add_argument("--source", choices=["webcam", "mosaico", "auto"], default="webcam")
    ap.add_argument("--camera-id", type=int, default=0)
    ap.add_argument(
        "--mosaico-url",
        default="http://127.0.0.1:6443/api/v1/nodes/esp32-d1177a/proxy/camera/snapshot?quality=60",
    )
    ap.add_argument("--no-fallback", action="store_true", help="Do not fall back to webcam if Mosaico fails")
    ap.add_argument("--flip", action="store_true", help="Horizontally mirror input frames")
    ap.add_argument("--weights", default=None, help="Path to fine-tuned YOLO .pt or .onnx weights")
    ap.add_argument("--backend", choices=["auto", "ultralytics", "onnx"], default="auto")
    ap.add_argument("--device", default="auto", help="auto|mps|cpu|cuda:0")
    ap.add_argument("--hand", choices=["right", "left"], default="right", help="Hand for pose fallback")
    ap.add_argument("--imgsz", type=int, default=320)
    ap.add_argument("--conf", type=float, default=0.35)
    ap.add_argument("--pod-url", default="http://127.0.0.1:17001", help="Base URL of node serving airguitar-cam-strum")
    ap.add_argument("--pod-host", default="airguitar-cam-strum", help="Host header for pod routing")
    ap.add_argument("--pod-header", default="default/airguitar-cam-strum", help="X-Kube32-Pod header value")
    ap.add_argument("--zone-y", type=float, default=None, help="Sync strum zone_y to pod on start")
    ap.add_argument("--hyst-y", type=float, default=None, help="Sync hyst_y to pod on start")
    ap.add_argument("--min-vy", type=float, default=None, help="Sync min_vy to pod on start")
    ap.add_argument("--debounce-ms", type=int, default=None, help="Sync debounce_ms to pod on start")
    ap.add_argument("--up-strum", type=int, choices=[0, 1], default=None, help="Sync up_strum (0/1)")
    ap.add_argument("--show", action="store_true", help="Show OpenCV live HUD overlay window")
    ap.add_argument("--dry-run", action="store_true", help="Run inference without POSTing to pod")
    ap.add_argument("--max-frames", type=int, default=0, help="Stop after N frames (0 = run forever)")
    args = ap.parse_args()

    weights_path, mode = resolve_weights(args.weights)
    device = pick_device(args.device)

    use_onnx = args.backend == "onnx" or (args.backend == "auto" and weights_path.endswith(".onnx"))
    if use_onnx:
        detector = OnnxFistDetector(weights_path, imgsz=args.imgsz, conf=args.conf)
        mode_label = f"ONNX:{Path(weights_path).name}"
    else:
        detector = UltralyticsFistDetector(
            weights_path, mode=mode, device=device, imgsz=args.imgsz, conf=args.conf, hand=args.hand
        )
        mode_label = f"YOLO-{mode}:{Path(weights_path).name} ({device})"

    src = FrameSource(
        source=args.source,
        camera_id=args.camera_id,
        mosaico_url=args.mosaico_url,
        flip=args.flip,
        fallback_webcam=not args.no_fallback,
    )

    pod_sess = requests.Session()
    pod_headers = {
        "Host": args.pod_host,
        "X-Kube32-Pod": args.pod_header,
        "Content-Type": "application/json",
    }
    base_url = args.pod_url.rstrip("/")

    zone_y = 0.55
    hyst_y = 0.07

    if not args.dry_run:
        cfg_patch = {}
        if args.zone_y is not None:
            cfg_patch["zone_y"] = args.zone_y
        if args.hyst_y is not None:
            cfg_patch["hyst_y"] = args.hyst_y
        if args.min_vy is not None:
            cfg_patch["min_vy"] = args.min_vy
        if args.debounce_ms is not None:
            cfg_patch["debounce_ms"] = args.debounce_ms
        if args.up_strum is not None:
            cfg_patch["up_strum"] = args.up_strum
        try:
            if cfg_patch:
                r = pod_sess.post(f"{base_url}/config", json=cfg_patch, headers=pod_headers, timeout=2.0)
                if r.ok:
                    c = r.json().get("config", {})
                    zone_y = float(c.get("zone_y", zone_y))
                    hyst_y = float(c.get("hyst_y", hyst_y))
            else:
                r = pod_sess.get(f"{base_url}/status", headers=pod_headers, timeout=2.0)
                if r.ok:
                    c = r.json().get("config", {})
                    zone_y = float(c.get("zone_y", zone_y))
                    hyst_y = float(c.get("hyst_y", hyst_y))
        except Exception as e:
            print(f"[cam-strum] warning: could not query pod at {base_url}: {e}", file=sys.stderr, flush=True)

    print(
        f"[cam-strum] started source={src.active_source} detector={mode_label} "
        f"pod={base_url} host={args.pod_host} zone_y={zone_y:.2f} hyst_y={hyst_y:.2f}",
        flush=True,
    )

    frame_count = 0
    det_hits = 0
    strums_triggered = 0
    infer_ms_sum = 0.0
    post_ms_sum = 0.0
    t_start = time.monotonic()
    fps_ema = 0.0
    prev_loop_t = t_start
    flash_until = 0.0
    last_dir = "down"

    try:
        while True:
            frame = src.read()
            if frame is None:
                time.sleep(0.02)
                continue

            now_s = time.monotonic()
            dt = max(1e-4, now_s - prev_loop_t)
            prev_loop_t = now_s
            fps_ema = (1.0 / dt) if fps_ema == 0.0 else (0.9 * fps_ema + 0.1 * (1.0 / dt))

            t_inf0 = time.monotonic()
            det = detector.detect(frame)
            infer_ms = (time.monotonic() - t_inf0) * 1000.0
            infer_ms_sum += infer_ms

            t_ms = int(now_s * 1000.0)
            pod_resp = None
            if det is not None:
                det_hits += 1
                cx, cy, bw, bh, conf = det
                payload = {
                    "cx": round(cx, 4),
                    "cy": round(cy, 4),
                    "w": round(bw, 4),
                    "h": round(bh, 4),
                    "conf": round(conf, 4),
                    "t_ms": t_ms,
                    "present": 1,
                }
            else:
                payload = {"present": 0, "t_ms": t_ms}

            if not args.dry_run:
                t_p0 = time.monotonic()
                try:
                    resp = pod_sess.post(
                        f"{base_url}/detect",
                        json=payload,
                        headers=pod_headers,
                        timeout=1.0,
                    )
                    post_ms_sum += (time.monotonic() - t_p0) * 1000.0
                    if resp.ok:
                        pod_resp = resp.json()
                        if pod_resp.get("strum_fired"):
                            strums_triggered += 1
                            last_dir = str(pod_resp.get("dir", "down"))
                            flash_until = time.monotonic() + 0.25
                            print(
                                f"[cam-strum] STRUM {last_dir.upper()} seq={pod_resp.get('seq')} "
                                f"cy={pod_resp.get('cy_filt')} vy={pod_resp.get('vy')} "
                                f"emit_rc={pod_resp.get('emit_rc')}",
                                flush=True,
                            )
                except Exception as e:
                    if frame_count % 30 == 0:
                        print(f"[cam-strum] POST /detect error: {e}", file=sys.stderr, flush=True)

            frame_count += 1
            if args.show:
                vis = draw_overlay(
                    frame, det, pod_resp, zone_y, hyst_y, fps_ema, infer_ms, mode_label, flash_until, last_dir
                )
                cv2.imshow("airguitar-cam-strum (YOLO fist tracker)", vis)
                key = cv2.waitKey(1) & 0xFF
                if key == ord("q") or key == 27:
                    break
                elif key == ord("r") and not args.dry_run:
                    try:
                        pod_sess.post(f"{base_url}/reset", headers=pod_headers, timeout=1.0)
                    except Exception:
                        pass

            if args.max_frames > 0 and frame_count >= args.max_frames:
                break
    except KeyboardInterrupt:
        pass
    finally:
        src.close()
        pod_sess.close()
        if args.show:
            cv2.destroyAllWindows()

    elapsed = max(1e-6, time.monotonic() - t_start)
    avg_inf = infer_ms_sum / max(1, frame_count)
    avg_post = post_ms_sum / max(1, frame_count) if not args.dry_run else 0.0
    print(
        f"[cam-strum] summary frames={frame_count} hits={det_hits} strums={strums_triggered} "
        f"fps={frame_count / elapsed:.1f} avg_infer_ms={avg_inf:.1f} avg_post_ms={avg_post:.2f}",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
