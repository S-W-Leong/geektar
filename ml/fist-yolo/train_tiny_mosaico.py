#!/usr/bin/env python3
"""Train, quantize, and export Tiny-YOLO-Fist-Int8 for on-device ESP-Mosaico (k32_conv3x3_i8).

Architecture (5-layer HWC int8 CNN, ~20.8 KiB total weights, 0.79 MMACs):
  Input : 48x32x3 int8 YCbCr ([-127..+127], in_scale = 1/127)
  Layer1: Conv3x3(3  -> 12, s=2, p=1) + ReLU  -> 24x16x12
  Layer2: Conv3x3(12 -> 24, s=2, p=1) + ReLU  -> 12x8x24
  Layer3: Conv3x3(24 -> 32, s=2, p=1) + ReLU  -> 6x4x32
  Layer4: Conv3x3(32 -> 32, s=1, p=1) + ReLU  -> 6x4x32
  Layer5: Conv3x3(32 -> 5,  s=1, p=1)         -> 6x4x5 YOLO head [obj, tx, ty, tw, th]

Trains on Apple Silicon MPS using:
  - Real labeled YOLO datasets (e.g. from `capture_mosaico_dataset.py` or `capture_dataset.py`)
  - AND/OR high-realism synthetic right-fist training data composited onto real ESP-Mosaico
    CameraBoard + Mac webcam backgrounds with JPEG Q=15 DC-block simulation, multi-tone skin,
    forearms, shadows, motion blur, and hard distractors (faces/wooden shapes/background clutter).

Exports:
  1. `pods/cam-strum/fist_yolo_weights.h` — C header compiled directly into airguitar-cam-strum.wasm
  2. `ml/fist-yolo/runs/tiny_mosaico/fist_yolo_mosaico.bin` — Binary blob for `k32_blob_open`
  3. `ml/fist-yolo/runs/tiny_mosaico/parity_fixture.json` — Exact int8 input/output reference vector
     for bit-accurate C host unit-testing against `k32_conv3x3_i8`.
"""
from __future__ import annotations

import argparse
import json
import math
import struct
import sys
import time
from pathlib import Path
from typing import List, Optional, Tuple

import cv2
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
DEFAULT_HEADER_OUT = REPO_ROOT / "pods" / "cam-strum" / "fist_yolo_weights.h"
DEFAULT_RUN_DIR = SCRIPT_DIR / "runs" / "tiny_mosaico"

IN_W = 48
IN_H = 32
GRID_W = 6
GRID_H = 4
WEIGHTS_MAGIC = 0x31594647  # "GFY1"
CHANNELS = [(3, 12, 2), (12, 24, 2), (24, 24, 2), (24, 24, 1), (24, 5, 1)]


def pick_device(req: str = "auto") -> torch.device:
    if req != "auto":
        return torch.device(req)
    if torch.backends.mps.is_available():
        return torch.device("mps")
    if torch.cuda.is_available():
        return torch.device("cuda")
    return torch.device("cpu")


def bgr_to_ycbcr48x32(bgr: np.ndarray, jpeg_q: int = 0) -> np.ndarray:
    """Match Mosaico's JPEG DC-only 48x32 YCbCr domain (channels [Y, Cb, Cr], uint8)."""
    img = bgr
    if jpeg_q > 0:
        ok, enc = cv2.imencode(".jpg", img, [int(cv2.IMWRITE_JPEG_QUALITY), jpeg_q])
        if ok:
            dec = cv2.imdecode(enc, cv2.IMREAD_COLOR)
            if dec is not None:
                img = dec
    small = cv2.resize(img, (IN_W, IN_H), interpolation=cv2.INTER_AREA)
    ycrcb = cv2.cvtColor(small, cv2.COLOR_BGR2YCrCb)
    # Swap Cr/Cb -> [Y, Cb, Cr] to match JPEG component order
    ycbcr = ycrcb[:, :, [0, 2, 1]]
    return ycbcr


def ycbcr_u8_to_i8(ycbcr: np.ndarray) -> np.ndarray:
    return np.clip(ycbcr.astype(np.int32) - 128, -127, 127).astype(np.int8)


def load_backgrounds(bg_dir: Optional[Path]) -> List[np.ndarray]:
    bgs: List[np.ndarray] = []
    if bg_dir and bg_dir.is_dir():
        for p in sorted(bg_dir.glob("*.jpg")) + sorted(bg_dir.glob("*.png")):
            im = cv2.imread(str(p))
            if im is not None:
                bgs.append(cv2.resize(im, (320, 240), interpolation=cv2.INTER_AREA))
    return bgs


def synthesize_fist_sample(
    rng: np.random.Generator,
    backgrounds: List[np.ndarray],
    positive: bool,
) -> Tuple[np.ndarray, Optional[Tuple[float, float, float, float]]]:
    """Render a realistic closed fist (or hard negative) over real/procedural indoor backgrounds."""
    H, W = 240, 320
    if backgrounds and rng.random() < 0.72:
        bg = backgrounds[int(rng.integers(0, len(backgrounds)))].copy()
        # Random crop/flip/brightness shift on real Mosaico background
        if rng.random() < 0.5:
            bg = cv2.flip(bg, 1)
        alpha = float(rng.uniform(0.65, 1.35))
        beta = float(rng.uniform(-25.0, 25.0))
        bg = np.clip(bg.astype(np.float32) * alpha + beta, 0, 255).astype(np.uint8)
    else:
        # Procedural indoor desk / room gradient + texture
        c0 = rng.integers(25, 185, size=3).astype(np.float32)
        c1 = rng.integers(25, 185, size=3).astype(np.float32)
        t = np.linspace(0, 1, H, dtype=np.float32)[:, None, None]
        bg = (c0 * (1 - t) + c1 * t).repeat(W, axis=1)
        noise = rng.normal(0, rng.uniform(3, 14), size=(H, W, 3))
        bg = np.clip(bg + noise, 0, 255).astype(np.uint8)
        # Random indoor furniture rectangles
        for _ in range(int(rng.integers(1, 5))):
            rx1, ry1 = int(rng.integers(0, W - 40)), int(rng.integers(0, H - 40))
            rx2 = min(W, rx1 + int(rng.integers(30, 160)))
            ry2 = min(H, ry1 + int(rng.integers(25, 120)))
            col = tuple(int(x) for x in rng.integers(20, 210, size=3))
            cv2.rectangle(bg, (rx1, ry1), (rx2, ry2), col, -1)

    if not positive:
        # Hard negatives: non-fist clutter, dark objects, or distant skin-colored stripes
        if rng.random() < 0.45:
            for _ in range(int(rng.integers(1, 4))):
                cx_n, cy_n = int(rng.integers(30, W - 30)), int(rng.integers(30, H - 30))
                col = tuple(int(x) for x in rng.integers(20, 220, size=3))
                cv2.rectangle(bg, (cx_n - 25, cy_n - 15), (cx_n + 25, cy_n + 15), col, -1)
        return bg, None

    # Diverse realistic skin tones in BGR (Fitzpatrick I-VI under warm/cool lighting)
    skin_palettes = [
        (165, 195, 238),
        (140, 178, 226),
        (118, 158, 212),
        (95, 136, 192),
        (74, 112, 165),
        (52, 82, 128),
    ]
    base = np.array(skin_palettes[int(rng.integers(0, len(skin_palettes)))], dtype=np.float32)
    base *= rng.uniform(0.75, 1.18, size=3)
    # Add subtle lighting tint
    base[0] *= rng.uniform(0.88, 1.12)
    base[2] *= rng.uniform(0.90, 1.12)
    skin = tuple(int(x) for x in np.clip(base, 25, 248))
    shade = tuple(int(x) for x in np.clip(base * 0.72, 15, 220))
    hi = tuple(int(x) for x in np.clip(base * 1.14, 35, 255))

    cx = float(rng.uniform(0.16, 0.84))
    cy = float(rng.uniform(0.14, 0.86))
    bw = float(rng.uniform(0.14, 0.34))
    bh = float(bw * rng.uniform(0.85, 1.35) * (W / H))
    bh = float(np.clip(bh, 0.16, 0.48))

    px, py = int(cx * W), int(cy * H)
    rx, ry = max(14, int(bw * W * 0.5)), max(14, int(bh * H * 0.5))

    # Draw forearm/sleeve extending toward bottom-right or right edge (natural right-hand strumming)
    angle = float(rng.uniform(-35.0, 35.0))
    arm_dx = int(math.cos(math.radians(angle)) * (rx * 2.4))
    arm_dy = int(math.sin(math.radians(angle)) * (ry * 2.0) + ry * 0.6)
    sleeve = rng.random() < 0.65
    arm_col = tuple(int(x) for x in rng.integers(20, 140, size=3)) if sleeve else shade
    cv2.line(bg, (px, py + ry // 4), (px + arm_dx, py + arm_dy), arm_col, max(12, int(ry * 1.15)))

    # Soft cast shadow behind fist
    cv2.ellipse(bg, (px + 5, py + 6), (rx, ry), angle * 0.3, 0, 360, (25, 25, 25), -1)

    # Main closed-fist palm/knuckle mass
    cv2.ellipse(bg, (px, py), (rx, ry), angle * 0.3, 0, 360, skin, -1)

    # 4 curled finger segments + knuckle shading ridges
    for k in range(4):
        fx = px - rx + int((k + 0.5) * (2 * rx) / 4.0)
        fy = py - int(ry * 0.18)
        frx = max(4, rx // 4)
        fry = max(6, int(ry * 0.55))
        cv2.ellipse(bg, (fx, fy), (frx, fry), 0, 0, 360, hi if k in (1, 2) else skin, -1)
        cv2.line(bg, (fx - frx, fy - fry // 2), (fx - frx, fy + fry // 2), shade, 2)

    # Tucked thumb across lower front of fist
    cv2.ellipse(bg, (px - int(rx * 0.25), py + int(ry * 0.42)), (int(rx * 0.58), max(5, int(ry * 0.28))), -12, 0, 360, hi, -1)
    cv2.ellipse(bg, (px - int(rx * 0.25), py + int(ry * 0.42)), (int(rx * 0.58), max(5, int(ry * 0.28))), -12, 0, 360, shade, 2)

    # Motion blur during fast strum strokes
    if rng.random() < 0.45:
        klen = int(rng.choice([3, 5, 7, 9]))
        ker = np.zeros((klen, klen), dtype=np.float32)
        ker[:, klen // 2] = 1.0 / klen
        bg = cv2.filter2D(bg, -1, ker)

    return bg, (cx, cy, bw, bh)


def load_real_yolo_dataset(
    dataset_yaml: Optional[Path],
) -> Tuple[List[Tuple[np.ndarray, Optional[Tuple[float, float, float, float]]]], List[Tuple[np.ndarray, Optional[Tuple[float, float, float, float]]]]]:
    if not dataset_yaml or not dataset_yaml.is_file():
        return [], []
    root = dataset_yaml.parent
    out = {"train": [], "val": []}
    for split in ("train", "val"):
        img_dir = root / "images" / split
        lbl_dir = root / "labels" / split
        if not img_dir.is_dir():
            continue
        for img_p in sorted(img_dir.glob("*.jpg")) + sorted(img_dir.glob("*.png")):
            im = cv2.imread(str(img_p))
            if im is None:
                continue
            lbl_p = lbl_dir / f"{img_p.stem}.txt"
            box = None
            if lbl_p.is_file():
                lines = [ln.strip() for ln in lbl_p.read_text().splitlines() if ln.strip()]
                if lines:
                    parts = lines[0].split()
                    if len(parts) >= 5:
                        box = (float(parts[1]), float(parts[2]), float(parts[3]), float(parts[4]))
            out[split].append((im, box))
    return out["train"], out["val"]


def build_tensor_dataset(
    samples: List[Tuple[np.ndarray, Optional[Tuple[float, float, float, float]]]],
    jpeg_q: int = 15,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Convert raw BGR images + optional bbox -> (X [N,3,32,48] float [-1,1], Y [N,5,4,6] target)."""
    xs = []
    ys = []
    for img, box in samples:
        ycbcr = bgr_to_ycbcr48x32(img, jpeg_q=jpeg_q)
        i8 = ycbcr_u8_to_i8(ycbcr)
        x = i8.astype(np.float32) / 127.0  # HWC
        x = np.transpose(x, (2, 0, 1))     # CHW
        target = np.zeros((5, GRID_H, GRID_W), dtype=np.float32)
        if box is not None:
            cx, cy, bw, bh = box
            gx_f = np.clip(cx * GRID_W, 0.0, GRID_W - 1e-4)
            gy_f = np.clip(cy * GRID_H, 0.0, GRID_H - 1e-4)
            gx, gy = int(gx_f), int(gy_f)
            target[0, gy, gx] = 1.0
            target[1, gy, gx] = float(gx_f - gx)
            target[2, gy, gx] = float(gy_f - gy)
            target[3, gy, gx] = float(np.clip(bw, 0.04, 0.96))
            target[4, gy, gx] = float(np.clip(bh, 0.04, 0.96))
        xs.append(x)
        ys.append(target)
    return torch.from_numpy(np.stack(xs)), torch.from_numpy(np.stack(ys))


class TinyYoloFist(nn.Module):
    """5-layer 3x3 CNN matching kube32 k32_conv3x3_i8 exactly."""

    def __init__(self):
        super().__init__()
        self.c1 = nn.Conv2d(3, 12, 3, stride=2, padding=1, bias=False)
        self.b1 = nn.BatchNorm2d(12)
        self.c2 = nn.Conv2d(12, 24, 3, stride=2, padding=1, bias=False)
        self.b2 = nn.BatchNorm2d(24)
        self.c3 = nn.Conv2d(24, 24, 3, stride=2, padding=1, bias=False)
        self.b3 = nn.BatchNorm2d(24)
        self.c4 = nn.Conv2d(24, 24, 3, stride=1, padding=1, bias=False)
        self.b4 = nn.BatchNorm2d(24)
        self.c5 = nn.Conv2d(24, 5, 3, stride=1, padding=1, bias=True)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        x = F.relu(self.b1(self.c1(x)))
        x = F.relu(self.b2(self.c2(x)))
        x = F.relu(self.b3(self.c3(x)))
        x = F.relu(self.b4(self.c4(x)))
        return self.c5(x)


def yolo_loss(pred: torch.Tensor, target: torch.Tensor) -> torch.Tensor:
    obj_t = target[:, 0]
    obj_p = pred[:, 0]
    # Upweight positive cell (1 of 24 cells)
    pos_weight = torch.tensor(6.0, device=pred.device)
    loss_obj = F.binary_cross_entropy_with_logits(obj_p, obj_t, pos_weight=pos_weight)

    mask = obj_t > 0.5
    if mask.any():
        tx_p = torch.sigmoid(pred[:, 1])[mask]
        ty_p = torch.sigmoid(pred[:, 2])[mask]
        tw_p = torch.sigmoid(pred[:, 3])[mask]
        th_p = torch.sigmoid(pred[:, 4])[mask]
        loss_box = (
            F.smooth_l1_loss(tx_p, target[:, 1][mask])
            + F.smooth_l1_loss(ty_p, target[:, 2][mask])
            + F.smooth_l1_loss(tw_p, target[:, 3][mask])
            + F.smooth_l1_loss(th_p, target[:, 4][mask])
        )
    else:
        loss_box = pred.sum() * 0.0
    return loss_obj + 4.0 * loss_box


def fuse_conv_bn(conv: nn.Conv2d, bn: Optional[nn.BatchNorm2d]) -> Tuple[np.ndarray, np.ndarray]:
    w = conv.weight.detach().cpu().numpy().astype(np.float32)  # (cout, cin, 3, 3)
    b = (
        conv.bias.detach().cpu().numpy().astype(np.float32)
        if conv.bias is not None
        else np.zeros(w.shape[0], dtype=np.float32)
    )
    if bn is None:
        return w, b
    gamma = bn.weight.detach().cpu().numpy().astype(np.float32)
    beta = bn.bias.detach().cpu().numpy().astype(np.float32)
    mean = bn.running_mean.detach().cpu().numpy().astype(np.float32)
    var = bn.running_var.detach().cpu().numpy().astype(np.float32)
    inv_std = gamma / np.sqrt(var + bn.eps)
    w_f = w * inv_std[:, None, None, None]
    b_f = (b - mean) * inv_std + beta
    return w_f, b_f


def quantize_layers(model: TinyYoloFist) -> List[dict]:
    """Export fused layers in exact k32_conv3x3_i8 layout: W(cout, 3, 3, cin) int8 + scale + bias."""
    pairs = [
        (model.c1, model.b1, 2),
        (model.c2, model.b2, 2),
        (model.c3, model.b3, 2),
        (model.c4, model.b4, 1),
        (model.c5, None, 1),
    ]
    layers = []
    for idx, (conv, bn, stride) in enumerate(pairs):
        w_f, b_f = fuse_conv_bn(conv, bn)  # (cout, cin, 3, 3)
        # Permute to k32_conv3x3_i8 order: (cout, ky, kx, cin)
        w_kykxc = np.transpose(w_f, (0, 2, 3, 1)).copy()
        cout = w_kykxc.shape[0]
        cin = w_kykxc.shape[3]
        w_q = np.zeros_like(w_kykxc, dtype=np.int8)
        w_scale = np.zeros(cout, dtype=np.float32)
        for o in range(cout):
            m = float(np.max(np.abs(w_kykxc[o])))
            sc = m / 127.0 if m > 1e-8 else 1.0
            w_scale[o] = sc
            q = np.rint(w_kykxc[o] / sc)
            w_q[o] = np.clip(q, -127, 127).astype(np.int8)
        layers.append(
            {
                "name": f"l{idx + 1}",
                "cin": cin,
                "cout": cout,
                "stride": stride,
                "w_q": w_q.reshape(-1),
                "w_scale": w_scale,
                "bias": b_f.astype(np.float32),
            }
        )
    return layers


def ref_conv3x3_i8(
    in_hwc: np.ndarray, in_scale: float, layer: dict
) -> np.ndarray:
    """Bit-accurate Python/NumPy mirror of kube32 pod_linalg.cpp k32_conv3x3_i8."""
    h, w, cin = in_hwc.shape
    cout = layer["cout"]
    stride = layer["stride"]
    ho = (h + stride - 1) // stride
    wo = (w + stride - 1) // stride
    w_mat = layer["w_q"].reshape(cout, 9 * cin).astype(np.int32)
    w_scale = layer["w_scale"].astype(np.float32)
    bias = layer["bias"].astype(np.float32)
    padded = np.pad(in_hwc, ((1, 1), (1, 1), (0, 0)), mode="constant", constant_values=0)
    out = np.zeros((ho, wo, cout), dtype=np.float32)
    for y in range(ho):
        for x in range(wo):
            iy0 = stride * y
            ix0 = stride * x
            patch = padded[iy0 : iy0 + 3, ix0 : ix0 + 3, :].reshape(-1).astype(np.int32)
            acc = (w_mat @ patch).astype(np.float32)
            out[y, x, :] = acc * (w_scale * np.float32(in_scale)) + bias
    return out


def ref_infer_int8(x_i8_hwc: np.ndarray, layers: List[dict]) -> np.ndarray:
    """Exact int8 quantized forward pass matching C Wasm tiny_yolo.h."""
    cur_q = x_i8_hwc
    cur_scale = np.float32(1.0 / 127.0)
    for idx, layer in enumerate(layers):
        out_f = ref_conv3x3_i8(cur_q, float(cur_scale), layer)
        if idx < len(layers) - 1:
            out_f = np.maximum(out_f, 0.0).astype(np.float32)
            mx = float(np.max(np.abs(out_f)))
            if mx > 1e-8:
                cur_scale = np.float32(mx / 127.0)
                cur_q = np.clip(np.rint(out_f * np.float32(127.0 / mx)), -127, 127).astype(np.int8)
            else:
                cur_scale = np.float32(0.0)
                cur_q = np.zeros_like(out_f, dtype=np.int8)
        else:
            return out_f
    raise RuntimeError("unreachable")


def decode_grid(grid_hwc: np.ndarray) -> Tuple[float, float, float, float, float]:
    """Decode 4x6x5 YOLO output -> best (cx, cy, w, h, conf)."""
    obj = grid_hwc[:, :, 0]
    flat_idx = int(np.argmax(obj))
    gy, gx = divmod(flat_idx, GRID_W)
    v = grid_hwc[gy, gx]
    sig = lambda z: float(1.0 / (1.0 + math.exp(-max(-20.0, min(20.0, float(z))))))
    conf = sig(v[0])
    cx = (gx + sig(v[1])) / GRID_W
    cy = (gy + sig(v[2])) / GRID_H
    bw = sig(v[3])
    bh = sig(v[4])
    return cx, cy, bw, bh, conf


def box_iou(a: Tuple[float, float, float, float], b: Tuple[float, float, float, float]) -> float:
    ax1, ay1, ax2, ay2 = a[0] - a[2] / 2, a[1] - a[3] / 2, a[0] + a[2] / 2, a[1] + a[3] / 2
    bx1, by1, bx2, by2 = b[0] - b[2] / 2, b[1] - b[3] / 2, b[0] + b[2] / 2, b[1] + b[3] / 2
    ix1, iy1 = max(ax1, bx1), max(ay1, by1)
    ix2, iy2 = min(ax2, bx2), min(ay2, by2)
    inter = max(0.0, ix2 - ix1) * max(0.0, iy2 - iy1)
    ua = max(1e-6, (ax2 - ax1) * (ay2 - ay1) + (bx2 - bx1) * (by2 - by1) - inter)
    return inter / ua


def pack_weights_binary(layers: List[dict]) -> bytes:
    """Pack header + 5 layers into flat little-endian binary matching tiny_yolo.h."""
    buf = bytearray()
    # Header: magic(u32), version(u32), in_w(u16), in_h(u16), grid_w(u16), grid_h(u16)
    buf += struct.pack("<IIHHHH", WEIGHTS_MAGIC, 1, IN_W, IN_H, GRID_W, GRID_H)
    for lyr in layers:
        buf += lyr["w_q"].astype(np.int8).tobytes()
        buf += lyr["w_scale"].astype("<f4").tobytes()
        buf += lyr["bias"].astype("<f4").tobytes()
    return bytes(buf)


def write_c_header(blob: bytes, header_path: Path) -> None:
    lines = [
        "/* Auto-generated by ml/fist-yolo/train_tiny_mosaico.py — DO NOT EDIT BY HAND. */",
        "#ifndef GEEKTAR_FIST_YOLO_WEIGHTS_H",
        "#define GEEKTAR_FIST_YOLO_WEIGHTS_H",
        "",
        "#include <stdint.h>",
        "",
        f"#define FIST_YOLO_WEIGHTS_BYTES {len(blob)}u",
        "",
        "static const uint8_t FIST_YOLO_EMBEDDED_WEIGHTS[FIST_YOLO_WEIGHTS_BYTES] = {",
    ]
    for i in range(0, len(blob), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in blob[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    lines.append("#endif /* GEEKTAR_FIST_YOLO_WEIGHTS_H */")
    header_path.parent.mkdir(parents=True, exist_ok=True)
    header_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description="Train & export Tiny-YOLO-Fist-Int8 for ESP-Mosaico")
    ap.add_argument("--data", default=None, help="Optional real YOLO dataset.yaml to include/fine-tune on")
    ap.add_argument("--bg-dir", default="/tmp/mosaico_bg", help="Directory of real Mosaico background JPEGs")
    ap.add_argument("--syn-train", type=int, default=1600, help="Synthetic training images")
    ap.add_argument("--syn-val", type=int, default=240, help="Synthetic validation images")
    ap.add_argument("--epochs", type=int, default=28)
    ap.add_argument("--batch", type=int, default=64)
    ap.add_argument("--lr", type=float, default=2.5e-3)
    ap.add_argument("--device", default="auto")
    ap.add_argument("--header-out", default=str(DEFAULT_HEADER_OUT))
    ap.add_argument("--run-dir", default=str(DEFAULT_RUN_DIR))
    args = ap.parse_args()

    t0 = time.monotonic()
    device = pick_device(args.device)
    rng = np.random.default_rng(2026)

    bgs = load_backgrounds(Path(args.bg_dir) if args.bg_dir else None)
    real_tr, real_va = load_real_yolo_dataset(Path(args.data) if args.data else None)
    print(
        f"[tiny-mosaico] device={device} real_bgs={len(bgs)} real_train={len(real_tr)} "
        f"real_val={len(real_va)} syn_train={args.syn_train} syn_val={args.syn_val}",
        flush=True,
    )

    train_samples: List[Tuple[np.ndarray, Optional[Tuple[float, float, float, float]]]] = []
    val_samples: List[Tuple[np.ndarray, Optional[Tuple[float, float, float, float]]]] = []

    # Oversample real captured frames if provided so the model specializes strongly to user's fist
    if real_tr:
        train_samples.extend(real_tr * 4)
    if real_va:
        val_samples.extend(real_va)

    for i in range(args.syn_train):
        train_samples.append(synthesize_fist_sample(rng, bgs, positive=(i % 4 != 0)))
    for i in range(args.syn_val):
        val_samples.append(synthesize_fist_sample(rng, bgs, positive=(i % 4 != 0)))

    X_tr, Y_tr = build_tensor_dataset(train_samples, jpeg_q=15)
    X_va, Y_va = build_tensor_dataset(val_samples, jpeg_q=15)
    print(f"[tiny-mosaico] tensors built in {time.monotonic() - t0:.1f}s: X_tr={tuple(X_tr.shape)} X_va={tuple(X_va.shape)}", flush=True)

    model = TinyYoloFist().to(device)
    opt = torch.optim.AdamW(model.parameters(), lr=args.lr, weight_decay=1e-4)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=args.epochs)

    n_tr = X_tr.shape[0]
    for ep in range(1, args.epochs + 1):
        model.train()
        perm = torch.randperm(n_tr)
        loss_sum = 0.0
        steps = 0
        for i in range(0, n_tr, args.batch):
            idx = perm[i : i + args.batch]
            xb = X_tr[idx].to(device)
            yb = Y_tr[idx].to(device)
            # Mild feature noise for int8 quantization robustness
            xb = torch.clamp(xb + torch.randn_like(xb) * 0.015, -1.0, 1.0)
            opt.zero_grad(set_to_none=True)
            loss = yolo_loss(model(xb), yb)
            loss.backward()
            opt.step()
            loss_sum += float(loss.item())
            steps += 1
        sched.step()
        if ep == 1 or ep % 7 == 0 or ep == args.epochs:
            model.eval()
            with torch.no_grad():
                val_loss = float(yolo_loss(model(X_va.to(device)), Y_va.to(device)).item())
            print(f"  epoch {ep:2d}/{args.epochs}: train_loss={loss_sum / steps:.4f} val_loss={val_loss:.4f}", flush=True)

    model.eval()
    layers = quantize_layers(model)
    blob = pack_weights_binary(layers)

    # Evaluate quantized int8 accuracy & IoU on validation set
    pos_ious = []
    pos_cy_err = []
    tp = fp = tn = fn = 0
    for idx in range(len(val_samples)):
        img, gt_box = val_samples[idx]
        x_i8 = ycbcr_u8_to_i8(bgr_to_ycbcr48x32(img, jpeg_q=15))
        grid = ref_infer_int8(x_i8, layers)
        cx, cy, bw, bh, conf = decode_grid(grid)
        pred_pos = conf >= 0.50
        if gt_box is not None:
            if pred_pos:
                tp += 1
                pos_ious.append(box_iou((cx, cy, bw, bh), gt_box))
                pos_cy_err.append(abs(cy - gt_box[1]))
            else:
                fn += 1
        else:
            if pred_pos:
                fp += 1
            else:
                tn += 1

    mean_iou = float(np.mean(pos_ious)) if pos_ious else 0.0
    mean_cy_err = float(np.mean(pos_cy_err)) if pos_cy_err else 1.0
    print(
        f"[tiny-mosaico] INT8 VAL: tp={tp} fn={fn} tn={tn} fp={fp} "
        f"mean_iou={mean_iou:.3f} mean_cy_err={mean_cy_err:.4f} weights={len(blob)} B",
        flush=True,
    )

    run_dir = Path(args.run_dir)
    run_dir.mkdir(parents=True, exist_ok=True)
    bin_path = run_dir / "fist_yolo_mosaico.bin"
    bin_path.write_bytes(blob)
    torch.save(model.state_dict(), run_dir / "tiny_yolo_fist.pt")

    header_path = Path(args.header_out)
    write_c_header(blob, header_path)

    # Save exact parity test fixture (first positive val sample)
    fix_idx = next(i for i, (_, b) in enumerate(val_samples) if b is not None)
    fix_img, fix_gt = val_samples[fix_idx]
    fix_x = ycbcr_u8_to_i8(bgr_to_ycbcr48x32(fix_img, jpeg_q=15))
    fix_grid = ref_infer_int8(fix_x, layers)
    fix_det = decode_grid(fix_grid)
    fixture = {
        "in_w": IN_W,
        "in_h": IN_H,
        "input_i8": fix_x.reshape(-1).tolist(),
        "grid_f32": fix_grid.reshape(-1).tolist(),
        "det": {
            "cx": fix_det[0],
            "cy": fix_det[1],
            "w": fix_det[2],
            "h": fix_det[3],
            "conf": fix_det[4],
        },
        "gt": fix_gt,
    }
    (run_dir / "parity_fixture.json").write_text(json.dumps(fixture), encoding="utf-8")
    print(
        f"[tiny-mosaico] wrote {header_path} ({len(blob)} B), {bin_path}, and parity_fixture.json "
        f"(total {time.monotonic() - t0:.1f}s)",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
