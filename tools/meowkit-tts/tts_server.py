#!/usr/bin/env python3
"""MeowKit 的 Muse 語音回覆用 TTS：POST 文字（UTF-8 純文字），回傳 MP3 串流（EdgeTTS）。

推播：POST /say（Bearer token）排進佇列，裝置用 GET /say/poll（?wait=秒，0＝立刻回）取走後唸出；
裝置在 NAT 後面、伺服器連不進去時也能用。

用法：python tts_server.py [--host 0.0.0.0] [--port 8005] [--voice zh-TW-HsiaoChenNeural]
      [--say-token TOKEN] [--log-file logs/tts.log]
設定優先順序：CLI > 環境變數（TTS_HOST/TTS_PORT/TTS_VOICE/SAY_TOKEN/LOG_FILE）> 預設值。
SAY_TOKEN 沒設就不開 /say、/tts 不驗證；設了則 /tts、/say、/say/poll 都要 Bearer token。
"""
from __future__ import annotations

import argparse
import asyncio
import hmac
import json
import queue
from urllib.parse import parse_qs, urlsplit
import logging
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from logging.handlers import RotatingFileHandler

import edge_tts

__version__ = "1.3.0"
MAX_TEXT = 8000   # 位元組；Muse 一則回覆的文字上限是 32 KB，唸太長也沒意義
SAY_MAX = 1000
POLL_WAIT_S = 25

log = logging.getLogger("meowkit-tts")


def make_handler(voice: str, say_token: str) -> type[BaseHTTPRequestHandler]:
    says: queue.Queue[str] = queue.Queue(maxsize=20)

    class Handler(BaseHTTPRequestHandler):
        server_version = f"meowkit-tts/{__version__}"

        def _json(self, status: int, obj: dict[str, object]) -> None:
            body = json.dumps(obj, ensure_ascii=False).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _fail(self, status: int, code: str, message: str) -> None:
            self._json(status, {"success": False, "error": {"code": code, "message": message}})

        def _authorized(self) -> bool:
            got = self.headers.get("Authorization", "")
            return bool(say_token) and hmac.compare_digest(got, f"Bearer {say_token}")

        def _say_post(self) -> None:
            if not self._authorized():
                self._fail(401, "unauthorized", "missing or wrong bearer token")
                return
            length = int(self.headers.get("Content-Length") or 0)
            text = self.rfile.read(length).decode("utf-8", "replace").strip() if 0 < length <= SAY_MAX else ""
            if not text:
                self._fail(422, "invalid_text", f"text must be 1-{SAY_MAX} bytes")
                return
            try:
                says.put_nowait(text)
            except queue.Full:
                self._fail(429, "queue_full", "too many messages waiting for the device")
                return
            log.info("say queued (%d chars, %d waiting)", len(text), says.qsize())
            self._json(202, {"success": True, "waiting": says.qsize()})

        def _say_poll(self, query: str) -> None:
            if not self._authorized():
                self._fail(401, "unauthorized", "missing or wrong bearer token")
                return
            try:
                wait = min(max(float(parse_qs(query).get("wait", [POLL_WAIT_S])[0]), 0.0), POLL_WAIT_S)
            except ValueError:
                wait = POLL_WAIT_S
            try:
                text = says.get(timeout=wait) if wait else says.get_nowait()
            except queue.Empty:
                self.send_response(204)
                self.end_headers()
                return
            body = text.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, fmt: str, *args: object) -> None:
            msg = fmt % args
            if "/say/poll" in msg and '" 204 ' in msg:
                return   # 裝置每 5 秒問一次，沒訊息的不記
            log.info("%s %s", self.address_string(), msg)

        def do_GET(self) -> None:
            url = urlsplit(self.path)
            if url.path == "/say/poll":
                self._say_poll(url.query)
                return
            if self.path != "/version":
                self.send_error(404)
                return
            body = f'{{"version": "{__version__}", "voice": "{voice}"}}'.encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self) -> None:
            if self.path == "/say":
                self._say_post()
                return
            if self.path != "/tts":
                self.send_error(404)
                return
            if say_token and not self._authorized():   # 有設 token 就連 /tts 一起保護（可經 Cloudflare 公開）
                self._fail(401, "unauthorized", "missing or wrong bearer token")
                return
            length = int(self.headers.get("Content-Length") or 0)
            if length <= 0 or length > MAX_TEXT:
                self.send_error(422, "text: 1-%d bytes" % MAX_TEXT)
                return
            text = self.rfile.read(length).decode("utf-8", "replace").strip()
            if not text:
                self.send_error(422, "empty text")
                return
            self.send_response(200)
            self.send_header("Content-Type", "audio/mpeg")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("X-Version", __version__)
            self.end_headers()
            sent = 0
            try:
                sent = asyncio.run(self._stream(text))
                self.wfile.write(b"0\r\n\r\n")
            except (BrokenPipeError, ConnectionResetError):
                log.info("client went away after %d bytes", sent)
                return
            except Exception:   # EdgeTTS 連線失敗等：記錄後結束 chunked，裝置會改回只顯示文字
                log.exception("synthesis failed after %d bytes", sent)
                try:
                    self.wfile.write(b"0\r\n\r\n")
                except OSError as e:
                    log.info("could not close the response: %s", e)
                return
            log.info("spoke %d chars as %d bytes", len(text), sent)

        async def _stream(self, text: str) -> int:
            sent = 0
            async for chunk in edge_tts.Communicate(text, voice).stream():
                if chunk["type"] == "audio":
                    data = chunk["data"]
                    self.wfile.write(b"%x\r\n%s\r\n" % (len(data), data))
                    self.wfile.flush()
                    sent += len(data)
            return sent

    return Handler


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("-v", "--version", action="version", version=__version__)
    p.add_argument("--host", default=os.environ.get("TTS_HOST", "0.0.0.0"))
    p.add_argument("--port", type=int, default=int(os.environ.get("TTS_PORT", "8005")))
    p.add_argument("--voice", default=os.environ.get("TTS_VOICE", "zh-TW-HsiaoChenNeural"))
    p.add_argument("--say-token", default=os.environ.get("SAY_TOKEN", ""), help="bearer token for /say (empty: off)")
    p.add_argument("--log-file", default=os.environ.get("LOG_FILE", "logs/tts.log"))
    a = p.parse_args()
    os.makedirs(os.path.dirname(a.log_file) or ".", exist_ok=True)
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s %(levelname)s %(message)s",
        handlers=[RotatingFileHandler(a.log_file, maxBytes=1_000_000, backupCount=3), logging.StreamHandler(sys.stderr)],
    )
    log.info("meowkit-tts %s on %s:%d, voice %s, /say %s", __version__, a.host, a.port, a.voice,
             "on" if a.say_token else "off")
    ThreadingHTTPServer((a.host, a.port), make_handler(a.voice, a.say_token)).serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main())
