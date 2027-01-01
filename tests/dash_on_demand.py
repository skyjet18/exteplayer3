"""DASH: only the video and the audio that are played are opened at the start.

Needs an FFmpeg whose DASH demuxer has dash_open_on_demand, and a player that
captures audio and video PES (HOST_AUDIO_OUTPUT, HOST_VIDEO_OUTPUT of
tests/build.sh)."""

import argparse
import http.server
from pathlib import Path
import re
import subprocess
import tempfile
import threading
import time

from integration import Player, run

SIZES = ("256x144", "384x216", "512x288", "640x360")
AUDIO = (("eng", "aac", "2"), ("deu", "aac", "2"), ("deu", "ac3", "6"))
STREAMS = len(SIZES) + len(AUDIO)
DELAY = 0.05


def fixture(ffmpeg, directory):
    """Four qualities, then the three audio tracks: stream 0 to 6 of the manifest."""
    command = [ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25"]
    for number in range(len(AUDIO)):
        command += ["-f", "lavfi", "-i", f"sine=frequency={440 * (number + 1)}:sample_rate=48000"]
    for _ in SIZES:
        command += ["-map", "0:v"]
    for number in range(len(AUDIO)):
        command += ["-map", f"{number + 1}:a"]
    for number, size in enumerate(SIZES):
        command += [f"-s:v:{number}", size, f"-b:v:{number}", f"{100 * (number + 1)}k"]
    for number, (language, codec, channels) in enumerate(AUDIO):
        command += [f"-c:a:{number}", codec, f"-ac:a:{number}", channels,
                    f"-metadata:s:a:{number}", f"language={language}"]
    sets = ["id=0,streams=v"] + [f"id={number + 1},streams={len(SIZES) + number}" for number in range(len(AUDIO))]
    run(*command, "-t", "20", "-c:v", "mpeg4", "-g", "25", "-bf", "0",
        "-adaptation_sets", " ".join(sets), "-seg_duration", "1",
        "-use_template", "1", "-use_timeline", "1", "-f", "dash", str(directory / "all.mpd"))
    manifest = (directory / "all.mpd").read_text()
    assert manifest.count(" codecs=") == STREAMS, manifest
    (directory / "nocodecs.mpd").write_text(re.sub(r' codecs="[^"]*"', "", manifest))


class Server:
    def __init__(self, directory):
        self.requests = []
        self.fail_once = set()
        outer = self

        class Handler(http.server.SimpleHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def __init__(self, *arguments, **keywords):
                super().__init__(*arguments, directory=str(directory), **keywords)

            def handle(self):
                try:
                    super().handle()
                except (ConnectionResetError, BrokenPipeError):
                    pass

            def log_message(self, *_):
                pass

            def do_GET(self):
                outer.requests.append(self.path)
                time.sleep(DELAY)
                if self.path in outer.fail_once:
                    outer.fail_once.discard(self.path)
                    self.send_error(404)
                    return
                super().do_GET()

        self.http = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.base = f"http://127.0.0.1:{self.http.server_port}"
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def opened(self):
        """the streams whose initialization section was asked for"""
        found = (re.search(r"init-stream(\d+)", path) for path in self.requests)
        return {int(match[1]) for match in found if match}

    def start(self, executable, name, *options):
        self.requests.clear()
        before = time.monotonic()
        player = Player(executable, *options, f"{self.base}/{name}.mpd")
        try:
            assert player.wait("PLAYBACK_PLAY")["sts"] == 0
        except BaseException:
            player.stop()
            raise
        return player, time.monotonic() - before


def wait_for(condition, what, player):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if condition():
            return
        time.sleep(0.05)
    raise AssertionError((what, player.messages[-12:]))


def check_start(args, server, name, options, expected):
    player, seconds = server.start(args.player, name, *options)
    try:
        tracks = player.wait("a_l")
        current = player.wait("a_c")
        assert len(tracks) == len(AUDIO), tracks
        assert (current["n"], current["e"], current["c"]) == expected[0], (name, options, current)
        time.sleep(1)
        assert server.opened() == expected[1], (name, options, server.opened())
    finally:
        player.stop()
    assert not any("media_error" in message for message in player.messages), player.messages
    print(f"PASS {name} {' '.join(options) or '-'}: {len(expected[1])} of {STREAMS} streams opened, {seconds:.2f} s")


def check_switch(args, server):
    audio = Path(args.audio_output)
    player, _ = server.start(args.player, "all")
    try:
        video = player.wait("v_c")
        tracks = player.wait("a_l")
        assert (video["w"], video["h"]) == (640, 360), video
        assert server.opened() == {3, 4}, server.opened()
        wait_for(lambda: audio.exists() and audio.stat().st_size > 2000, "audio at the start", player)
        for number, (language, codec, channels) in ((2, AUDIO[2]), (1, AUDIO[1]), (0, AUDIO[0]), (2, AUDIO[2])):
            before = audio.stat().st_size
            player.command(f"a{tracks[number]['id']}")
            assert player.wait("a_s")["sts"] == 0
            written = lambda: audio.read_bytes()[before:]
            sync = rb"\x0b\x77" if codec == "ac3" else rb"\xff[\xf0\xf1\xf9]"
            wait_for(lambda: len(re.findall(sync, written())) > 20, f"audio of track {number}", player)
            assert len(SIZES) + number in server.opened()
            player.command("ac")
            current = player.wait("a_c")
            assert (current["n"], current["e"], current["c"], current["sr"]) == (
                language, f"A_{codec.upper()}", int(channels), 48000), current
        assert server.opened() == {3, 4, 5, 6}, server.opened()
    finally:
        player.stop()
    assert not any("media_error" in message for message in player.messages), player.messages
    print("PASS audio switch: a track is opened when it is selected, its sound follows")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player", required=True)
    parser.add_argument("--ffmpeg", required=True)
    parser.add_argument("--audio-output", required=True)
    args = parser.parse_args()

    options = subprocess.run([args.ffmpeg, "-hide_banner", "-h", "demuxer=dash"],
                             stdout=subprocess.PIPE, check=True, timeout=30).stdout
    if b"dash_open_on_demand" not in options:
        print("SKIP: this FFmpeg has no dash_open_on_demand, it opens all representations")
        return
    with tempfile.TemporaryDirectory(prefix="exteplayer3-dash-on-demand-") as name:
        directory = Path(name)
        fixture(args.ffmpeg, directory)
        server = Server(directory)
        english, german, surround = ("eng", "A_AAC", 2), ("deu", "A_AAC", 2), ("deu", "A_AC3", 6)
        check_start(args, server, "all", (), (english, {3, 4}))
        check_start(args, server, "all", ("-Q", "1"), (english, {0, 4}))
        check_start(args, server, "all", ("-t", "1"), (german, {3, 5}))
        check_start(args, server, "all", ("-t", "2"), (surround, {3, 6}))
        check_start(args, server, "nocodecs", (), (english, set(range(STREAMS))))
        server.fail_once.add("/init-stream3.m4s")
        check_start(args, server, "all", (), (english, set(range(STREAMS))))
        check_switch(args, server)
        server.http.shutdown()


if __name__ == "__main__":
    main()
