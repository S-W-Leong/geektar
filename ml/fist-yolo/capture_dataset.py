#!/usr/bin/env python3
"""One-command right-fist dataset capture & auto-labeling for YOLO fine-tuning.

Captures frames from the Mac webcam (`--source webcam`) or ESP-Mosaico's
left-slot CameraBoard (`--source mosaico`), auto-labels the player's right fist
using `yolo11n-pose.pt` (right elbow -> right wrist projection), and writes a
ready-to-train Ultralytics YOLO dataset (85% train / 15% val) to
`ml/fist-yolo/dataset/`.

Usage (interactive with preview):
    python capture_dataset.py --source webcam --count 150 --show

Usage (headless timed capture):
    python capture_dataset.py --source webcam --count 120 --interval-ms 120

Controls when `--show` is enabled:
    SPACE : pause / resume positive right-fist capture
    n     : save current frame as a negative (no-fist background) sample
    q/ESC : finish and write dataset.yaml
"""
from __future__ import annotations

import argparse
import random
import shutil
import sys
import time
from pathlib import Path

import cv2

from detector import DEFAULT_POSE_MODEL, FrameSource, UltralyticsFistDetector, pick_device

SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_DATASET_DIR = SCRIPT_DIR / "dataset"


def write_dataset_yaml(dataset_dir: Path) -> Path:
    yaml_path = dataset_dir / "dataset.yaml"
    yaml_text = (
        f"path: {dataset_dir.resolve()}\n"
        "train: images/train\n"
        "val: images/val\n"
        "nc: 1\n"
        "names:\n"
        "  0: fist\n"
    )
    yaml_path.write_text(yaml_text, encoding="utf-8")
    return yaml_path


def main() -> int:
    ap = argparse.ArgumentParser(description="Capture & auto-label right-fist dataset for YOLO fine-tuning")
    ap.add_argument("--source", choices=["webcam", "mosaico", "auto"], default="webcam")
    ap.add_argument("--camera-id", type=int, default=0)
    ap.add_argument(
        "--mosaico-url",
        default="http://127.0.0.1:6443/api/v1/nodes/esp32-d1177a/proxy/camera/snapshot?quality=75",
    )
    ap.add_argument("--flip", action="store_true")
    ap.add_argument("--hand", choices=["right", "left"], default="right")
    ap.add_argument("--out", default=str(DEFAULT_DATASET_DIR))
    ap.add_argument("--count", type=int, default=150, help="Number of positive fist frames to capture")
    ap.add_argument("--negatives", type=int, default=20, help="Target background/no-fist frames")
    ap.add_argument("--interval-ms", type=int, default=100, help="Min ms between saved frames")
    ap.add_argument("--val-split", type=float, default=0.15)
    ap.add_argument("--conf", type=float, default=0.40)
    ap.add_argument("--device", default="auto")
    ap.add_argument("--clear", action="store_true", help="Clear existing dataset directory before capture")
    ap.add_argument("--show", action="store_true", help="OpenCV live auto-label preview window")
    args = ap.parse_args()

    out_dir = Path(args.out)
    if args.clear and out_dir.exists():
        shutil.rmtree(out_dir)

    for split in ("train", "val"):
        (out_dir / "images" / split).mkdir(parents=True, exist_ok=True)
        (out_dir / "labels" / split).mkdir(parents=True, exist_ok=True)

    device = pick_device(args.device)
    labeler = UltralyticsFistDetector(
        DEFAULT_POSE_MODEL, mode="pose", device=device, imgsz=320, conf=args.conf, hand=args.hand
    )
    src = FrameSource(source=args.source, camera_id=args.camera_id, mosaico_url=args.mosaico_url, flip=args.flip)

    rng = random.Random(42)
    pos_saved = 0
    neg_saved = 0
    paused = False
    last_save_t = 0.0
    idx = int(time.time())

    print(
        f"[capture] source={src.active_source} device={device} target_pos={args.count} "
        f"target_neg={args.negatives} out={out_dir}",
        flush=True,
    )
    print("[capture] Hold your RIGHT FIST in view and strum up/down at varied distances & angles.", flush=True)

    def save_sample(frame, label_line: str) -> None:
        nonlocal idx
        split = "val" if rng.random() < args.val_split else "train"
        stem = f"fist_{idx:06d}"
        idx += 1
        cv2.imwrite(str(out_dir / "images" / split / f"{stem}.jpg"), frame, [cv2.IMWRITE_JPEG_QUALITY, 92])
        (out_dir / "labels" / split / f"{stem}.txt").write_text(label_line, encoding="utf-8")

    try:
        while pos_saved < args.count:
            frame = src.read()
            if frame is None:
                time.sleep(0.02)
                continue

            det = labeler.detect(frame)
            now = time.monotonic()

            if not paused and (now - last_save_t) * 1000.0 >= args.interval_ms:
                if det is not None:
                    cx, cy, bw, bh, _ = det
                    save_sample(frame, f"0 {cx:.6f} {cy:.6f} {bw:.6f} {bh:.6f}\n")
                    pos_saved += 1
                    last_save_t = now
                    if pos_saved % 15 == 0 or pos_saved == args.count:
                        print(f"[capture] positives={pos_saved}/{args.count} negatives={neg_saved}", flush=True)
                elif neg_saved < args.negatives:
                    save_sample(frame, "")
                    neg_saved += 1
                    last_save_t = now

            if args.show:
                vis = frame.copy()
                h, w = vis.shape[:2]
                if det is not None:
                    cx, cy, bw, bh, conf = det
                    x1, y1 = int((cx - bw / 2) * w), int((cy - bh / 2) * h)
                    x2, y2 = int((cx + bw / 2) * w), int((cy + bh / 2) * h)
                    cv2.rectangle(vis, (x1, y1), (x2, y2), (0, 255, 100), 2)
                    cv2.putText(vis, f"AUTO fist {conf:.2f}", (x1, max(20, y1 - 8)), cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 255, 100), 2)
                status = "PAUSED" if paused else "CAPTURING"
                cv2.rectangle(vis, (0, 0), (w, 34), (20, 20, 24), -1)
                cv2.putText(
                    vis,
                    f"{status} | pos {pos_saved}/{args.count} | neg {neg_saved}/{args.negatives} | SPACE=pause n=neg q=done",
                    (10, 24),
                    cv2.FONT_HERSHEY_SIMPLEX,
                    0.52,
                    (240, 240, 240),
                    1,
                )
                cv2.imshow("geektar fist dataset capture", vis)
                key = cv2.waitKey(1) & 0xFF
                if key == ord(" "):
                    paused = not paused
                elif key == ord("n"):
                    save_sample(frame, "")
                    neg_saved += 1
                elif key == ord("q") or key == 27:
                    break
    except KeyboardInterrupt:
        pass
    finally:
        src.close()
        if args.show:
            cv2.destroyAllWindows()

    yaml_path = write_dataset_yaml(out_dir)
    print(f"[capture] done! pos={pos_saved} neg={neg_saved} dataset={yaml_path}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
