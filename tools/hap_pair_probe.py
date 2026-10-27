#!/usr/bin/env python3
"""Host-side HAP pair-setup probe for szpi_hmi_demo.

Speaks RTSP POST /pair-setup to the board and performs the same SRP-6a
(SHA-512, 3072-bit group) as components/airplay_esp32/src/hap/srp.c.
With --flags 0 it also performs M5/M6 (Ed25519 controller key, accessory
signature), so both the AirPlay transient path and the Home App
non-transient path can be checked without an iPhone.

Requires: `cryptography` (the ESP-IDF python env has it) and optionally
`pyserial` for the device-log tail.

Examples:
  python tools/hap_pair_probe.py --flags 0x10          # AirPlay transient
  python tools/hap_pair_probe.py --flags 0             # Home App M1..M6
  python tools/hap_pair_probe.py --no-serial --host 192.168.0.3
"""
import argparse
import hashlib
import os
import re
import socket
import sys
import threading
import time
from pathlib import Path

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import (
    Ed25519PrivateKey,
    Ed25519PublicKey,
)
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "components/airplay_esp32/src/hap/srp.c"

H = lambda b: hashlib.sha512(b).digest()
PAD = lambda n: n.to_bytes(384, "big")
G = 5


def load_group():
    text = SRC.read_text(encoding="utf-8")
    m = re.search(r"srp_N\[\]\s*=\s*\{(.*?)\};", text, re.S)
    if not m:
        raise RuntimeError(f"cannot find srp_N in {SRC}")
    raw = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1)))
    return int.from_bytes(raw, "big")


N = load_group()


def tlv(t, v):
    if isinstance(v, int):
        v = bytes([v])
    out = b""
    while v:
        chunk, v = v[:255], v[255:]
        out += bytes([t, len(chunk)]) + chunk
    if not out:
        out = bytes([t, 0])
    return out


def parse_tlv(data):
    out = {}
    i = 0
    while i + 2 <= len(data):
        t, ln = data[i], data[i + 1]
        out[t] = out.get(t, b"") + data[i + 2:i + 2 + ln]
        i += 2 + ln
    return out


def recv_msg(sock):
    buf = b""
    while b"\r\n\r\n" not in buf:
        d = sock.recv(4096)
        if not d:
            raise RuntimeError("connection closed")
        buf += d
    head, body = buf.split(b"\r\n\r\n", 1)
    clen = 0
    for line in head.decode("latin1").split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1].strip())
    while len(body) < clen:
        body += sock.recv(4096)
    return head.decode("latin1").split("\r\n")[0], body[:clen]


def post(sock, cseq, body):
    req = (f"POST /pair-setup RTSP/1.0\r\nCSeq: {cseq}\r\n"
           f"Content-Type: application/x-apple-binary-plist\r\n"
           f"Content-Length: {len(body)}\r\n\r\n").encode() + body
    sock.sendall(req)
    return recv_msg(sock)


def srp_client(salt, B, password=b"3939"):
    a = int.from_bytes(os.urandom(32), "big")
    A = pow(G, a, N)
    x = int.from_bytes(H(salt + H(b"Pair-Setup:" + password)), "big")
    k = int.from_bytes(H(PAD(N) + PAD(G)), "big")
    u = int.from_bytes(H(PAD(A) + PAD(B)), "big")
    S = pow((B - k * pow(G, x, N)) % N, a + u * x, N)
    K = H(PAD(S))
    hN, hg = H(PAD(N)), H(bytes([G]))   # H(g) is the 1-byte form
    M1 = H(bytes(x ^ y for x, y in zip(hN, hg)) + H(b"Pair-Setup") + salt +
           PAD(A) + PAD(B) + K)
    M2 = H(PAD(A) + M1 + K)
    return A, M1, M2, K


def hkdf(salt, info, ikm, length=32):
    return HKDF(algorithm=hashes.SHA512(), length=length, salt=salt,
                info=info).derive(ikm)


def do_m5(sock, K):
    setup_key = hkdf(b"Pair-Setup-Encrypt-Salt", b"Pair-Setup-Encrypt-Info", K)
    priv = Ed25519PrivateKey.generate()
    pub = priv.public_key().public_bytes(serialization.Encoding.Raw,
                                         serialization.PublicFormat.Raw)
    cid = b"host-test-controller"
    cx = hkdf(b"Pair-Setup-Controller-Sign-Salt",
              b"Pair-Setup-Controller-Sign-Info", K)
    sig = priv.sign(cx + cid + pub)
    sub = tlv(0x01, cid) + tlv(0x03, pub) + tlv(0x0A, sig)
    enc = ChaCha20Poly1305(setup_key).encrypt(
        b"\x00\x00\x00\x00PS-Msg05", sub, None)
    m5 = tlv(0x06, 5) + tlv(0x05, enc)
    print(f"-> M5 encrypted={len(enc)} B")
    status, body = post(sock, 3, m5)
    print(f"<- {status} body={len(body)} B raw={body[:12].hex()}")
    m6 = parse_tlv(body)
    if 0x07 in m6:
        print("M6 ERROR TLV:", m6[0x07].hex())
        return False
    if m6.get(0x06) != b"\x06" or 0x05 not in m6:
        print("M6 unexpected TLV:", {k: v.hex() for k, v in m6.items()})
        return False
    dec = ChaCha20Poly1305(setup_key).decrypt(
        b"\x00\x00\x00\x00PS-Msg06", m6[0x05], None)
    sub6 = parse_tlv(dec)
    acc_id, acc_pub, acc_sig = sub6[0x01], sub6[0x03], sub6[0x0A]
    ax = hkdf(b"Pair-Setup-Accessory-Sign-Salt",
              b"Pair-Setup-Accessory-Sign-Info", K)
    Ed25519PublicKey.from_public_bytes(acc_pub).verify(
        acc_sig, ax + acc_id + acc_pub)
    print(f"M6 accessory signature OK: id='{acc_id.decode()}' "
          f"LTPK={acc_pub[:4].hex()}...")
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.0.3")
    ap.add_argument("--port", type=int, default=7000)
    ap.add_argument("--serial", default="/dev/cu.usbmodem114301")
    ap.add_argument("--no-serial", action="store_true")
    ap.add_argument("--flags", type=lambda s: int(s, 0), default=0,
                    help="0x10 = transient (AirPlay), 0 = Home App M1..M6")
    args = ap.parse_args()

    serial_lines = []

    def serial_reader():
        try:
            import serial
            s = serial.Serial(args.serial, 115200, timeout=0.2)
            s.setDTR(False)
            s.setRTS(False)
            end = time.time() + 40
            while time.time() < end:
                line = s.readline().decode("utf-8", "replace").rstrip()
                if line:
                    serial_lines.append(line)
            s.close()
        except Exception as e:
            serial_lines.append(f"[serial error] {e}")

    if not args.no_serial:
        threading.Thread(target=serial_reader, daemon=True).start()
        deadline = time.time() + 12
        while time.time() < deadline:
            if any("service ready" in l for l in serial_lines):
                break
            time.sleep(0.2)
        print("device ready, connecting...")

    sock = socket.create_connection((args.host, args.port), timeout=5)
    sock.settimeout(20)

    m1 = tlv(0x00, 0x00) + tlv(0x06, 0x01) + tlv(0x13, args.flags)
    print(f"-> M1 flags=0x{args.flags:02x} ({len(m1)} B)")
    status, body = post(sock, 1, m1)
    print(f"<- {status} body={len(body)} B")
    m2 = parse_tlv(body)
    if 0x07 in m2:
        print("M2 error:", m2[0x07].hex())
        return False
    salt, B = m2[0x02], int.from_bytes(m2[0x03], "big")

    A, M1, M2, K = srp_client(salt, B)
    m3 = tlv(0x06, 0x03) + tlv(0x03, PAD(A)) + tlv(0x04, M1)
    print(f"-> M3 A=384 B proof=64 B")
    status, body = post(sock, 2, m3)
    print(f"<- {status} body={len(body)} B raw={body[:12].hex()}")
    m4 = parse_tlv(body)
    if 0x07 in m4:
        print("M4 ERROR TLV:", m4[0x07].hex())
        ok = False
    elif 0x04 in m4:
        ok = m4[0x04] == M2
        print(f"M4 proof match: {ok}")
    else:
        print("M4 unexpected TLV:", {k: v.hex() for k, v in m4.items()})
        ok = False

    if ok and args.flags == 0:
        ok = do_m5(sock, K)

    sock.close()
    if not args.no_serial:
        time.sleep(1.0)
        print("--- device serial (pairing lines) ---")
        for line in serial_lines:
            if any(k in line for k in ("pair-setup", "M1:", "M3:", "M4:",
                                       "M5", "M6", "srp:", "Client proof",
                                       "hap_setup", "Guru", "panic", "rst:")):
                print(line)
    return ok


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
