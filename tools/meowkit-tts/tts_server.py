#!/usr/bin/env python3
"""MeowKit 的 Muse 語音回覆用 TTS：POST 文字（UTF-8 純文字），回傳 MP3 串流（EdgeTTS）。

用法：python tts_server.py [--host 0.0.0.0] [--port 8005] [--voice zh-TW-HsiaoChenNeural]
      [--log-file logs/tts.log]
設定優先順序：CLI > 環境變數（TTS_HOST/TTS_PORT/TTS_VOICE/LOG_FILE）> 預設值。
"""
from __future__ import annotations

import argparse
import asyncio
import logging
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from logging.handlers import RotatingFileHandler

import edge_tts

__version__ = "1.0.0"
MAX_TEXT = 8000   # 位元組；Muse 一則回覆的文字上限是 32 KB，唸太長也沒意義

log = logging.getLogger("meowkit-tts")


def make_handler(voice: str) -> type[BaseHTTPRequestHandler]:
    class Handler(BaseHTTPRequestHandler):
        server_version = f"meowkit-tts/{__version__}"

        def log_message(self, fmt: str, *args: object) -> None:
            log.info("%s %s", self.address_string(), fmt % args)

        def do_GET(self) -> None:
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
            if self.path != "/tts":
                self.send_error(404)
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
    p.add_argument("--log-file", default=os.environ.get("LOG_FILE", "logs/tts.log"))
    a = p.parse_args()
    os.makedirs(os.path.dirname(a.log_file) or ".", exist_ok=True)
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s %(levelname)s %(message)s",
        handlers=[RotatingFileHandler(a.log_file, maxBytes=1_000_000, backupCount=3), logging.StreamHandler(sys.stderr)],
    )
    log.info("meowkit-tts %s on %s:%d, voice %s", __version__, a.host, a.port, a.voice)
    ThreadingHTTPServer((a.host, a.port), make_handler(a.voice)).serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main())
