#!/usr/bin/env python3
"""Fine-tune YOLO11n / YOLOv8n on the player's right fist (Apple Silicon MPS accelerated).

Reads `ml/fist-yolo/dataset/dataset.yaml` (created by `capture_dataset.py`),
fine-tunes a single-class (`0: fist`) YOLO detector in ~1-2 minutes on MPS,
writes `ml/fist-yolo/runs/fist/weights/best.pt`, and exports `best.onnx`
(verified with ONNX Runtime). `detector.py` auto-loads `best.pt` on its next run.

Usage:
    python train_fist_yolo.py
    python train_fist_yolo.py --base yolov8n.pt --epochs 30 --imgsz 320
"""
from __future__ import annotations

import argparse
import shutil
import sys
from pathlib import Path

import cv2
import numpy as np

from detector import pick_device

SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_DATA = SCRIPT_DIR / "dataset" / "dataset.yaml"
DEFAULT_RUNS = SCRIPT_DIR / "runs"


def create_smoke_dataset(dataset_dir: Path, n_train: int = 24, n_val: int = 8) -> Path:
    """Create a tiny synthetic fist-blob dataset purely to smoke-test the training + ONNX export pipeline."""
    if dataset_dir.exists():
        shutil.rmtree(dataset_dir)
    rng = np.random.default_rng(7)
    for split, count in (("train", n_train), ("val", n_val)):
        (dataset_dir / "images" / split).mkdir(parents=True, exist_ok=True)
        (dataset_dir / "labels" / split).mkdir(parents=True, exist_ok=True)
        for i in range(count):
            img = rng.integers(25, 85, size=(320, 320, 3), dtype=np.uint8)
            cx = float(rng.uniform(0.25, 0.75))
            cy = float(rng.uniform(0.20, 0.80))
            bw = float(rng.uniform(0.16, 0.28))
            bh = float(rng.uniform(0.16, 0.28))
            x1, y1 = int((cx - bw / 2) * 320), int((cy - bh / 2) * 320)
            x2, y2 = int((cx + bw / 2) * 320), int((cy + bh / 2) * 320)
            # Draw a skin-toned fist silhouette with knuckle shading
            cv2.ellipse(img, (int(cx * 320), int(cy * 320)), (max(10, (x2 - x1) // 2), max(10, (y2 - y1) // 2)), 0, 0, 360, (140, 175, 225), -1)
            cv2.rectangle(img, (x1 + 4, y1 + 4), (x2 - 4, (y1 + y2) // 2), (125, 160, 210), -1)
            cv2.imwrite(str(dataset_dir / "images" / split / f"syn_{i:04d}.jpg"), img)
            (dataset_dir / "labels" / split / f"syn_{i:04d}.txt").write_text(
                f"0 {cx:.6f} {cy:.6f} {bw:.6f} {bh:.6f}\n", encoding="utf-8"
            )
    yaml_path = dataset_dir / "dataset.yaml"
    yaml_path.write_text(
        f"path: {dataset_dir.resolve()}\ntrain: images/train\nval: images/val\nnc: 1\nnames:\n  0: fist\n",
        encoding="utf-8",
    )
    return yaml_path


def main() -> int:
    ap = argparse.ArgumentParser(description="Fine-tune YOLO11n/YOLOv8n for right-fist strumming")
    ap.add_argument("--data", default=str(DEFAULT_DATA), help="Path to dataset.yaml")
    ap.add_argument("--base", default="yolo11n.pt", help="Pretrained base weights (yolo11n.pt or yolov8n.pt)")
    ap.add_argument("--epochs", type=int, default=25)
    ap.add_argument("--imgsz", type=int, default=320)
    ap.add_argument("--batch", type=int, default=16)
    ap.add_argument("--device", default="auto", help="auto|mps|cpu|cuda:0")
    ap.add_argument("--project", default=str(DEFAULT_RUNS))
    ap.add_argument("--name", default="fist")
    ap.add_argument("--no-onnx", action="store_true", help="Skip ONNX export")
    ap.add_argument(
        "--smoke-test",
        action="store_true",
        help="Run a quick 2-epoch synthetic pipeline verification into runs/smoke_test",
    )
    args = ap.parse_args()

    from ultralytics import YOLO

    if args.smoke_test:
        smoke_dir = SCRIPT_DIR / "dataset_smoke"
        data_path = create_smoke_dataset(smoke_dir)
        epochs = 2
        run_name = "smoke_test"
    else:
        data_path = Path(args.data)
        if not data_path.is_file():
            print(
                f"[train] error: dataset not found at {data_path}.\n"
                "Run `python capture_dataset.py --source webcam --count 150 --show` first.",
                file=sys.stderr,
            )
            return 2
        epochs = args.epochs
        run_name = args.name

    device = pick_device(args.device)
    print(
        f"[train] base={args.base} data={data_path} device={device} "
        f"epochs={epochs} imgsz={args.imgsz} batch={args.batch}",
        flush=True,
    )

    model = YOLO(args.base)
    model.train(
        data=str(data_path),
        epochs=epochs,
        imgsz=args.imgsz,
        batch=args.batch,
        device=device,
        project=args.project,
        name=run_name,
        exist_ok=True,
        pretrained=True,
        patience=10,
        workers=2,
        # Keep right-hand orientation consistent while adding lighting/scale/motion robustness
        fliplr=0.0,
        degrees=18.0,
        translate=0.15,
        scale=0.35,
        hsv_h=0.02,
        hsv_s=0.5,
        hsv_v=0.4,
        mosaic=0.8,
        verbose=True,
    )

    weights_dir = Path(args.project) / run_name / "weights"
    best_pt = weights_dir / "best.pt"
    if not best_pt.is_file():
        best_pt = weights_dir / "last.pt"
    print(f"[train] best weights: {best_pt}", flush=True)

    if not args.no_onnx and best_pt.is_file():
        export_model = YOLO(str(best_pt))
        onnx_out = export_model.export(format="onnx", imgsz=args.imgsz, simplify=False, opset=17)
        print(f"[train] exported ONNX: {onnx_out}", flush=True)
        try:
            import onnxruntime as ort

            sess = ort.InferenceSession(str(onnx_out), providers=["CPUExecutionProvider"])
            dummy = np.zeros((1, 3, args.imgsz, args.imgsz), dtype=np.float32)
            out = sess.run(None, {sess.get_inputs()[0].name: dummy})[0]
            print(f"[train] verified ONNX inference output shape={out.shape}", flush=True)
        except Exception as e:
            print(f"[train] warning: ONNX verification failed: {e}", file=sys.stderr)

    if args.smoke_test:
        shutil.rmtree(SCRIPT_DIR / "dataset_smoke", ignore_errors=True)
        shutil.rmtree(Path(args.project) / "smoke_test", ignore_errors=True)
        print("[train] smoke test cleaned up cleanly.", flush=True)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
