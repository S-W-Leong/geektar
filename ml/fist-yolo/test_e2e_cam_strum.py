#!/usr/bin/env python3
"""End-to-end live cluster verification for airguitar-cam-strum -> airguitar-synth."""
from __future__ import annotations

import json
import subprocess
import sys
import time
import urllib.request


CAM_URL = "http://127.0.0.1:17001"
CAM_HDRS = {
    "Host": "airguitar-cam-strum",
    "X-Kube32-Pod": "default/airguitar-cam-strum",
    "Content-Type": "application/json",
}
SYNTH_URL = "http://127.0.0.1:17001"
SYNTH_HDRS = {
    "Host": "airguitar-synth",
    "X-Kube32-Pod": "default/airguitar-synth",
    "Content-Type": "application/json",
}


def http_json(method: str, url: str, headers: dict, body: dict | None = None) -> dict:
    data = json.dumps(body).encode("utf-8") if body is not None else None
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=5.0) as resp:
        return json.loads(resp.read().decode("utf-8"))


def main() -> int:
    print("=== 1. Check airguitar-cam-strum GET /status ===")
    st0 = http_json("GET", f"{CAM_URL}/status", CAM_HDRS)
    assert st0.get("ok") is True and st0.get("pod") == "airguitar-cam-strum", st0
    print("  status ok:", {k: st0[k] for k in ("pod", "seq", "strums", "tracked", "config")})

    print("=== 2. Reset tracker & record baseline airguitar-synth history ===")
    http_json("POST", f"{CAM_URL}/reset", CAM_HDRS, {})
    synth_before = http_json("GET", f"{SYNTH_URL}/history?source=player&limit=5", SYNTH_HDRS)
    before_seq = int(synth_before.get("latest_seq", 0))
    print("  synth latest_seq before:", before_seq)

    print("=== 3. Simulate 30 FPS fist DOWN-STRUM trajectory (cy: 0.25 -> 0.80) ===")
    t = 10000
    down_fired = []
    for cy in (0.25, 0.28, 0.34, 0.43, 0.58, 0.72, 0.80):
        r = http_json(
            "POST",
            f"{CAM_URL}/detect",
            CAM_HDRS,
            {"cx": 0.52, "cy": cy, "w": 0.16, "h": 0.18, "conf": 0.91, "t_ms": t, "present": 1},
        )
        print(f"  t={t} cy={cy:.2f} -> cy_f={r['cy_filt']:.3f} vy={r['vy']:+.3f} fired={r['strum_fired']} dir={r['dir']} seq={r['seq']} rc={r['emit_rc']}")
        if r["strum_fired"]:
            down_fired.append(r)
        t += 33

    assert len(down_fired) == 1, f"Expected exactly 1 down-strum, got {down_fired}"
    assert down_fired[0]["dir"] == "down", down_fired[0]
    assert down_fired[0]["seq"] >= 100000, down_fired[0]
    assert down_fired[0]["emit_rc"] > 0, down_fired[0]

    print("=== 4. Verify hysteresis & velocity gate (jitter around zone_y produces 0 strums) ===")
    jitter_fired = 0
    for cy in (0.58, 0.54, 0.56, 0.53, 0.57, 0.54):
        t += 45
        r = http_json(
            "POST",
            f"{CAM_URL}/detect",
            CAM_HDRS,
            {"cx": 0.52, "cy": cy, "w": 0.16, "h": 0.18, "conf": 0.89, "t_ms": t, "present": 1},
        )
        if r["strum_fired"]:
            jitter_fired += 1
    assert jitter_fired == 0, f"Expected 0 jitter strums, got {jitter_fired}"
    print("  jitter strums: 0 (PASS)")

    print("=== 5. Simulate 30 FPS fist UP-STRUM trajectory (cy: 0.78 -> 0.20) ===")
    t += 150
    up_fired = []
    for cy in (0.78, 0.74, 0.66, 0.52, 0.36, 0.22):
        r = http_json(
            "POST",
            f"{CAM_URL}/detect",
            CAM_HDRS,
            {"cx": 0.52, "cy": cy, "w": 0.16, "h": 0.18, "conf": 0.92, "t_ms": t, "present": 1},
        )
        print(f"  t={t} cy={cy:.2f} -> cy_f={r['cy_filt']:.3f} vy={r['vy']:+.3f} fired={r['strum_fired']} dir={r['dir']} seq={r['seq']} rc={r['emit_rc']}")
        if r["strum_fired"]:
            up_fired.append(r)
        t += 33

    assert len(up_fired) == 1, f"Expected exactly 1 up-strum, got {up_fired}"
    assert up_fired[0]["dir"] == "up", up_fired[0]
    assert up_fired[0]["emit_rc"] > 0, up_fired[0]

    print("=== 6. Verify airguitar-synth received cam-strum & played Mac CoreAudio PCM ===")
    time.sleep(0.25)  # allow 40 ms synth fallback + playback scheduling
    synth_after = http_json("GET", f"{SYNTH_URL}/history?source=player&since_seq={before_seq}&limit=10", SYNTH_HDRS)
    events = synth_after.get("events", [])
    print(f"  new player synth events since seq {before_seq}: {len(events)}")
    for ev in events:
        print(
            f"    hist_seq={ev['seq']} strum_seq={ev['strum_seq']} origin={ev['origin']} "
            f"fret={ev['fret']} notes={ev['notes']} audio_rc={ev['audio_rc']} synth_ms={ev['synth_ms']}"
        )
    cam_seqs = {down_fired[0]["seq"], up_fired[0]["seq"]}
    matched = [e for e in events if e.get("strum_seq") in cam_seqs and e.get("audio_rc") == 22050]
    assert len(matched) >= 1, f"Expected airguitar-synth to play cam-strum seqs {cam_seqs}, got {events}"
    print(f"  CoreAudio verified for {len(matched)}/{len(cam_seqs)} camera strums (audio_rc=22050)!")

    print("=== 7. Inspect structured kubectl logs airguitar-cam-strum ===")
    logs = ""
    for _ in range(15):
        logs = subprocess.check_output(
            ["kubectl", "--context", "mosaico", "logs", "airguitar-cam-strum"], text=True
        )
        if "ev=strum" in logs and "dir=down" in logs and "dir=up" in logs:
            break
        time.sleep(0.5)
    for line in logs.strip().splitlines()[-10:]:
        print(" ", line)
    assert "ev=strum" in logs and "dir=down" in logs and "dir=up" in logs, logs

    print("\nALL E2E AIRGUITAR-CAM-STRUM CHECKS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
