#!/usr/bin/env python3
"""Bridge Mosaico Ingress SSE (/airguitar/events) -> local Mac kube32-sim K32C UDP (127.0.0.1:7400).

Used when Guest Wi-Fi enforces AP client isolation so Mac connects to Mosaico over
kube32_serial_gateway.py (127.0.0.1:6443 API, 127.0.0.1:18080 Ingress).

Reads SSE over an unbuffered raw TCP socket with TCP_NODELAY=1 so every event
frame is forwarded to local UDP with sub-millisecond bridge latency.
By default, `airguitar.strum` is NOT forwarded (so `airguitar.play` latched by
`airguitar-neck` is the sole Mac guitar trigger, preventing dual-path fallback
chunking). Pass `--forward-strum` to opt in when running without `airguitar-neck`.
"""
import argparse
import json
import socket
import struct
import sys
import time
from urllib.parse import urlparse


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


def iter_sse_lines(sse_url: str, timeout: float = 30.0):
    """Yield decoded SSE lines immediately from an unbuffered TCP_NODELAY socket."""
    u = urlparse(sse_url)
    host = u.hostname or "127.0.0.1"
    port = u.port or (443 if u.scheme == "https" else 80)
    path = u.path or "/"
    if u.query:
        path = f"{path}?{u.query}"

    s = socket.create_connection((host, port), timeout=timeout)
    try:
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.settimeout(timeout)
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Accept: text/event-stream\r\n"
            f"Cache-Control: no-cache\r\n"
            f"Connection: keep-alive\r\n\r\n"
        )
        s.sendall(req.encode("ascii"))

        buf = bytearray()
        # Read HTTP response headers
        while True:
            sep = buf.find(b"\r\n\r\n")
            if sep != -1:
                header_bytes = bytes(buf[:sep])
                del buf[: sep + 4]
                break
            chunk = s.recv(4096)
            if not chunk:
                raise ConnectionError("EOF while reading HTTP response headers")
            buf.extend(chunk)

        header_lines = header_bytes.decode("iso-8859-1", errors="replace").split("\r\n")
        status_line = header_lines[0] if header_lines else ""
        parts = status_line.split(" ", 2)
        status_code = int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 0
        if status_code != 200:
            raise ConnectionError(f"unexpected HTTP status: {status_line}")

        chunked = False
        for h in header_lines[1:]:
            if ":" in h:
                k, v = h.split(":", 1)
                if k.strip().lower() == "transfer-encoding" and "chunked" in v.lower():
                    chunked = True

        print(
            f"[sse-bridge] connected (HTTP {status_code}, chunked={chunked}, tcp_nodelay=1)",
            flush=True,
        )

        # Decode stream immediately on every recv() without stdio/urllib buffering
        line_buf = bytearray()
        chunk_rem = -1  # -1 = awaiting chunk size line, -2 = awaiting trailing CRLF after chunk
        eof = False

        while True:
            if not chunked:
                if buf:
                    line_buf.extend(buf)
                    buf.clear()
            else:
                while True:
                    if chunk_rem == -1:
                        nl = buf.find(b"\r\n")
                        if nl == -1:
                            break
                        size_str = buf[:nl].split(b";", 1)[0].strip()
                        del buf[: nl + 2]
                        if not size_str:
                            continue
                        chunk_rem = int(size_str, 16)
                        if chunk_rem == 0:
                            eof = True
                            break
                    elif chunk_rem == -2:
                        if len(buf) < 2:
                            break
                        del buf[:2]
                        chunk_rem = -1
                    else:
                        if not buf:
                            break
                        take = min(len(buf), chunk_rem)
                        line_buf.extend(buf[:take])
                        del buf[:take]
                        chunk_rem -= take
                        if chunk_rem == 0:
                            chunk_rem = -2

            while True:
                nl = line_buf.find(b"\n")
                if nl == -1:
                    break
                raw_line = bytes(line_buf[:nl])
                del line_buf[: nl + 1]
                yield raw_line.decode("utf-8", errors="replace").strip()

            if eof:
                return

            data = s.recv(4096)
            if not data:
                return
            buf.extend(data)
    finally:
        try:
            s.close()
        except Exception:
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sse-url", default="http://127.0.0.1:18080/airguitar/events")
    ap.add_argument("--udp-host", default="127.0.0.1")
    ap.add_argument("--udp-port", type=int, default=7400)
    ap.add_argument(
        "--forward-strum",
        action="store_true",
        help="Also forward raw airguitar.strum events (off by default to avoid dual-path fallback chunking)",
    )
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    seq = 1
    print(
        f"[sse-bridge] {args.sse_url} -> udp://{args.udp_host}:{args.udp_port} "
        f"(forward_strum={args.forward_strum})",
        flush=True,
    )

    while True:
        try:
            for line in iter_sse_lines(args.sse_url, timeout=30.0):
                if not line.startswith("data:"):
                    continue
                data_str = line[5:].strip()
                if not data_str:
                    continue
                topic = classify_topic(data_str)
                if not topic:
                    continue
                if topic == "airguitar.strum" and not args.forward_strum:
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
            time.sleep(1.0)


if __name__ == "__main__":
    sys.exit(main())
