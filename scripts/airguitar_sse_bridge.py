#!/usr/bin/env python3
"""Bridge Mosaico Ingress SSE (/airguitar/events) -> local Mac kube32-sim K32C UDP (127.0.0.1:7400).

Used when Guest Wi-Fi enforces AP client isolation so Mac connects to Mosaico over
kube32_serial_gateway.py (127.0.0.1:6443 API, 127.0.0.1:18080 Ingress).
"""
import argparse
import json
import socket
import struct
import sys
import time
import urllib.request


K32C_MAGIC = 0x4332334B
K32C_VERSION = 0x01
K32C_FLAG_FIRST_FRAG = 0x02
K32C_FLAG_LAST_FRAG = 0x04


def fnv1a_32(data: bytes) -> int:
    h = 0x811C9DC5
    for b in data:
        h ^= b
        h = (h * 0x01000193) & 0xFFFFFFFF
    return h


def crc16_ccitt(data: bytes, init: int = 0xFFFF) -> int:
    crc = init
    for b in data:
        crc ^= (b << 8)
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def make_k32c_frame(topic: str, payload: bytes, seq: int, sender: str = "sse-bridge") -> bytes:
    hdr = struct.pack(
        "<IBBHIIIBBH",
        K32C_MAGIC,
        K32C_VERSION,
        K32C_FLAG_FIRST_FRAG | K32C_FLAG_LAST_FRAG,
        seq & 0xFFFF,
        fnv1a_32(topic.encode("utf-8")),
        fnv1a_32(sender.encode("utf-8")),
        0,
        0,
        1,
        len(payload),
    )
    body = hdr + payload
    crc = crc16_ccitt(body)
    return body + struct.pack("<H", crc)


def classify_topic(payload_str: str):
    try:
        obj = json.loads(payload_str)
    except Exception:
        return None
    if not isinstance(obj, dict):
        return None
    inst = obj.get("inst")
    if inst == "shaker":
        return "airguitar.shaker"
    if inst == "keys":
        return "airguitar.keys"
    if inst == "drums":
        return "airguitar.drums"
    if "act" in obj:
        return "airguitar.control"
    if "t_atom" in obj and "t_mos" in obj:
        return "airguitar.play"
    if "t_mos" in obj:
        return "airguitar.state"
    if "t_atom" in obj:
        return "airguitar.strum"
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sse-url", default="http://127.0.0.1:18080/airguitar/events")
    ap.add_argument("--udp-host", default="127.0.0.1")
    ap.add_argument("--udp-port", type=int, default=7400)
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    seq = 1
    print(f"[sse-bridge] {args.sse_url} -> udp://{args.udp_host}:{args.udp_port}", flush=True)

    while True:
        try:
            req = urllib.request.Request(args.sse_url, headers={"Accept": "text/event-stream"})
            with urllib.request.urlopen(req, timeout=30) as resp:
                print(f"[sse-bridge] connected (HTTP {resp.status})", flush=True)
                for raw in resp:
                    line = raw.decode("utf-8", errors="replace").strip()
                    if not line.startswith("data:"):
                        continue
                    data_str = line[5:].strip()
                    if not data_str:
                        continue
                    topic = classify_topic(data_str)
                    if not topic:
                        continue
                    payload = data_str.encode("utf-8")
                    if len(payload) > 224:
                        continue
                    frame = make_k32c_frame(topic, payload, seq)
                    seq += 1
                    sock.sendto(frame, (args.udp_host, args.udp_port))
                    print(f"[sse-bridge] -> {topic} ({len(payload)}B): {data_str}", flush=True)
        except Exception as e:
            print(f"[sse-bridge] reconnecting after error: {e}", flush=True)
            time.sleep(1.5)


if __name__ == "__main__":
    sys.exit(main())
