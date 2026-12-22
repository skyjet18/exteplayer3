"""Seeks in an http MPEG-TS whose server answers every Range with 206 and the
Content-Range asked for, but sends data from before the range: an Xtream
catch-up server behind a redirect sends from the start of the minute the
range falls in, from byte 0 in the first minute. The loopback server here
does the same with 15 s blocks of a 60 s file:

gf 12: lands at the start of the file: requested again from byte 0, read
       on to the target.
gf 28: lands at 15 s, more than 10 s before the target: read on to it.
gf 50: lands at 45 s, closer to the target: plays from there.

FFmpeg reads on to a target that may be in the receive buffer of the socket
instead of a new request; the size of the buffer is up to the kernel, so
-f short_seek_size sets the distance: hardly any for the seeks above, the
whole file for a second player with gf 40, 28 and 50. After gf 28
the answer it reads starts early: read on in it, gf 50 would land at 35 s,
and the answer ends before 50 s. A new request is needed there.

The answer is as long as the range asked for, so it ends early by as much as
it starts early. Ranges in the last bytes of the file (FFmpeg reads the
duration there) are answered right: the real server sent the start of the
last minute there, which gives the duration nearly right; a server that sent
byte 0 there would leave FFmpeg without a duration to seek by."""

import argparse
import http.server
import os
from pathlib import Path
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import integration  # noqa: E402  (Player)
import ts_http  # noqa: E402  (make_ts, make_fake_range_handler)

SECONDS = 60
BLOCK_SECONDS = 15


def position_after(player, command, target_ms, timeout=15):
    """sends the seek, then the position the playback reaches (the old
    position can come first, so the first value in the 6 s from target_ms)"""
    player.messages.clear()
    player.command(command)
    deadline, ms = time.monotonic() + timeout, 0
    while time.monotonic() < deadline:
        player.command("j")
        time.sleep(0.2)
        values = [m["J"]["ms"] for m in player.messages if "J" in m]
        if values:
            ms = values[-1]
            if target_ms <= ms < target_ms + 6000:
                break
    return ms


def play(args, url, ranges, seeks, *options):
    """plays url, seeks to each of the seconds in turn: the positions after
    them and the log"""
    # the fake decoder with a lead: without it, it sleeps the time a seek
    # jumps forward before it takes the first video after it
    player = integration.Player(args.player, "-L", "FFMPEG_SILENT:0", *options, url,
                                env=dict(os.environ, EP3_FAKE_VIDEO_LEAD="200"))
    fd = os.dup(player.log.fileno())
    positions = []
    try:
        player.wait("PLAYBACK_PLAY")
        time.sleep(1)
        for sec in seeks:
            ms = position_after(player, f"gf {sec}", sec * 1000)
            assert sec * 1000 <= ms < sec * 1000 + 6000, (f"seek to {sec} s", ms, player.messages[-8:])
            positions.append(ms)
        player.stop()
        return positions, os.pread(fd, 1 << 22, 0).decode(errors="replace")
    except BaseException:
        if player.process.poll() is None:
            player.stop()  # its output is written out at the end
        text = os.pread(fd, 1 << 22, 0).decode(errors="replace")
        events = [m["J"]["ms"] if "J" in m else m for m in player.messages]
        print(f"events since the last seek: {events}", file=sys.stderr)
        print(f"player exit {player.process.poll()}, range starts {ranges[:12]}, log end:\n{text[-6000:]}",
              file=sys.stderr)
        raise
    finally:
        os.close(fd)
        if player.process.poll() is None:
            player.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player", required=True)
    parser.add_argument("--ffmpeg", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="exteplayer3-fakerange-") as directory:
        data = ts_http.make_ts(args.ffmpeg, Path(directory), SECONDS)
        ranges = []
        handler = ts_http.make_fake_range_handler(data, ranges, SECONDS, BLOCK_SECONDS)
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f"http://127.0.0.1:{server.server_address[1]}/media.ts"
        try:
            (start, far, near), log = play(args, url, ranges, (12, 28, 50), "-f", "short_seek_size=1")
            assert log.count("the server sent data before the range") == 2, log[-3000:]
            assert log.count("reads on to the target from byte 0") == 1, log[-3000:]
            print(f"PASS a server that sends the start of a {BLOCK_SECONDS} s block for a range: "
                  f"seek to 12 s (from byte 0) played at {start} ms, to 28 s (read on from 15 s) at {far} ms, "
                  f"to 50 s (from 45 s) at {near} ms; {len(ranges)} requests, range starts {ranges[:8]}")

            # the first seek reads on in the right answer from byte 0, the one
            # back needs a request
            ranges.clear()
            (_, far, near), log = play(args, url, ranges, (40, 28, 50), "-f", f"short_seek_size={len(data)}")
            assert log.count("the server sent data before the range") == 1, log[-3000:]
            print(f"PASS no reading on in an answer that starts early: seek to 28 s played at {far} ms, "
                  f"then to 50 s at {near} ms; range starts {ranges[:8]}")
        finally:
            server.shutdown()


if __name__ == "__main__":
    main()
