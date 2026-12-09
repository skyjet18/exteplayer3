"""The retry of a transient http(s) open failure, with the host player against
a loopback HTTP server that fails the first requests of a resource: 503, an
HTML error page under 200, a closed connection, no answer for longer than the
timeout; a server that always fails;
q in the pause between two attempts; CENC keys (--key, --key-request) on a
retried open."""

import argparse
import http.server
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import integration  # noqa: E402  (Player, drm_play, sine_played)

# FFERRTAG(0xF8,'5','X','X'): AVERROR_HTTP_SERVER_ERROR
AVERROR_HTTP_SERVER_ERROR = -(0xF8 | ord("5") << 8 | ord("X") << 16 | ord("X") << 24)
# -T of the silent server case: above the retry window of 10 s, so the
# first attempt ends after the window
SILENT_TIMEOUT_MS = 11000
SILENT_S = 14


class State:
    """What the server does with the requests of one resource."""
    def __init__(self):
        self.lock = threading.Lock()
        self.reset(None, None, 0)

    def reset(self, path, mode, fails):
        with self.lock:
            self.path, self.mode, self.fails = path, mode, fails
            self.requests = []        # (time, path) of every request
            self.failed = []          # times of the failed answers
            self.first = threading.Event()

    def target(self, path):
        """the answer of this request: None (serve the file) or the mode"""
        with self.lock:
            self.requests.append((time.monotonic(), path))
            if path != self.path or self.fails == 0:
                return None
            if self.fails > 0:
                self.fails -= 1
            self.failed.append(time.monotonic())
            self.first.set()
            return self.mode

    def count(self, path):
        with self.lock:
            return sum(1 for _, p in self.requests if p == path)


def make_handler(root, state):
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def do_GET(self):
            path = self.path.split("?")[0]
            mode = state.target(path)
            if mode == "503":
                body = b"Service Unavailable"
                self.send_response(503)
                self.send_header("Content-Type", "text/plain")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if mode == "html":
                body = b"<html><body><h1>upstream error</h1></body></html>"
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if mode == "close":
                self.close_connection = True
                return
            if mode == "silent":
                # no answer at all, longer than the player's timeout
                time.sleep(SILENT_S)
                self.close_connection = True
                return
            file = root / path.lstrip("/")
            if not file.is_file():
                self.send_error(404)
                return
            data = file.read_bytes()
            start, status = 0, 200
            match = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
            if match:
                start = int(match.group(1))
                end = int(match.group(2)) if match.group(2) else len(data) - 1
                if start >= len(data):
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{len(data)}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                data_part, status = data[start:end + 1], 206
            else:
                data_part = data
            self.send_response(status)
            kind = "application/vnd.apple.mpegurl" if path.endswith(".m3u8") else "application/octet-stream"
            self.send_header("Content-Type", kind)
            self.send_header("Accept-Ranges", "bytes")
            if status == 206:
                self.send_header("Content-Range", f"bytes {start}-{start + len(data_part) - 1}/{len(data)}")
            self.send_header("Content-Length", str(len(data_part)))
            self.end_headers()
            try:
                self.wfile.write(data_part)
            except (BrokenPipeError, ConnectionResetError):
                pass
    return Handler


def stopped_log(player):
    """stops the player and returns its stdout (block-buffered until it ends;
    stop() closes the file, so read it through a second descriptor)"""
    fd = os.dup(player.log.fileno())
    try:
        player.stop()
        return os.pread(fd, 1 << 22, 0).decode(errors="replace")
    finally:
        os.close(fd)


def plays(args, url, state, path, expected_failed, label):
    """starts, plays on (the position moves), no FF_ERROR; the attempts"""
    player = integration.Player(args.player, "-L", "FFMPEG_SILENT:0", url)
    log = None
    try:
        player.wait("PLAYBACK_PLAY")
        deadline, ms = time.monotonic() + 8, 0
        while time.monotonic() < deadline and ms < 600:
            player.command("j")
            time.sleep(0.2)
            ms = integration.video_ms(player.messages)
        log = stopped_log(player)
    finally:
        if log is None:
            player.stop()
    errors = [m for m in player.messages if "FF_ERROR" in m]
    assert ms >= 600, (label, ms, player.messages[-10:])
    assert not errors, (label, errors)
    assert len(state.failed) == expected_failed, (label, state.failed)
    retries = log.count("trying again")
    assert retries == expected_failed, (label, retries, log[-3000:])
    gaps = [round(b - a, 2) for a, b in zip(state.failed, state.failed[1:])]
    print(f"PASS {label}: {expected_failed} failed + 1 good open request(s) of {path} "
          f"({state.count(path)} requests of it in all), retry log lines {retries}, "
          f"gaps between the failed answers {gaps} s, position {ms} ms")


def silent_first_request(args, url, state, path):
    """an IPTV server that answers the first request of a channel nobody
    watches with nothing, and the next one at once: the timeout ends the
    first attempt after the retry window, one more attempt still comes"""
    player = integration.Player(args.player, "-L", "FFMPEG_SILENT:0", "-T", str(SILENT_TIMEOUT_MS), url)
    log = None
    try:
        deadline = time.monotonic() + SILENT_TIMEOUT_MS / 1000 + 15
        while time.monotonic() < deadline and not any("PLAYBACK_PLAY" in m for m in player.messages):
            time.sleep(0.1)
        assert any("PLAYBACK_PLAY" in m for m in player.messages), player.messages[-10:]
        deadline, ms = time.monotonic() + 8, 0
        while time.monotonic() < deadline and ms < 600:
            player.command("j")
            time.sleep(0.2)
            ms = integration.video_ms(player.messages)
        log = stopped_log(player)
    finally:
        if log is None:
            player.stop()
    errors = [m for m in player.messages if "FF_ERROR" in m]
    times = [t for t, p in state.requests if p == path]
    assert ms >= 600, (ms, player.messages[-10:])
    assert not errors, errors
    assert len(state.failed) == 1 and len(times) >= 2, state.requests
    gap = times[1] - times[0]
    assert gap >= 10, gap
    assert log.count("trying again") == 1, log[-3000:]
    print(f"PASS a server silent for {SILENT_S} s on the first request (-T {SILENT_TIMEOUT_MS}): "
          f"second request {gap:.1f} s after the first, after the retry window, position {ms} ms")


def fails_always(args, url, state, path):
    started = time.monotonic()
    result = subprocess.run([args.player, "-L", "FFMPEG_SILENT:0", url], stdin=subprocess.DEVNULL,
                            capture_output=True, text=True, timeout=30)
    elapsed = time.monotonic() - started
    messages = []
    for line in result.stderr.splitlines():
        try:
            messages.append(json.loads(line))
        except json.JSONDecodeError:
            pass
    errors = [m["FF_ERROR"] for m in messages if "FF_ERROR" in m]
    count = state.count(path)
    span = state.failed[-1] - state.failed[0] if state.failed else 0
    assert count == 3, (count, state.requests)
    assert errors and errors[-1]["code"] == AVERROR_HTTP_SERVER_ERROR, (errors, result.stdout[-2000:])
    assert result.returncode != 0, result.returncode
    # the pauses 0.5 s + 1 s between the attempts, nothing longer
    assert 1.4 <= span < 3.0, span
    assert elapsed < 8, elapsed
    print(f"PASS a server that always answers 503: {count} requests, FF_ERROR code {errors[-1]['code']}, "
          f"first to last attempt {span:.2f} s, player ended after {elapsed:.2f} s (rc {result.returncode})")


def quit_in_the_pause(args, url, state, path):
    process = subprocess.Popen([args.player, "-L", "FFMPEG_SILENT:0", url], stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        assert state.first.wait(10), "no request"
        time.sleep(0.15)  # inside the pause of 0.5 s after the first failure
        sent = time.monotonic()
        process.stdin.write("q\n")
        process.stdin.flush()
        process.wait(timeout=5)
        took = time.monotonic() - sent
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
    stderr = process.stderr.read()
    time.sleep(1.2)  # a second attempt would have come by now
    count = state.count(path)
    assert count == 1, (count, state.requests)
    assert took < 0.5, took
    print(f"PASS q in the pause after the first failed attempt: player ended {took:.3f} s after q, "
          f"{count} request in all, rc {process.returncode}, "
          f"FF_ERROR {'sent' if 'FF_ERROR' in stderr else 'not sent'}")


def drm_cases(args, root, base, state):
    kid, key = "00112233445566778899aabbccddeeff", "0f1e2d3c4b5a69788796a5b4c3d2e1f0"
    clear = root / "drm-clear.m4a"
    integration.run(args.ffmpeg, "-y", "-f", "s16le", "-ar", "48000", "-ac", "2", "-i", str(root / "audio.pcm"),
                    "-t", "8", "-c:a", "aac", "-b:a", "128k", str(clear))
    integration.run(args.ffmpeg, "-y", "-i", str(clear), "-c", "copy", "-encryption_scheme", "cenc-aes-ctr",
                    "-encryption_key", key, "-encryption_kid", kid, str(root / "drm.m4a"))
    caps = json.loads(subprocess.run([args.player], capture_output=True, timeout=5)
                      .stderr.splitlines()[0])["EPLAYER3_EXTENDED"]
    cases = [("--key", ["--key", f"{kid}:{key}"], None)]
    if caps.get("drmkey", 0) & 2:
        cases.append(("--key-request", ["--key-request"], {kid: key}))
    else:
        print("SKIP --key-request on a retried open: this FFmpeg cannot request keys")
    for label, options, answers in cases:
        state.reset("/drm.m4a", "503", 1)
        messages, lefts = integration.drm_play(args, [*options, base + "/drm.m4a"], answers)
        errors = [m for m in messages if "FF_ERROR" in m]
        assert len(state.failed) == 1, (label, state.requests)
        assert not errors, (label, errors)
        assert integration.sine_played(lefts), (label, len(lefts), messages[-12:], integration.drm_last_log)
        print(f"PASS CENC {label} on an open retried after a 503: the sine is played, "
              f"{state.count('/drm.m4a')} requests of the file")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player", required=True)
    parser.add_argument("--ffmpeg", required=True)
    parser.add_argument("--pcm-fifo", help="Isolated path compiled into the host player (CENC cases)")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="exteplayer3-retry-") as directory:
        root = Path(directory)
        video = root / "video.yuv"
        with video.open("wb") as stream:
            for frame in range(150):
                stream.write(bytes(16 + (i * 17 + frame * 11) % 220 for i in range(4096)))
                stream.write(bytes([128]) * 2048)
        samples = b"".join(struct.pack("<hh", int(8000 * math.sin(i * math.pi / 48)),
                                       int(8000 * math.sin(i * math.pi / 48))) for i in range(96))
        (root / "audio.pcm").write_bytes(samples * 4000)
        source = ["-f", "rawvideo", "-pixel_format", "yuv420p", "-video_size", "64x64", "-framerate", "25",
                  "-i", str(video), "-f", "s16le", "-ar", "48000", "-ac", "2", "-i", str(root / "audio.pcm"),
                  "-map", "0:v", "-map", "1:a", "-t", "6", "-c:v", "mpeg2video", "-g", "25", "-c:a", "aac"]
        integration.run(args.ffmpeg, "-y", *source, str(root / "media.mkv"))
        hls = root / "hls"
        hls.mkdir()
        integration.run(args.ffmpeg, "-y", *source, "-f", "hls", "-hls_time", "2", "-hls_playlist_type", "vod",
                        "-hls_segment_filename", str(hls / "seg%03d.ts"), str(hls / "media.m3u8"))
        (hls / "master.m3u8").write_text("#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=600000,RESOLUTION=64x64\n"
                                         "media.m3u8\n")

        state = State()
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), make_handler(root, state))
        threading.Thread(target=server.serve_forever, daemon=True).start()
        base = f"http://127.0.0.1:{server.server_address[1]}"
        try:
            for mode, fails, label in (("503", 2, "file, 503 twice"),
                                       ("html", 1, "file, an HTML error page under 200"),
                                       ("close", 1, "file, a closed connection")):
                state.reset("/media.mkv", mode, fails)
                plays(args, base + "/media.mkv", state, "/media.mkv", fails, label)
            for mode, fails, label in (("503", 2, "HLS master playlist, 503 twice"),
                                       ("html", 2, "HLS master playlist, an HTML error page twice"),
                                       ("close", 1, "HLS master playlist, a closed connection")):
                state.reset("/hls/master.m3u8", mode, fails)
                plays(args, base + "/hls/master.m3u8", state, "/hls/master.m3u8", fails, label)
            state.reset("/media.mkv", "silent", 1)
            silent_first_request(args, base + "/media.mkv", state, "/media.mkv")
            state.reset("/media.mkv", "503", -1)
            fails_always(args, base + "/media.mkv", state, "/media.mkv")
            state.reset("/media.mkv", "503", -1)
            quit_in_the_pause(args, base + "/media.mkv", state, "/media.mkv")
            if args.pcm_fifo:
                drm_cases(args, root, base, state)
            else:
                print("SKIP CENC keys on a retried open: no --pcm-fifo")
        finally:
            server.shutdown()


if __name__ == "__main__":
    main()
