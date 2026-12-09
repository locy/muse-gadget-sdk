#!/usr/bin/env python3
"""經 USB 序列埠把本機檔案寫進 MeowKit 的 microSD（大小＋CRC32 驗證後才改名生效）。

用法：python3 sdput.py <本機檔> <SD 相對路徑> [--port /dev/ttyACM0]
--port 可給序列埠裝置、pyserial URL（如 rfc2217://host:4103），或純數字＝本機 RFC2217 埠號。
韌體端指令見 main/sdk_token_console.c（>sdopen / >sdput / >sdclose）。
"""
import argparse
import base64
import re
import sys
import time
import zlib

import serial

CHUNK = 720  # base64 後 960 字，加前綴仍小於韌體的 1024 行長上限
REPLY = re.compile(rb"@sd (ok|error) ?([a-z]*) ?(\d+)")


def send(s: serial.Serial, line: str, timeout: float = 5.0) -> tuple[str, str, int]:
    s.write((">" + line + "\n").encode())
    s.flush()
    buf = b""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        buf += s.read(512)
        m = REPLY.search(buf)
        if m:
            return m.group(1).decode(), m.group(2).decode(), int(m.group(3))
    raise TimeoutError(f"no @sd reply to {line[:20]}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("dst")
    ap.add_argument("--port", default="/dev/ttyACM0", help="serial device, pyserial URL, or a local RFC2217 port number")
    a = ap.parse_args()
    data = open(a.src, "rb").read()

    url = f"rfc2217://127.0.0.1:{a.port}" if a.port.isdigit() else a.port
    s = serial.serial_for_url(url, do_not_open=True, timeout=0.05)
    s.dtr = False  # 不要觸發重開或下載模式
    s.rts = False
    s.open()
    try:
        st, why, _ = send(s, f"sdopen={a.dst}")
        if st != "ok":
            print(f"open failed: {why}", file=sys.stderr)
            return 1
        off = 0
        t0 = time.monotonic()
        while off < len(data):
            chunk = data[off:off + CHUNK]
            st, why, n = send(s, f"sdput={off}:{base64.b64encode(chunk).decode()}")
            if st != "ok" or n != off + len(chunk):
                print(f"put failed at {off}: {why} {n}", file=sys.stderr)
                return 1
            off = n
            if off // CHUNK % 100 == 0 or off == len(data):
                rate = off / max(time.monotonic() - t0, 0.001) / 1024
                print(f"{off}/{len(data)} bytes ({off * 100 // len(data)}%) {rate:.1f} KB/s", flush=True)
        crc = zlib.crc32(data) & 0xFFFFFFFF
        st, why, n = send(s, f"sdclose={len(data)}:{crc:08x}", timeout=10)
        if st != "ok":
            print(f"close failed: {why} {n:08x} (want {crc:08x})", file=sys.stderr)
            return 1
        print(f"done: /sdcard/{a.dst} {n} bytes crc32 {crc:08x}")
        return 0
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())
