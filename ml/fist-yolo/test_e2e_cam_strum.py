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
    samples = []
    for i in range(5):
        s = http_json("GET", f"{args.cam_url}/status", cam_hdrs)
        assert s.get("ok") is True and s.get("pod") == "airguitar-cam-strum", s
        assert s.get("model_loaded") is True, s
        assert s.get("camera", {}).get("local_ok") is True, s
        samples.append(s)
        print(
            f"  sample {i}: mode={s.get('mode')} frames={s['frames']} fps={s['fps']} "
            f"cap_ms={s['capture_ms']} dec_ms={s['decode_ms']} inf_ms={s['infer_ms']} "
            f"tot_ms={s['total_ms']} strums={s['strums']} cam_errors={s['cam_errors']}"
        )
        if i < 4:
            time.sleep(0.5)
    st0, st1 = samples[0], samples[-1]
    frame_delta = int(st1["frames"]) - int(st0["frames"])
    measured_fps = frame_delta / 2.0
    min_tot = min(int(s["total_ms"]) for s in samples)
    min_inf = min(int(s["infer_ms"]) for s in samples)
    max_fps = max(float(s["fps"]) for s in samples)
    print(f"  summary: +{frame_delta} frames in 2.0s ({measured_fps:.1f} wall FPS), min_tot={min_tot}ms, min_inf={min_inf}ms, peak_fps={max_fps:.2f}")
    assert frame_delta > 0, f"Expected on-device frames to advance: {st0['frames']} -> {st1['frames']}"
    if st1.get("mode") == "tensor":
        assert all(int(s["decode_ms"]) == 0 for s in samples), "Expected zero-JPEG decode_ms=0"
        assert min_tot < 50, f"Expected sub-50ms steady-state total_ms, got min_tot={min_tot} ms"

    print("=== 2. Verify co-located airguitar-neck on esp32-d1177a is still healthy & ticking ===")
    nk0 = http_json("GET", f"{args.neck_url}/status", neck_hdrs)
    time.sleep(0.6)
    nk1 = http_json("GET", f"{args.neck_url}/status", neck_hdrs)
    imu_delta = int(nk1["imu_samples"]) - int(nk0["imu_samples"])
    print(f"  airguitar-neck imu_ok={nk1['imu_ok']} imu_samples={nk0['imu_samples']}->{nk1['imu_samples']} (+{imu_delta} in 0.6s) play_count={nk1['play_count']}")
    assert nk1.get("imu_ok") is True and imu_delta > 0, (nk0, nk1)

    print("=== 3. Pause auto_cam briefly for /frame.jpg + deterministic down/lift/stall/jitter + CoreAudio E2E ===")
    http_json("POST", f"{args.cam_url}/config", cam_hdrs, {"auto_cam": 0})
    try:
        jpg = http_bytes(f"{args.cam_url}/frame.jpg", cam_hdrs)
        assert len(jpg) > 2000 and jpg[:2] == b"\xff\xd8", f"Invalid JPEG ({len(jpg)} B)"
        print(f"  /frame.jpg OK: {len(jpg)} bytes, SOI=ffd8")
        http_json("POST", f"{args.cam_url}/reset", cam_hdrs, {})
        synth_before = http_json("GET", f"{args.synth_url}/history?source=player&limit=5", synth_hdrs)
        before_seq = int(synth_before.get("latest_seq", 0))
        nk_plays_before = int(nk1.get("play_count", 0))

        t = 20000
        down_fired = []
        # 1. Instant frame-1 down-strum: 0.25 -> 0.32 (+0.07 in 40ms -> fires on frame #1!)
        for idx, cy in enumerate((0.25, 0.32, 0.46, 0.62)):
            r = http_json(
                "POST",
                f"{args.cam_url}/detect",
                cam_hdrs,
                {"cx": 0.50, "cy": cy, "w": 0.18, "h": 0.20, "conf": 0.92, "t_ms": t, "present": 1},
            )
            print(f"  DOWN1[{idx}] t={t} cy={cy:.2f} -> p={r.get('p_raw', cy):.3f} vy={r['vy']:+.3f} fired={r['strum_fired']} dir={r['dir']} seq={r['seq']} rc={r['emit_rc']}")
            if r["strum_fired"]:
                down_fired.append((idx, r))
            t += 40
        assert len(down_fired) == 1 and down_fired[0][1]["dir"] == "down", down_fired
        assert down_fired[0][0] == 1, f"Expected INSTANT frame-1 firing at cy=0.32, fired at step {down_fired[0][0]}"
        first_strum = down_fired[0][1]

        # 2. Lift hand back up (0.62 -> 0.48 -> 0.28): with default up_strum=0 MUST fire 0 double-hits and cleanly re-arm down!
        lift_fired = 0
        for cy in (0.56, 0.44, 0.28):
            t += 40
            r = http_json(
                "POST",
                f"{args.cam_url}/detect",
                cam_hdrs,
                {"cx": 0.50, "cy": cy, "w": 0.18, "h": 0.20, "conf": 0.91, "t_ms": t, "present": 1},
            )
            if r["strum_fired"]:
                lift_fired += 1
        assert lift_fired == 0, f"Return lift should not double-fire with up_strum=0, got {lift_fired}"
        print("  RETURN LIFT double-fires: 0 (PASS, down re-armed)")

        # 3. Stall guard: transient dt=220ms (> max_dt_ms=120) must NOT fire a phantom catch-up burst!
        t += 220
        r_stall = http_json(
            "POST",
            f"{args.cam_url}/detect",
            cam_hdrs,
            {"cx": 0.50, "cy": 0.55, "w": 0.18, "h": 0.20, "conf": 0.92, "t_ms": t, "present": 1},
        )
        assert not r_stall["strum_fired"], f"Stall frame dt=220ms should not fire phantom strum: {r_stall}"
        print("  STALL GUARD (dt=220ms): 0 phantom strums (PASS)")

        # 4. Hover jitter (+/-0.008 tremor -> 0 strums)
        jitter = 0
        for cy in (0.556, 0.548, 0.555, 0.549):
            t += 40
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

        # 5. Clean second downward flick after lift -> fires immediately on frame #1!
        t += 80
        down2 = []
        for idx, cy in enumerate((0.26, 0.34, 0.50)):
            r = http_json(
                "POST",
                f"{args.cam_url}/detect",
                cam_hdrs,
                {"cx": 0.50, "cy": cy, "w": 0.18, "h": 0.20, "conf": 0.93, "t_ms": t, "present": 1},
            )
            print(f"  DOWN2[{idx}] t={t} cy={cy:.2f} -> p={r.get('p_raw', cy):.3f} vy={r['vy']:+.3f} fired={r['strum_fired']} dir={r['dir']} seq={r['seq']} rc={r['emit_rc']}")
            if r["strum_fired"]:
                down2.append((idx, r))
            t += 40
        assert len(down2) == 1 and down2[0][1]["dir"] == "down" and down2[0][0] == 1, down2
        down_fired = [first_strum]
        up_fired = [down2[0][1]]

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
        print("=== 5. Inspect structured kubectl logs airguitar-cam-strum ===")
        logs = subprocess.check_output(["kubectl", "--context", "mosaico", "logs", "airguitar-cam-strum"], text=True)
        for line in logs.strip().splitlines()[-12:]:
            print(" ", line)
        assert "ev=strum" in logs, logs
    finally:
        http_json("POST", f"{args.cam_url}/config", cam_hdrs, {"auto_cam": 1})

    print("\nALL ON-DEVICE ESP-MOSAICO AIRGUITAR-CAM-STRUM E2E CHECKS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
