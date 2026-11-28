#!/usr/bin/env python3
"""End-to-end live cluster verification for on-device ESP-Mosaico airguitar-cam-strum.

Verifies:
  1. GET /status on esp32-d1177a: model_loaded=True, camera.local_ok=True, real on-device
     capture_ms / decode_ms / infer_ms / fps / frames advancing!
  2. GET /frame.jpg returns a valid hardware-encoded JPEG directly from airguitar-cam-strum.
  3. airguitar-neck on esp32-d1177a stays healthy & ticking live alongside airguitar-cam-strum.
  4. Down-strum -> jitter gate (0 false strums) -> up-strum via POST /detect emits
     airguitar.strum locally on esp32-d1177a -> airguitar-neck latches & emits airguitar.play ->
     airguitar-synth plays real Mac CoreAudio PCM (audio_rc=22050)!
  5. Structured kubectl logs airguitar-cam-strum show ev=frame and ev=strum lines.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
import urllib.request


def http_json(method: str, url: str, headers: dict, body: dict | None = None, timeout: float = 8.0) -> dict:
    data = json.dumps(body).encode("utf-8") if body is not None else None
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def http_bytes(url: str, headers: dict, timeout: float = 8.0) -> bytes:
    req = urllib.request.Request(url, headers=headers, method="GET")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cam-url", default="http://127.0.0.1:17000")
    ap.add_argument("--neck-url", default="http://127.0.0.1:17000")
    ap.add_argument("--synth-url", default="http://127.0.0.1:17001")
    args = ap.parse_args()

    cam_hdrs = {"Host": "airguitar-cam-strum", "X-Kube32-Pod": "default/airguitar-cam-strum", "Content-Type": "application/json"}
    neck_hdrs = {"Host": "airguitar-neck", "X-Kube32-Pod": "default/airguitar-neck"}
    synth_hdrs = {"Host": "airguitar-synth", "X-Kube32-Pod": "default/airguitar-synth"}

    print("=== 1. Check live on-device Mosaico airguitar-cam-strum status & FPS ===")
    st0 = http_json("GET", f"{args.cam_url}/status", cam_hdrs)
    assert st0.get("ok") is True and st0.get("pod") == "airguitar-cam-strum", st0
    assert st0.get("model_loaded") is True, st0
    assert st0.get("camera", {}).get("local_ok") is True, st0
    print(
        f"  t0: frames={st0['frames']} fps={st0['fps']} cap_ms={st0['capture_ms']} "
        f"dec_ms={st0['decode_ms']} inf_ms={st0['infer_ms']} tot_ms={st0['total_ms']} "
        f"model={st0['model_source']} last_conf={st0['last_conf']}"
    )
    time.sleep(2.5)
    st1 = http_json("GET", f"{args.cam_url}/status", cam_hdrs)
    print(
        f"  t1 (+2.5s): frames={st1['frames']} fps={st1['fps']} cap_ms={st1['capture_ms']} "
        f"dec_ms={st1['decode_ms']} inf_ms={st1['infer_ms']} tot_ms={st1['total_ms']} "
        f"cam_errors={st1['cam_errors']}"
    )
    assert st1["frames"] > st0["frames"], f"Expected on-device frames to advance: {st0['frames']} -> {st1['frames']}"

    print("=== 2. Verify GET /frame.jpg returns valid hardware JPEG ===")
    jpg = http_bytes(f"{args.cam_url}/frame.jpg", cam_hdrs)
    assert len(jpg) > 2000 and jpg[:2] == b"\xff\xd8", f"Invalid JPEG ({len(jpg)} B)"
    print(f"  /frame.jpg OK: {len(jpg)} bytes, SOI=ffd8")

    print("=== 3. Verify co-located airguitar-neck on esp32-d1177a is still healthy & ticking ===")
    nk0 = http_json("GET", f"{args.neck_url}/status", neck_hdrs)
    time.sleep(0.6)
    nk1 = http_json("GET", f"{args.neck_url}/status", neck_hdrs)
    imu_delta = int(nk1["imu_samples"]) - int(nk0["imu_samples"])
    print(f"  airguitar-neck imu_ok={nk1['imu_ok']} imu_samples={nk0['imu_samples']}->{nk1['imu_samples']} (+{imu_delta} in 0.6s) play_count={nk1['play_count']}")
    assert nk1.get("imu_ok") is True and imu_delta > 0, (nk0, nk1)

    print("=== 4. Pause auto_cam briefly for deterministic down/jitter/up kinematics + CoreAudio E2E ===")
    http_json("POST", f"{args.cam_url}/config", cam_hdrs, {"auto_cam": 0})
    try:
        http_json("POST", f"{args.cam_url}/reset", cam_hdrs, {})
        synth_before = http_json("GET", f"{args.synth_url}/history?source=player&limit=5", synth_hdrs)
        before_seq = int(synth_before.get("latest_seq", 0))
        nk_plays_before = int(nk1.get("play_count", 0))

        t = 20000
        down_fired = []
        for cy in (0.25, 0.34, 0.45, 0.60, 0.76):
            r = http_json(
                "POST",
                f"{args.cam_url}/detect",
                cam_hdrs,
                {"cx": 0.50, "cy": cy, "w": 0.18, "h": 0.20, "conf": 0.92, "t_ms": t, "present": 1},
            )
            print(f"  DOWN t={t} cy={cy:.2f} -> cy_f={r['cy_filt']:.3f} vy={r['vy']:+.3f} fired={r['strum_fired']} dir={r['dir']} seq={r['seq']} rc={r['emit_rc']}")
            if r["strum_fired"]:
                down_fired.append(r)
            t += 60
        assert len(down_fired) == 1 and down_fired[0]["dir"] == "down", down_fired

        # Hover jitter inside hysteresis band (after settling near 0.56, tiny +/-0.008 tremor -> 0 strums)
        jitter = 0
        for cy in (0.68, 0.62, 0.58, 0.565, 0.558, 0.564, 0.556):
            t += 200
            r = http_json(
                "POST",
                f"{args.cam_url}/detect",
                cam_hdrs,
                {"cx": 0.50, "cy": cy, "w": 0.18, "h": 0.20, "conf": 0.90, "t_ms": t, "present": 1},
            )
            if r["strum_fired"]:
                jitter += 1
        assert jitter == 0, f"Unexpected jitter strums: {jitter}"
        print("  JITTER strums: 0 (PASS)")

        t += 220
        up_fired = []
        for cy in (0.76, 0.64, 0.48, 0.30):
            r = http_json(
                "POST",
                f"{args.cam_url}/detect",
                cam_hdrs,
                {"cx": 0.50, "cy": cy, "w": 0.18, "h": 0.20, "conf": 0.93, "t_ms": t, "present": 1},
            )
            print(f"  UP   t={t} cy={cy:.2f} -> cy_f={r['cy_filt']:.3f} vy={r['vy']:+.3f} fired={r['strum_fired']} dir={r['dir']} seq={r['seq']} rc={r['emit_rc']}")
            if r["strum_fired"]:
                up_fired.append(r)
            t += 60
        assert len(up_fired) == 1 and up_fired[0]["dir"] == "up", up_fired

        time.sleep(0.5)
        nk2 = http_json("GET", f"{args.neck_url}/status", neck_hdrs)
        print(f"  airguitar-neck play_count: {nk_plays_before} -> {nk2['play_count']} (last_strum_seq={nk2['last_strum_seq']})")
        assert int(nk2["play_count"]) >= nk_plays_before + 2, f"airguitar-neck did not latch cam strums: {nk2}"

        synth_after = http_json("GET", f"{args.synth_url}/history?source=player&since_seq={before_seq}&limit=10", synth_hdrs)
        events = synth_after.get("events", [])
        cam_seqs = {down_fired[0]["seq"], up_fired[0]["seq"]}
        for ev in events:
            print(
                f"  synth hist_seq={ev['seq']} strum_seq={ev['strum_seq']} origin={ev['origin']} "
                f"fret={ev['fret']} notes={ev['notes']} audio_rc={ev['audio_rc']} synth_ms={ev['synth_ms']}"
            )
        matched = [e for e in events if e.get("strum_seq") in cam_seqs and e.get("audio_rc") == 22050]
        assert len(matched) == 2, f"Expected 2 CoreAudio plays for {cam_seqs}, got {events}"
        print("  FULL 3-POD CHAIN VERIFIED: airguitar-cam-strum (esp32-d1177a) -> airguitar-neck (esp32-d1177a) -> airguitar-synth (Mac CoreAudio, audio_rc=22050)!")
    finally:
        http_json("POST", f"{args.cam_url}/config", cam_hdrs, {"auto_cam": 1})

    print("=== 5. Inspect structured kubectl logs airguitar-cam-strum ===")
    logs = subprocess.check_output(["kubectl", "--context", "mosaico", "logs", "airguitar-cam-strum"], text=True)
    for line in logs.strip().splitlines()[-12:]:
        print(" ", line)
    assert "ev=frame" in logs and "ev=strum" in logs, logs

    print("\nALL ON-DEVICE ESP-MOSAICO AIRGUITAR-CAM-STRUM E2E CHECKS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
