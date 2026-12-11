"""Shared parts of the http MPEG-TS tests (fake_range.py, live_preroll.py,
trick_play.py): the test TS and a loopback server that sends data from
before the range asked for."""

import http.server
import math
import re
import struct

import integration

HONEST_TAIL = 300000  # bytes at the end answered right (the duration)


def make_ts(ffmpeg, root, seconds):
    """a TS of seconds: 64x64 MPEG-2 video at 25 fps with a keyframe every
    second, AAC stereo sine; returns its bytes"""
    video = root / "video.yuv"
    with video.open("wb") as stream:
        for frame in range(25 * seconds):
            stream.write(bytes(16 + (i * 17 + frame * 11) % 220 for i in range(4096)))
            stream.write(bytes([128]) * 2048)
    samples = b"".join(struct.pack("<hh", int(8000 * math.sin(i * math.pi / 48)),
                                   int(8000 * math.sin(i * math.pi / 48))) for i in range(96))
    (root / "audio.pcm").write_bytes(samples * (500 * (seconds + 2)))
    media = root / "media.ts"
    integration.run(ffmpeg, "-y", "-f", "rawvideo", "-pixel_format", "yuv420p", "-video_size", "64x64",
                    "-framerate", "25", "-i", str(video), "-f", "s16le", "-ar", "48000", "-ac", "2",
                    "-i", str(root / "audio.pcm"), "-map", "0:v", "-map", "1:a", "-t", str(seconds),
                    "-c:v", "mpeg2video", "-g", "25", "-c:a", "aac", "-f", "mpegts", str(media))
    return media.read_bytes()


def make_fake_range_handler(data, ranges, seconds, block_seconds=15, state=None):
    """an http server that answers a Range with 206 and the Content-Range
    asked for, but sends from the start of the block_seconds block the range
    falls in, as many bytes as asked (an Xtream catch-up server sends from
    the start of the minute); the last HONEST_TAIL bytes right. data is a
    TS of seconds; the start of every range goes to ranges. With state, it
    lies only while state["lie"] is true."""
    block = len(data) * block_seconds // seconds // 188 * 188

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def do_GET(self):
            start, end = 0, len(data) - 1
            match = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
            if match:
                start = int(match.group(1))
                if match.group(2):
                    end = min(int(match.group(2)), end)
            ranges.append(start)
            if start >= len(data):
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{len(data)}")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            length = end - start + 1
            lie = state is None or state["lie"]
            # the lie: the bytes from the start of the block
            sent = start if not lie or start >= len(data) - HONEST_TAIL else start - start % block
            self.send_response(206)
            self.send_header("Content-Type", "video/mp2t")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
            self.send_header("Content-Length", str(length))
            self.end_headers()
            try:
                self.wfile.write(data[sent:sent + length])
            except (BrokenPipeError, ConnectionResetError):
                pass
    return Handler
