#!/usr/bin/env python3
"""Live ESP-Mosaico Focus & Fist Tuner web UI (http://127.0.0.1:8788).

Because the ESP-Mosaico CameraBoard (SC101IOT / OV3640) uses a purely mechanical
manual-focus lens ring (no VCM / focus-position I2C register), this tool lets you
see the exact rotated camera view that `airguitar-cam-strum`'s on-device
Tiny-YOLO sees alongside a live Laplacian focus sharpness score + Peak Hold meter.

Polls `/frame.jpg` gently (~1.5 FPS) so it never starves the 25 FPS on-device loop.

Usage:
    ml/fist-yolo/.venv/bin/python ml/fist-yolo/focus_tuner.py
    # Open http://127.0.0.1:8788 in your browser
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

import cv2
import numpy as np


HTML_PAGE = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width,initial-scale=1" />
<title>ESP-Mosaico Focus &amp; Fist Tuner</title>
<style>
  :root {
    --bg: #0c0f14; --panel: #141923; --border: #252f42; --text: #e8eef7;
    --muted: #8a97ad; --accent: #38bdf8; --green: #22c55e; --amber: #f59e0b; --red: #ef4444;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body { background: var(--bg); color: var(--text); font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; padding: 18px; }
  header { display: flex; align-items: center; justify-content: space-between; margin-bottom: 14px; flex-wrap: wrap; gap: 10px; }
  h1 { font-size: 18px; font-weight: 600; letter-spacing: -0.01em; }
  .sub { font-size: 12px; color: var(--muted); }
  .grid { display: grid; grid-template-columns: minmax(320px, 520px) minmax(300px, 1fr); gap: 16px; align-items: start; }
  @media (max-width: 860px) { .grid { grid-template-columns: 1fr; } }
  .card { background: var(--panel); border: 1px solid var(--border); border-radius: 12px; padding: 14px; }
  .feed-wrap { position: relative; width: 100%; background: #05070a; border-radius: 8px; overflow: hidden; min-height: 360px; display: flex; align-items: center; justify-content: center; }
  .feed-wrap img { width: 100%; height: auto; display: block; }
  .metric-row { display: grid; grid-template-columns: repeat(2, 1fr); gap: 10px; margin-bottom: 12px; }
  .stat { background: #0f141d; border: 1px solid var(--border); border-radius: 10px; padding: 12px; }
  .stat .k { font-size: 11px; text-transform: uppercase; letter-spacing: 0.06em; color: var(--muted); }
  .stat .v { font-size: 28px; font-weight: 700; font-variant-numeric: tabular-nums; margin-top: 4px; }
  .stat .s { font-size: 12px; color: var(--muted); margin-top: 2px; font-variant-numeric: tabular-nums; }
  .bar-bg { height: 14px; background: #0b0e14; border: 1px solid var(--border); border-radius: 999px; overflow: hidden; margin: 8px 0 4px; position: relative; }
  .bar-fill { height: 100%; width: 0%; background: linear-gradient(90deg, var(--amber), var(--green)); transition: width 120ms linear; }
  .bar-peak { position: absolute; top: 0; bottom: 0; width: 3px; background: #fff; box-shadow: 0 0 6px #fff; }
  canvas { width: 100%; height: 110px; background: #0b0e14; border: 1px solid var(--border); border-radius: 8px; display: block; margin-top: 10px; }
  .btns { display: flex; flex-wrap: wrap; gap: 8px; margin-top: 12px; }
  button { background: #1e2738; color: var(--text); border: 1px solid #33415c; border-radius: 8px; padding: 7px 12px; font-size: 12px; font-weight: 500; cursor: pointer; }
  button:hover { background: #28354c; border-color: var(--accent); }
  button.primary { background: #0ea5e9; border-color: #38bdf8; color: #04131d; font-weight: 600; }
  .hint { margin-top: 12px; font-size: 12px; color: var(--muted); line-height: 1.5; }
  .badge { display: inline-block; padding: 2px 8px; border-radius: 999px; font-size: 11px; font-weight: 600; background: #162436; color: var(--accent); border: 1px solid #264263; }
</style>
</head>
<body>
<header>
  <div>
    <h1>ESP-Mosaico Focus &amp; Fist Tuner</h1>
    <div class="sub">Mechanical lens focus assistant &bull; Live rotated Tiny-YOLO view + Laplacian sharpness</div>
  </div>
  <span id="conn" class="badge">Connecting...</span>
</header>

<div class="grid">
  <div class="card">
    <div class="feed-wrap">
      <img id="feed" alt="Live Mosaico Camera" />
    </div>
    <div class="hint">
      Hold your right fist at guitar-strumming distance inside the dashed center box and slowly twist the Mosaico CameraBoard lens ring until <b>Center Sharpness</b> and <b>Fist Conf</b> both peak.
    </div>
  </div>

  <div class="card">
    <div class="metric-row">
      <div class="stat">
        <div class="k">Center Sharpness (Laplacian)</div>
        <div class="v" id="lapCenter" style="color:var(--green)">--</div>
        <div class="s">Peak: <b id="lapPeak">--</b> (<span id="lapPct">--</span>%)</div>
      </div>
      <div class="stat">
        <div class="k">Tiny-YOLO Fist Conf</div>
        <div class="v" id="conf" style="color:var(--accent)">--</div>
        <div class="s">Fist box sharpness: <b id="lapFist">--</b></div>
      </div>
    </div>

    <div class="k" style="font-size:11px;color:var(--muted);text-transform:uppercase;letter-spacing:.06em;">Sharpness vs Peak Hold</div>
    <div class="bar-bg">
      <div class="bar-fill" id="barFill"></div>
      <div class="bar-peak" id="barPeak" style="left:98%"></div>
    </div>

    <div class="metric-row" style="margin-top:12px;">
      <div class="stat">
        <div class="k">On-Device Pipeline</div>
        <div class="v" id="fps" style="font-size:22px">-- FPS</div>
        <div class="s">tot <b id="totMs">--</b>ms &bull; inf <b id="infMs">--</b>ms &bull; cap <b id="capMs">--</b>ms</div>
      </div>
      <div class="stat">
        <div class="k">Fist Pos &amp; Strums</div>
        <div class="v" id="strums" style="font-size:22px">--</div>
        <div class="s">cx=<b id="cx">--</b> cy=<b id="cy">--</b> vy=<b id="vy">--</b> rot=<b id="rot">--</b>&deg;</div>
      </div>
    </div>

    <div class="k" style="font-size:11px;color:var(--muted);text-transform:uppercase;letter-spacing:.06em;">Sharpness (green) &amp; Fist Conf (cyan) History</div>
    <canvas id="chart" width="460" height="110"></canvas>

    <div class="btns">
      <button class="primary" onclick="resetPeak()">Reset Peak Hold</button>
      <button onclick="setRot(90)">rot=90&deg; (Guitar)</button>
      <button onclick="setRot(270)">rot=270&deg;</button>
      <button onclick="setRot(0)">rot=0&deg;</button>
    </div>

    <div class="hint" id="note">
      Full-frame sharpness: <b id="lapFull">--</b> &bull; JPEG: <b id="jpgBytes">--</b> B &bull; Source: <b id="srcLabel">--</b>
    </div>
  </div>
</div>

<script>
const histLap = [], histConf = [];
function drawChart() {
  const c = document.getElementById('chart'), ctx = c.getContext('2d');
  ctx.clearRect(0, 0, c.width, c.height);
  if (histLap.length < 2) return;
  const maxL = Math.max(50, ...histLap) * 1.1;
  ctx.strokeStyle = '#22c55e'; ctx.lineWidth = 2; ctx.beginPath();
  histLap.forEach((v, i) => {
    const x = (i / (histLap.length - 1)) * c.width;
    const y = c.height - 8 - (v / maxL) * (c.height - 16);
    i === 0 ? ctx.moveTo(x, y) : ctx.lineTo(x, y);
  });
  ctx.stroke();

  ctx.strokeStyle = '#38bdf8'; ctx.lineWidth = 2; ctx.beginPath();
  histConf.forEach((v, i) => {
    const x = (i / (histConf.length - 1)) * c.width;
    const y = c.height - 8 - v * (c.height - 16);
    i === 0 ? ctx.moveTo(x, y) : ctx.lineTo(x, y);
  });
  ctx.stroke();
}

async function resetPeak() {
  await fetch('/reset-peak', {method: 'POST'});
}
async function setRot(deg) {
  await fetch('/set-rot?rot=' + deg, {method: 'POST'});
}

let lastSeq = -1;
async function poll() {
  try {
    const r = await fetch('/metrics');
    const m = await r.json();
    document.getElementById('conn').textContent = m.ok ? ('Live #' + m.frame_seq) : ('Waiting: ' + (m.error || '...'));
    document.getElementById('lapCenter').textContent = m.lap_center.toFixed(1);
    document.getElementById('lapFull').textContent = m.lap_full.toFixed(1);
    document.getElementById('lapFist').textContent = m.lap_fist > 0 ? m.lap_fist.toFixed(1) : '--';
    document.getElementById('lapPeak').textContent = m.lap_peak.toFixed(1);
    const pct = m.lap_peak > 0.1 ? Math.min(100, (m.lap_center / m.lap_peak) * 100) : 0;
    document.getElementById('lapPct').textContent = pct.toFixed(0);
    document.getElementById('barFill').style.width = pct.toFixed(1) + '%';
    document.getElementById('conf').textContent = m.conf.toFixed(2);
    document.getElementById('fps').textContent = m.fps.toFixed(1) + ' FPS';
    document.getElementById('totMs').textContent = m.total_ms;
    document.getElementById('infMs').textContent = m.infer_ms;
    document.getElementById('capMs').textContent = m.capture_ms;
    document.getElementById('strums').textContent = m.strums + ' strums';
    document.getElementById('cx').textContent = m.cx.toFixed(2);
    document.getElementById('cy').textContent = m.cy.toFixed(2);
    document.getElementById('vy').textContent = m.vy.toFixed(2);
    document.getElementById('rot').textContent = m.rot;
    document.getElementById('jpgBytes').textContent = m.jpg_bytes;
    document.getElementById('srcLabel').textContent = m.source;

    if (m.frame_seq !== lastSeq && m.frame_seq > 0) {
      lastSeq = m.frame_seq;
      document.getElementById('feed').src = '/live.jpg?seq=' + m.frame_seq;
      histLap.push(m.lap_center); histConf.push(m.conf);
      if (histLap.length > 80) { histLap.shift(); histConf.shift(); }
      drawChart();
    }
  } catch (e) {
    document.getElementById('conn').textContent = 'Disconnected';
  }
  setTimeout(poll, 350);
}
poll();
</script>
</body>
</html>
"""


class FocusTunerState:
    def __init__(self, pod_url: str, proxy_url: str, quality: int, interval_s: float):
        self.pod_url = pod_url.rstrip("/")
        self.proxy_url = proxy_url
        self.quality = quality
        self.interval_s = interval_s
        self.lock = threading.Lock()
        self.latest_jpg: bytes = b""
        self.metrics: dict = {
            "ok": False,
            "frame_seq": 0,
            "lap_full": 0.0,
            "lap_center": 0.0,
            "lap_fist": 0.0,
            "lap_peak": 0.0,
            "conf": 0.0,
            "cx": 0.0,
            "cy": 0.0,
            "w": 0.0,
            "h": 0.0,
            "vy": 0.0,
            "fps": 0.0,
            "capture_ms": 0,
            "infer_ms": 0,
            "total_ms": 0,
            "strums": 0,
            "rot": 90,
            "jpg_bytes": 0,
            "source": "",
            "error": "",
        }
        self._stop = threading.Event()
        self._hdrs = {"X-Kube32-Pod": "default/airguitar-cam-strum"}
        self._consec_failures = 0

    def reset_peak(self) -> None:
        with self.lock:
            self.metrics["lap_peak"] = self.metrics["lap_center"]

    def set_rot(self, deg: int) -> None:
        if deg not in (0, 90, 180, 270):
            return
        try:
            req = urllib.request.Request(
                f"{self.pod_url}/config?rot={deg}",
                data=b"",
                headers=self._hdrs,
                method="POST",
            )
            urllib.request.urlopen(req, timeout=3.0).read()
        except Exception:
            pass

    def _fetch_status(self) -> dict | None:
        for attempt in range(2):
            try:
                req = urllib.request.Request(f"{self.pod_url}/status", headers=self._hdrs)
                with urllib.request.urlopen(req, timeout=3.0) as r:
                    return json.loads(r.read().decode("utf-8"))
            except Exception:
                if attempt == 0:
                    time.sleep(0.06)
        return None

    def _fetch_frame(self) -> tuple[np.ndarray | None, np.ndarray | None, int, int, str]:
        """Return (bgr_img, native_gray_y, rot_deg, raw_bytes, source_label).

        Prefers `GET /preview.y420` on the pod (zero hardware JPEG encoder, zero
        internal DMA allocation -> 100% reliable even alongside Wi-Fi + 2 Wasm pods).
        Falls back to `GET /frame.jpg` only if `/preview.y420` is unavailable.
        """
        preview_url = f"{self.pod_url}/preview.y420"
        for attempt in range(3):
            try:
                req = urllib.request.Request(preview_url, headers=self._hdrs)
                with urllib.request.urlopen(req, timeout=4.0) as r:
                    data = r.read()
                if len(data) >= 12 and data[:4] == b"K32Y":
                    pw, ph, rot_deg, fmt = struct.unpack("<HHHH", data[4:12])
                    y_len = pw * ph
                    uv_len = (pw // 2) * (ph // 2)
                    expected = 12 + y_len + 2 * uv_len
                    if fmt == 1 and pw >= 16 and ph >= 16 and len(data) >= expected:
                        buf = np.frombuffer(data, dtype=np.uint8)
                        y_plane = buf[12 : 12 + y_len].reshape((ph, pw))
                        cb_small = buf[12 + y_len : 12 + y_len + uv_len].reshape((ph // 2, pw // 2))
                        cr_small = buf[12 + y_len + uv_len : expected].reshape((ph // 2, pw // 2))
                        cb_full = cv2.resize(cb_small, (pw, ph), interpolation=cv2.INTER_LINEAR)
                        cr_full = cv2.resize(cr_small, (pw, ph), interpolation=cv2.INTER_LINEAR)
                        ycrcb = np.stack([y_plane, cr_full, cb_full], axis=-1)
                        bgr = cv2.cvtColor(ycrcb, cv2.COLOR_YCrCb2BGR)
                        return bgr, y_plane, int(rot_deg), len(data), f"pod /preview.y420 ({pw}x{ph})"
            except Exception:
                pass
            if attempt < 2 and self._stop.wait(0.08):
                return None, None, 90, 0, ""

        # Fallback: hardware JPEG snapshot if pod lacks /preview.y420
        pod_frame_url = f"{self.pod_url}/frame.jpg?quality={self.quality}"
        for attempt in range(2):
            try:
                req = urllib.request.Request(pod_frame_url, headers=self._hdrs)
                with urllib.request.urlopen(req, timeout=4.0) as r:
                    data = r.read()
                if len(data) > 512 and data[:2] == b"\xff\xd8":
                    img = cv2.imdecode(np.frombuffer(data, np.uint8), cv2.IMREAD_COLOR)
                    if img is not None:
                        return img, None, -1, len(data), "pod /frame.jpg"
            except Exception:
                pass
            if attempt == 0 and self._stop.wait(0.10):
                return None, None, 90, 0, ""

        return None, None, 90, 0, ""

    @staticmethod
    def _rotate_img(img: np.ndarray, rot_deg: int) -> np.ndarray:
        if rot_deg == 90:
            return cv2.rotate(img, cv2.ROTATE_90_CLOCKWISE)
        if rot_deg == 180:
            return cv2.rotate(img, cv2.ROTATE_180)
        if rot_deg == 270:
            return cv2.rotate(img, cv2.ROTATE_90_COUNTERCLOCKWISE)
        return img

    def poll_once(self) -> None:
        st = self._fetch_status()
        bgr, native_y, frame_rot, raw_bytes, src_label = self._fetch_frame()
        if bgr is None:
            self._consec_failures += 1
            with self.lock:
                has_frame = int(self.metrics["frame_seq"]) > 0
                if (not has_frame and self._consec_failures >= 2) or self._consec_failures >= 5:
                    self.metrics["ok"] = False
                    self.metrics["error"] = "camera busy (retrying)"
                if st:
                    yolo = st.get("yolo", {})
                    self.metrics["fps"] = float(st.get("fps", 0.0))
                    self.metrics["total_ms"] = int(st.get("total_ms", 0))
                    self.metrics["infer_ms"] = int(st.get("infer_ms", 0))
                    self.metrics["capture_ms"] = int(st.get("capture_ms", 0))
                    self.metrics["conf"] = float(yolo.get("conf", st.get("last_conf", 0.0)))
                    self.metrics["cx"] = float(yolo.get("cx", self.metrics["cx"]))
                    self.metrics["cy"] = float(yolo.get("cy", self.metrics["cy"]))
                    self.metrics["vy"] = float(st.get("vy", self.metrics["vy"]))
                    self.metrics["strums"] = int(st.get("strums", 0))
                    self.metrics["rot"] = int(st.get("config", {}).get("rot", 90))
            return

        self._consec_failures = 0

        rot_deg = frame_rot if frame_rot >= 0 else (int(st.get("config", {}).get("rot", 90)) if st else 90)
        vis = bgr if frame_rot >= 0 else self._rotate_img(bgr, rot_deg)

        # Compute Laplacian optical sharpness on unscaled native luminance plane
        sharp_gray = native_y if native_y is not None else cv2.cvtColor(vis, cv2.COLOR_BGR2GRAY)
        sh, sw = sharp_gray.shape
        lap_full = float(cv2.Laplacian(sharp_gray, cv2.CV_64F).var())
        sy1c, sy2c, sx1c, sx2c = sh // 4, (3 * sh) // 4, sw // 4, (3 * sw) // 4
        lap_center = float(cv2.Laplacian(sharp_gray[sy1c:sy2c, sx1c:sx2c], cv2.CV_64F).var())

        # Resize for crisp browser display (target long side ~560px)
        h0, w0 = vis.shape[:2]
        long_side = max(w0, h0)
        if long_side < 540:
            scale = 540.0 / float(long_side)
            vis = cv2.resize(vis, (int(w0 * scale), int(h0 * scale)), interpolation=cv2.INTER_CUBIC)
        elif long_side > 640:
            scale = 640.0 / float(long_side)
            vis = cv2.resize(vis, (int(w0 * scale), int(h0 * scale)), interpolation=cv2.INTER_AREA)

        h, w = vis.shape[:2]
        y1c, y2c, x1c, x2c = h // 4, (3 * h) // 4, w // 4, (3 * w) // 4

        yolo = (st or {}).get("yolo", {})
        cx = float(yolo.get("cx", 0.0))
        cy = float(yolo.get("cy", 0.0))
        bw = float(yolo.get("w", 0.0))
        bh = float(yolo.get("h", 0.0))
        conf = float(yolo.get("conf", (st or {}).get("last_conf", 0.0)))

        # Draw center focus ROI
        cv2.rectangle(vis, (x1c, y1c), (x2c, y2c), (180, 200, 220), 1)
        cv2.putText(vis, "FOCUS ROI", (x1c + 6, y1c + 18), cv2.FONT_HERSHEY_SIMPLEX, 0.48, (180, 200, 220), 1)

        # Draw Tiny-YOLO fist box & compute fist-box sharpness on native luminance
        lap_fist = 0.0
        if conf >= 0.25 and bw > 0.01 and bh > 0.01:
            sfx1 = max(0, int((cx - bw * 0.5) * sw))
            sfy1 = max(0, int((cy - bh * 0.5) * sh))
            sfx2 = min(sw - 1, int((cx + bw * 0.5) * sw))
            sfy2 = min(sh - 1, int((cy + bh * 0.5) * sh))
            if sfx2 - sfx1 >= 6 and sfy2 - sfy1 >= 6:
                lap_fist = float(cv2.Laplacian(sharp_gray[sfy1:sfy2, sfx1:sfx2], cv2.CV_64F).var())
            fx1 = max(0, int((cx - bw * 0.5) * w))
            fy1 = max(0, int((cy - bh * 0.5) * h))
            fx2 = min(w - 1, int((cx + bw * 0.5) * w))
            fy2 = min(h - 1, int((cy + bh * 0.5) * h))
            col = (0, 255, 110) if conf >= 0.45 else (0, 190, 255)
            cv2.rectangle(vis, (fx1, fy1), (fx2, fy2), col, 2)
            cv2.circle(vis, (int(cx * w), int(cy * h)), 5, (0, 255, 255), -1)
            cv2.putText(
                vis,
                f"FIST {conf:.2f} (sharp {lap_fist:.0f})",
                (fx1, max(20, fy1 - 6)),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.55,
                col,
                2,
            )

        # Top HUD overlay
        fps = float((st or {}).get("fps", 0.0))
        tot_ms = int((st or {}).get("total_ms", 0))
        cv2.rectangle(vis, (0, 0), (w, 30), (12, 15, 20), -1)
        cv2.putText(
            vis,
            f"SHARP={lap_center:.1f}  CONF={conf:.2f}  {fps:.1f}FPS ({tot_ms}ms)  rot={rot_deg}",
            (8, 21),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.48,
            (235, 245, 255),
            1,
        )

        ok, enc = cv2.imencode(".jpg", vis, [int(cv2.IMWRITE_JPEG_QUALITY), 85])
        if not ok:
            return

        with self.lock:
            peak = max(float(self.metrics["lap_peak"]), lap_center)
            self.latest_jpg = enc.tobytes()
            self.metrics.update(
                {
                    "ok": True,
                    "frame_seq": int(self.metrics["frame_seq"]) + 1,
                    "lap_full": lap_full,
                    "lap_center": lap_center,
                    "lap_fist": lap_fist,
                    "lap_peak": peak,
                    "conf": conf,
                    "cx": cx,
                    "cy": cy,
                    "w": bw,
                    "h": bh,
                    "vy": float((st or {}).get("vy", 0.0)),
                    "fps": fps,
                    "capture_ms": int((st or {}).get("capture_ms", 0)),
                    "infer_ms": int((st or {}).get("infer_ms", 0)),
                    "total_ms": tot_ms,
                    "strums": int((st or {}).get("strums", 0)),
                    "rot": rot_deg,
                    "jpg_bytes": raw_bytes,
                    "source": src_label,
                    "error": "",
                }
            )

    def run_loop(self) -> None:
        while not self._stop.is_set():
            t0 = time.monotonic()
            self.poll_once()
            dt = time.monotonic() - t0
            rem = max(0.05, self.interval_s - dt)
            self._stop.wait(rem)

    def stop(self) -> None:
        self._stop.set()


def make_handler(state: FocusTunerState):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            return

        def do_GET(self):
            path = urlparse(self.path).path
            if path == "/" or path == "/index.html":
                body = HTML_PAGE.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            if path == "/metrics":
                with state.lock:
                    body = json.dumps(state.metrics).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            if path == "/live.jpg":
                with state.lock:
                    body = state.latest_jpg
                if not body:
                    self.send_response(503)
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            self.send_response(404)
            self.end_headers()

        def do_POST(self):
            parsed = urlparse(self.path)
            if parsed.path == "/reset-peak":
                state.reset_peak()
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b'{"ok":true}')
                return
            if parsed.path == "/set-rot":
                for kv in parsed.query.split("&"):
                    if kv.startswith("rot="):
                        try:
                            state.set_rot(int(kv.split("=", 1)[1]))
                        except ValueError:
                            pass
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b'{"ok":true}')
                return
            self.send_response(404)
            self.end_headers()

    return Handler


class ReusableThreadingHTTPServer(ThreadingHTTPServer):
    allow_reuse_address = True


def main() -> int:
    ap = argparse.ArgumentParser(description="Live ESP-Mosaico Focus & Fist Tuner web UI")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8788)
    ap.add_argument("--pod-url", default="http://127.0.0.1:17000")
    ap.add_argument(
        "--proxy-url",
        default="http://127.0.0.1:6443/api/v1/nodes/esp32-d1177a/proxy/camera/snapshot",
    )
    ap.add_argument("--quality", type=int, default=30)
    ap.add_argument("--fps", type=float, default=1.5, help="Gentle snapshot poll rate (default 1.5 FPS)")
    args = ap.parse_args()

    state = FocusTunerState(args.pod_url, args.proxy_url, args.quality, 1.0 / max(0.2, args.fps))
    t = threading.Thread(target=state.run_loop, daemon=True)
    t.start()

    srv = ReusableThreadingHTTPServer((args.host, args.port), make_handler(state))
    print(f"[focus-tuner] serving http://{args.host}:{args.port} (polling {args.pod_url} at {args.fps:.1f} FPS)", flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        state.stop()
        srv.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
