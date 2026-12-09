"""The start buffer of a live http MPEG-TS (container/live_preroll.c).

The loopback server sends a TS without a length (a live stream: no duration,
not seekable), paced to real time in lumps of half a second:

real time: no burst at the start. The first packets are held until they
           span 2 s of video, then go to the decoder at once.
burst:     the first 3 s at once, then real time: the buffer is full at
           once, nothing is delayed.
off:       EP3_LIVE_PREROLL_MS=0, the packets go out as they come."""

import argparse
import http.server
import math
import os
from pathlib import Path
import re
import struct
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import integration  # noqa: E402  (Player)

SECONDS = 20
LUMP = 0.5
LINE = re.compile(r"live start buffer: (\d+) ms of media in (\d+) ms, (\d+) packets \(([a-z ]+)\)")


def make_handler(data, burst_seconds):
    rate = len(data) / SECONDS

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.0"

        def log_message(self, *args):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Type", "video/mp2t")
            self.end_headers()
            sent = int(rate * burst_seconds) // 188 * 188
            start = time.monotonic()
            try:
                self.wfile.write(data[:sent])
                while sent < len(data):
                    lump = int(rate * LUMP) // 188 * 188
                    self.wfile.write(data[sent:sent + lump])
                    self.wfile.flush()
                    sent += lump
                    due = start + (sent - int(rate * burst_seconds)) / rate
                    delay = due - time.monotonic()
                    if delay > 0:
                        time.sleep(delay)
            except (BrokenPipeError, ConnectionResetError):
                pass
    return Handler


def play(player_path, url, preroll_ms=None, seconds=6):
    env = dict(os.environ, EP3_FAKE_VIDEO_LEAD="200")
    if preroll_ms is not None:
        env["EP3_LIVE_PREROLL_MS"] = str(preroll_ms)
    player = integration.Player(player_path, "-L", "FFMPEG_SILENT:0", url, env=env)
    try:
        player.wait("PLAYBACK_PLAY")
        time.sleep(seconds)
        player.command("j")
        time.sleep(0.3)
        positions = [m["J"]["ms"] for m in player.messages if "J" in m]
    finally:
        fd = os.dup(player.log.fileno())
        if player.process.poll() is None:
            player.stop()
        log = os.pread(fd, 1 << 22, 0).decode(errors="replace")
        os.close(fd)
    return log, positions


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player", required=True)
    parser.add_argument("--ffmpeg", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="exteplayer3-preroll-") as directory:
        root = Path(directory)
        video = root / "video.yuv"
        with video.open("wb") as stream:
            for frame in range(25 * SECONDS):
                stream.write(bytes(16 + (i * 17 + frame * 11) % 220 for i in range(4096)))
                stream.write(bytes([128]) * 2048)
        samples = b"".join(struct.pack("<hh", int(8000 * math.sin(i * math.pi / 48)),
                                       int(8000 * math.sin(i * math.pi / 48))) for i in range(96))
        (root / "audio.pcm").write_bytes(samples * (500 * (SECONDS + 2)))
        media = root / "media.ts"
        integration.run(args.ffmpeg, "-y", "-f", "rawvideo", "-pixel_format", "yuv420p", "-video_size", "64x64",
                        "-framerate", "25", "-i", str(video), "-f", "s16le", "-ar", "48000", "-ac", "2",
                        "-i", str(root / "audio.pcm"), "-map", "0:v", "-map", "1:a", "-t", str(SECONDS),
                        "-c:v", "mpeg2video", "-g", "25", "-c:a", "aac", "-f", "mpegts", str(media))
        data = media.read_bytes()
        results = []
        for name, burst, preroll in (("real time", 0, None), ("burst", 3, None), ("off", 0, 0)):
            server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), make_handler(data, burst))
            threading.Thread(target=server.serve_forever, daemon=True).start()
            url = f"http://127.0.0.1:{server.server_address[1]}/live.ts"
            try:
                log, positions = play(args.player, url, preroll)
            finally:
                server.shutdown()
                server.server_close()
            lines = LINE.findall(log)
            try:
                if preroll == 0:
                    assert not lines, lines
                else:
                    assert len(lines) == 1, lines
                    media_ms, waited_ms, _, why = int(lines[0][0]), int(lines[0][1]), lines[0][2], lines[0][3]
                    assert why == "full" and media_ms >= 1900, lines
                    # real time: what the stream probe of the open has read
                    # comes at once, the rest as it arrives (not checked)
                    if burst:
                        assert waited_ms < 1000, ("a burst fills it at once", lines)
                assert positions and positions[-1] > 0, ("playback goes on", positions)
            except AssertionError:
                print(f"{name}: positions {positions}, log end:\n{log[-6000:]}", file=sys.stderr)
                raise
            results.append(f"{name}: {lines[0][:2] if lines else 'no buffer'}, position {positions[-1]} ms")
        print("PASS live start buffer: " + "; ".join(results))


if __name__ == "__main__":
    main()
