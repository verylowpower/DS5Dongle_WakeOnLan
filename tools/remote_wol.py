#!/usr/bin/env python3
"""
Zero-dependency remote Wake-on-LAN & status CLI for DS5Dongle Pico 2 W over MQTT.

Configuration:
  Create `tools/wol_secrets.json` (gitignored) or set environment variables
  `WOL_MQTT_TOPIC_PREFIX` and `WOL_MQTT_CMD_PASS`.

Usage:
  python tools/remote_wol.py wake                      # Trigger Wake-on-LAN + USB Wake
  python tools/remote_wol.py wake AA:BB:CC:DD:EE:FF    # Also wake a specific MAC
  python tools/remote_wol.py ping                      # Query Pico 2 W online status & WAN IP
  python tools/remote_wol.py wanip                     # Alias for ping (returns WAN IP)
"""
import json
import os
import pathlib
import socket
import struct
import sys
import time
import uuid


def load_config():
    cfg = {
        "broker_primary": "broker.emqx.io",
        "broker_backup": "broker.hivemq.com",
        "port": 1883,
        "topic_prefix": os.environ.get("WOL_MQTT_TOPIC_PREFIX", ""),
        "cmd_pass": os.environ.get("WOL_MQTT_CMD_PASS", ""),
    }
    secrets_path = pathlib.Path(__file__).with_name("wol_secrets.json")
    if secrets_path.exists():
        with secrets_path.open("r", encoding="utf-8") as f:
            cfg.update(json.load(f))
    if not cfg["topic_prefix"]:
        print(
            "Error: Missing MQTT topic prefix. Create tools/wol_secrets.json "
            "or set WOL_MQTT_TOPIC_PREFIX environment variable.",
            file=sys.stderr,
        )
        sys.exit(2)
    return cfg


def encode_varlen(x: int) -> bytes:
    out = bytearray()
    while True:
        b = x & 0x7F
        x >>= 7
        if x > 0:
            b |= 0x80
        out.append(b)
        if x == 0:
            break
    return bytes(out)


def encode_str(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack("!H", len(b)) + b


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("Disconnected")
        buf.extend(chunk)
    return bytes(buf)


def recv_packet(sock: socket.socket):
    first = recv_exact(sock, 1)[0]
    mult, rem_len = 1, 0
    while True:
        b = recv_exact(sock, 1)[0]
        rem_len += (b & 0x7F) * mult
        if (b & 0x80) == 0:
            break
        mult *= 128
    body = recv_exact(sock, rem_len) if rem_len else b""
    return first, body


def format_payload(cmd: str, extra_args: list[str], cmd_pass: str) -> tuple[str, str]:
    verb = cmd.strip()
    extra = " ".join(extra_args).strip()
    if ":" not in verb and verb.lower() in ("wake", "ping", "wanip", "ip") and cmd_pass:
        payload = f"{verb}:{cmd_pass}"
        if extra:
            payload = f"{payload} {extra}"
        label = f"authenticated '{verb}'" + (f" ({extra})" if extra else "")
        return payload, label
    payload = f"{verb} {extra}".strip() if extra else verb
    return payload, f"'{verb}'"


def run_cmd(cmd: str, extra_args: list[str]):
    cfg = load_config()
    topic_base = cfg["topic_prefix"].rstrip("/")
    topic_cmd = f"{topic_base}/cmd"
    topic_sub = f"{topic_base}/#"
    port = int(cfg["port"])
    brokers = [(cfg["broker_primary"], port), (cfg["broker_backup"], port)]
    payload, cmd_label = format_payload(cmd, extra_args, cfg.get("cmd_pass", ""))

    for host, bport in brokers:
        try:
            print(f"[*] Connecting to MQTT broker {host}:{bport} ...")
            sock = socket.create_connection((host, bport), timeout=6)
            cid = f"wol-cli-{uuid.uuid4().hex[:8]}"
            vh = encode_str("MQTT") + bytes([4, 0x02]) + struct.pack("!H", 20)
            body = vh + encode_str(cid)
            sock.sendall(bytes([0x10]) + encode_varlen(len(body)) + body)
            hdr, cbody = recv_packet(sock)
            if (hdr >> 4) != 2 or cbody[1] != 0:
                sock.close()
                continue

            sub_body = struct.pack("!H", 1) + encode_str(topic_sub) + bytes([0])
            sock.sendall(bytes([0x82]) + encode_varlen(len(sub_body)) + sub_body)

            pub_body = encode_str(topic_cmd) + payload.encode("utf-8")
            sock.sendall(bytes([0x30]) + encode_varlen(len(pub_body)) + pub_body)
            print(f"[+] Sending {cmd_label} -> {topic_cmd}. Waiting for Pico 2 W reply...")

            sock.settimeout(10.0)
            deadline = time.time() + 10.0
            got_reply = False
            while time.time() < deadline:
                hdr, pbody = recv_packet(sock)
                if (hdr >> 4) == 3:
                    tlen = struct.unpack("!H", pbody[:2])[0]
                    topic = pbody[2 : 2 + tlen].decode("utf-8", errors="replace")
                    off = 2 + tlen + (2 if ((hdr >> 1) & 0x03) else 0)
                    msg = pbody[off:].decode("utf-8", errors="replace")
                    if topic != topic_cmd:
                        print(f"    [{topic}] {msg}")
                    if topic.endswith("/status"):
                        got_reply = True
                        break
            sock.close()
            if got_reply:
                return 0
        except Exception as e:
            print(f"[!] {host}: {e}")

    print("[!] No live reply from Pico 2 W yet (check USB standby power and 2.4 GHz WiFi).")
    return 1


if __name__ == "__main__":
    action = sys.argv[1] if len(sys.argv) > 1 else "wake"
    extra = sys.argv[2:] if len(sys.argv) > 2 else []
    sys.exit(run_cmd(action, extra))
