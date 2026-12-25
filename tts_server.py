#!/usr/bin/env python3
"""EdgeTTS HTTP service for the 1.54 Muse board.
GET /tts?text=...  -> MP3 (zh-TW-HsiaoChenNeural, rate +25%, pitch unchanged)
GET /health        -> ok
Binds 0.0.0.0:8765 (LAN only in practice; Mac Wi-Fi 10.210.240.70).
"""
import asyncio
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

import edge_tts

VOICE = "zh-TW-HsiaoChenNeural"
RATE = "+25%"
PORT = 8765


async def synth(text: str) -> bytes:
    comm = edge_tts.Communicate(text, VOICE, rate=RATE)
    out = bytearray()
    async for chunk in comm.stream():
        if chunk["type"] == "audio":
            out += chunk["data"]
    return bytes(out)


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        u = urlparse(self.path)
        if u.path == "/health":
            body = b"ok"
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if u.path != "/tts":
            self.send_error(404)
            return
        text = parse_qs(u.query).get("text", [""])[0].strip()
        if not text:
            self.send_error(400, "missing text")
            return
        try:
            mp3 = asyncio.run(synth(text[:500]))
        except Exception as e:  # noqa: BLE001
            self.send_error(502, f"edge-tts failed: {e}")
            return
        if not mp3:
            self.send_error(502, "empty audio")
            return
        self.send_response(200)
        self.send_header("Content-Type", "audio/mpeg")
        self.send_header("Content-Length", str(len(mp3)))
        self.end_headers()
        self.wfile.write(mp3)

    def log_message(self, fmt, *args):
        print("%s - %s" % (self.address_string(), fmt % args), flush=True)


if __name__ == "__main__":
    print(f"edge-tts server on :{PORT} voice={VOICE} rate={RATE}", flush=True)
    ThreadingHTTPServer(("0.0.0.0", PORT), Handler).serve_forever()
