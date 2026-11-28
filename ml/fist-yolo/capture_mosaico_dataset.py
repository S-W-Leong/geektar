#!/usr/bin/env python3
"""One-command dataset capture from ESP-Mosaico's CameraBoard for on-device Tiny-YOLO fine-tuning.

Pulls live JPEGs from ESP-Mosaico (`--mosaico-url`), auto-labels the player's
right fist via `yolo11n-pose.pt` (Apple Silicon MPS), and writes a YOLO dataset
ready for `train_tiny_mosaico.py --data dataset_mosaico/dataset.yaml`.

Usage:
    python capture_mosaico_dataset.py --count 60 --show
    python train_tiny_mosaico.py --data dataset_mosaico/dataset.yaml
"""
from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent


def main() -> int:
    ap = argparse.ArgumentParser(description="Capture Mosaico CameraBoard fist dataset for on-device Tiny-YOLO")
    ap.add_argument("--count", type=int, default=60, help="Positive fist frames to capture")
    ap.add_argument("--negatives", type=int, default=15, help="Background no-fist frames")
    ap.add_argument(
        "--mosaico-url",
        default="http://127.0.0.1:6443/api/v1/nodes/esp32-d1177a/proxy/camera/snapshot?quality=60",
    )
    ap.add_argument("--out", default=str(SCRIPT_DIR / "dataset_mosaico"))
    ap.add_argument("--show", action="store_true")
    args = ap.parse_args()

    cmd = [
        sys.executable,
        str(SCRIPT_DIR / "capture_dataset.py"),
        "--source",
        "mosaico",
        "--mosaico-url",
        args.mosaico_url,
        "--count",
        str(args.count),
        "--negatives",
        str(args.negatives),
        "--interval-ms",
        "250",
        "--out",
        args.out,
    ]
    if args.show:
        cmd.append("--show")
    return subprocess.call(cmd)


if __name__ == "__main__":
    raise SystemExit(main())
