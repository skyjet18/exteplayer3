"""Seeks in an http MPEG-TS whose server answers every Range with 206 and the
Content-Range asked for, but sends data from before the range: an Xtream
catch-up server behind a redirect sends from the start of the minute the
range falls in, from byte 0 in the first minute. The loopback server here
does the same with 15 s blocks of a 60 s file:

gf 12: lands at the start of the file: requested again from byte 0, read
       on to the target.
gf 28: lands at 15 s, more than 10 s before the target: read on to it.
gf 50: lands at 45 s, closer to the target: plays from there.

The answer is as long as the range asked for, so it ends early by as much as
it starts early. Ranges in the last bytes of the file (FFmpeg reads the
duration there) are answered right: the real server sent the start of the
last minute there, which gives the duration nearly right; a server that sent
byte 0 there would leave FFmpeg without a duration to seek by."""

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

SECONDS = 60
BLOCK_SECONDS = 15
HONEST_TAIL = 300000  # bytes at the end answered right


def make_handler(data, ranges):
    block = len(data) * BLOCK_SECONDS // SECONDS // 188 * 188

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
            # the lie: the bytes from the start of the block
            sent = start if start >= len(data) - HONEST_TAIL else start - start % block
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


def position_after(player, command, target_ms, timeout=15):
    """sends the seek, then the position the playback reaches (the old
    position can come first, so the first value at or after target_ms)"""
    player.messages.clear()
    player.command(command)
    deadline, ms = time.monotonic() + timeout, 0
    while time.monotonic() < deadline:
        player.command("j")
        time.sleep(0.2)
        values = [m["J"]["ms"] for m in player.messages if "J" in m]
        if values:
            ms = values[-1]
            if ms >= target_ms:
                break
    return ms


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player", required=True)
    parser.add_argument("--ffmpeg", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="exteplayer3-fakerange-") as directory:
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
        ranges = []
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), make_handler(data, ranges))
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f"http://127.0.0.1:{server.server_address[1]}/media.ts"
        # the fake decoder with a lead: without it, it sleeps the time a seek
        # jumps forward before it takes the first video after it
        player = integration.Player(args.player, "-L", "FFMPEG_SILENT:0", url,
                                    env=dict(os.environ, EP3_FAKE_VIDEO_LEAD="200"))
        log = None
        try:
            player.wait("PLAYBACK_PLAY")
            time.sleep(1)
            start = position_after(player, "gf 12", 12000)
            assert 12000 <= start < 18000, ("seek to 12 s (lands at 0)", start, player.messages[-8:])
            far = position_after(player, "gf 28", 28000)
            assert 28000 <= far < 34000, ("seek to 28 s (lands at 15 s)", far, player.messages[-8:])
            near = position_after(player, "gf 50", 50000)
            assert 50000 <= near < 56000, ("seek to 50 s (lands at 45 s)", near, player.messages[-8:])
            fd = os.dup(player.log.fileno())
            try:
                player.stop()
                log = os.pread(fd, 1 << 22, 0).decode(errors="replace")
            finally:
                os.close(fd)
        except BaseException:
            fd = os.dup(player.log.fileno())
            if player.process.poll() is None:
                player.stop()  # its output is written out at the end
            text = os.pread(fd, 1 << 22, 0).decode(errors="replace")
            os.close(fd)
            events = [m["J"]["ms"] if "J" in m else m for m in player.messages]
            print(f"events since the last seek: {events}", file=sys.stderr)
            print(f"player exit {player.process.poll()}, range starts {ranges[:12]}, log end:\n{text[-6000:]}",
                  file=sys.stderr)
            raise
        finally:
            if player.process.poll() is None:
                player.stop()
            server.shutdown()
        assert log.count("the server sent data before the range") == 2, log[-3000:]
        assert log.count("reads on to the target from byte 0") == 1, log[-3000:]
        print(f"PASS a server that sends the start of a {BLOCK_SECONDS} s block for a range: "
              f"seek to 12 s (from byte 0) played at {start} ms, to 28 s (read on from 15 s) at {far} ms, "
              f"to 50 s (from 45 s) at {near} ms; {len(ranges)} requests, range starts {ranges[:8]}")


if __name__ == "__main__":
    main()
