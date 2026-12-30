"""Trick play of the player itself (f<speed>, b<speed>) on the linuxdvb output.

The player winds on keyframes: it seeks from keyframe to keyframe and writes
only those, their PTS scaled by the speed, so the decoder shows them at its
normal pace; no audio is written while it winds. A continue plays on from
the picture on screen. The test plays a 90 s MPEG-TS (MPEG-2 video with a
keyframe every second, AAC) with the host player that captures its video and
audio PES, the fake decoder showing video in real time (EP3_FAKE_VIDEO_LEAD),
once holding 0.2 s of video ahead and once 20 s (a receiver whose decoder
buffers take a minute and more of a film: the play thread has read far ahead
of the picture when the winding starts):
- EPLAYER3_EXTENDED announces "trick":1;
- f8: starts at the picture on screen, not at what was read ahead; the
  position runs about eight times as fast, only I pictures are written, no
  audio;
- c: plays on at the picture on screen, P pictures and audio again; the
  answer comes at once;
- b8: the position runs backwards;
- f16, c, then b32 from the middle: back to the start, PLAYBACK_TRICK_END
  with dir -1, the position stays at the first picture, c plays on there;
- f32 to the end: PLAYBACK_TRICK_END with dir 1, the position stays at the
  last picture (not the decoder clock running on), continue plays on;
- the steps go at least half the speed x 0.3 s (f32: not keyframe by keyframe);
- a TS with a keyframe every 5 s, from 110 s b2, b4, b8, b16, b32 0.9 s
  apart: each change goes on from the keyframe on screen to the one before
  it within the 0.9 s, the trick end comes only at the start; f2, f4, f8 the
  same forwards; f2 alone goes on from GOP to GOP;
- over http by bytes (a server that answers right: wound); a server that
  sends data from before the range asked for (Xtream catch-up): the first
  step ends it, PLAYBACK_TRICK_FAILED and EPLAYER3_EXTENDED again with
  "trick":0, the picture stays, c answers at once, winding is refused then;
- with -v (live TS mode) the trick play is refused;
- smooth fast forward (a decoder with a fast forward of its own, all above is
  one without it): f4 and f8 write P pictures too, no audio, the position
  runs at the speed; f16 goes on with keyframes, f4 back to all pictures; c,
  a pause, a seek and b8 end it; EP3_SMOOTH_FF=0 turns it off;
- a decoder that takes no data in it: the winding goes on with keyframes
  before the picture stands, f4 is on keyframes at once from then on, f2 not.

usage: trick_play.py --player PLAYER --ffmpeg FFMPEG --video-output PATH --audio-output PATH
the paths are the HOST_VIDEO_OUTPUT / HOST_AUDIO_OUTPUT compiled into PLAYER;
they are removed afterwards.
"""

import argparse
import http.server
import os
from pathlib import Path
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import integration  # noqa: E402  (Player, run)
import ts_http  # noqa: E402  (make_fake_range_handler)

SECONDS = 90
GOP5_SECONDS = 140
VIDEO_PES = b"\x00\x00\x01\xe0"


def picture_types(data):
    """MPEG-2 picture_coding_type of each picture (1 I, 2 P, 3 B) in the
    video PES of data, from the first PES header on"""
    types = []
    start = data.find(VIDEO_PES)
    while start >= 0:
        end = data.find(VIDEO_PES, start + 4)
        pes = data[start:end if end >= 0 else len(data)]
        if len(pes) > 9:
            payload = pes[9 + pes[8]:]
            pos = payload.find(b"\x00\x00\x01\x00")
            while 0 <= pos and pos + 5 < len(payload):
                types.append((payload[pos + 5] >> 3) & 7)
                pos = payload.find(b"\x00\x00\x01\x00", pos + 4)
        start = end
    return types


def size(path):
    try:
        return path.stat().st_size
    except FileNotFoundError:
        return 0


class Run:
    def __init__(self, player, video, audio):
        self.player = player
        self.video = video
        self.audio = audio

    def position(self):
        count = len(self.player.messages)
        self.player.command("j")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            values = [m["J"]["ms"] for m in self.player.messages[count:] if "J" in m]
            if values:
                return values[-1]
            time.sleep(0.02)
        raise AssertionError(("no position", self.player.messages[-6:]))

    def answer(self, command, name, timeout=5, count=None):
        if count is None:
            count = len(self.player.messages)
        if command:
            self.player.command(command)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for m in self.player.messages[count:]:
                if name in m:
                    return m[name]
            time.sleep(0.02)
        raise AssertionError((command, "no answer", name, self.player.messages[-6:]))

    def track(self, seconds):
        """positions every 0.25 s for seconds"""
        values = []
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            values.append(self.position())
            time.sleep(0.25)
        return values

    def resume(self, what):
        """c: answered at once (the play thread drops packet after packet
        while it winds and must leave the lock to the command)"""
        start = time.monotonic()
        reply = self.answer("c", "PLAYBACK_CONTINUE")
        took = time.monotonic() - start
        assert reply["sts"] == 0, (what, reply)
        assert took < 1.0, (what, "PLAYBACK_CONTINUE only after", took)
        return took


def wound(run, command, seconds):
    reply = run.answer(command, "PLAYBACK_FASTFORWARD" if command[0] == "f" else "PLAYBACK_FASTBACKWARD")
    assert reply["sts"] == 0, (command, reply)
    # what was written before the clear of the start is not counted
    time.sleep(0.5)
    v0, a0 = size(run.video), size(run.audio)
    positions = run.track(seconds)
    v1, a1 = size(run.video), size(run.audio)
    return positions, run.video.read_bytes()[v0:v1], a1 - a0


def stopped_log(player):
    """stops the player (its output is written out at the end), its log"""
    fd = os.dup(player.log.fileno())
    try:
        if player.process.poll() is None:
            player.stop()
        return os.pread(fd, 1 << 22, 0).decode(errors="replace")
    finally:
        os.close(fd)


def stands(run, what):
    """two positions half a second apart: the same (the winding stands)"""
    first = run.position()
    time.sleep(0.5)
    second = run.position()
    assert first == second, (what, "position runs on while the winding stands", first, second)
    return first


def sequence(run, video, audio, name):
    player = run.player
    time.sleep(3)
    p0 = run.position()

    positions, pes, audio_bytes = wound(run, "f8", 3)
    types = picture_types(pes)
    assert positions[0] <= p0 + 8000, (name, "f8: not started at the picture on screen", p0, positions)
    assert positions == sorted(positions), (name, "f8: position not rising", positions)
    assert positions[-1] - positions[0] >= 12000, (name, "f8: not about 8x", p0, positions)
    assert types and set(types) == {1}, (name, "f8: not only I pictures", types[:40])
    assert audio_bytes == 0, (name, "f8: audio written while winding", audio_bytes)
    print(f"PASS {name} f8: from {p0} ms, position {positions[0]} -> {positions[-1]} ms in 3 s, "
          f"{len(types)} pictures, all I, no audio")

    last = run.position()
    took = run.resume(f"{name} c after f8")
    time.sleep(1.5)
    v0, a0 = size(video), size(audio)
    after = run.track(2)
    v1, a1 = size(video), size(audio)
    types = picture_types(video.read_bytes()[v0:v1])
    assert last - 1000 <= after[0] <= last + 4500, (name, "continue: not at the picture on screen", last, after)
    assert 1000 <= after[-1] - after[0] <= 3000, (name, "continue: not at normal speed", after)
    assert 2 in types, (name, "continue: no P pictures", types[:40])
    assert a1 > a0, (name, "continue: no audio")
    print(f"PASS {name} continue: answered after {took:.2f} s, plays on at {after[0]} ms "
          f"(picture on screen {last} ms), P pictures and audio again")

    positions, pes, audio_bytes = wound(run, "b8", 2)
    assert positions == sorted(positions, reverse=True), (name, "b8: position not falling", positions)
    assert positions[0] - positions[-1] >= 6000, (name, "b8: not about 8x backwards", positions)
    assert set(picture_types(pes)) == {1}, (name, "b8: not only I pictures", picture_types(pes)[:40])
    assert audio_bytes == 0, (name, "b8: audio written while winding", audio_bytes)
    print(f"PASS {name} b8: position {positions[0]} -> {positions[-1]} ms in 2 s")
    run.resume(f"{name} c after b8")
    time.sleep(1.5)

    positions, _, _ = wound(run, "f16", 2)
    took = run.resume(f"{name} c after f16")
    time.sleep(1.5)
    middle = run.position()
    print(f"PASS {name} f16 to {positions[-1]} ms, continue answered after {took:.2f} s, plays at {middle} ms")

    count = len(player.messages)
    reply = run.answer("b32", "PLAYBACK_FASTBACKWARD")
    assert reply["sts"] == 0, reply
    end = run.answer(None, "PLAYBACK_TRICK_END", timeout=10, count=count)
    assert end.get("dir") == -1, (name, end)
    start = stands(run, f"{name} b32 at the start")
    assert start <= 4000, (name, "b32: trick end not at the start", middle, start)
    run.resume(f"{name} c after b32")
    time.sleep(1.5)
    resumed = run.position()
    assert resumed <= start + 4000, (name, "c after b32: not at the first picture", start, resumed)
    print(f"PASS {name} b32 from {middle} ms: PLAYBACK_TRICK_END dir -1, stands at {start} ms, "
          f"plays on at {resumed} ms")

    count = len(player.messages)
    reply = run.answer("f32", "PLAYBACK_FASTFORWARD")
    assert reply["sts"] == 0, reply
    end = run.answer(None, "PLAYBACK_TRICK_END", timeout=15, count=count)
    assert end.get("dir") == 1, (name, end)
    stop = stands(run, f"{name} f32 at the end")
    assert (SECONDS - 15) * 1000 <= stop <= SECONDS * 1000, (name, "f32: trick end not at the end", stop)
    run.resume(f"{name} c after f32")
    print(f"PASS {name} f32: PLAYBACK_TRICK_END dir 1, stands at {stop} ms")


def check(args, media, lead):
    video, audio = Path(args.video_output), Path(args.audio_output)
    name = f"lead {lead} ms"
    player = integration.Player(args.player, "-L", "FFMPEG_DEBUG_LEVEL:10", str(media),
                                env=dict(os.environ, EP3_FAKE_VIDEO_LEAD=lead))
    run = Run(player, video, audio)
    try:
        player.wait("PLAYBACK_PLAY")
        extended = next(m["EPLAYER3_EXTENDED"] for m in player.messages if "EPLAYER3_EXTENDED" in m)
        assert extended.get("trick") == 1, ("trick play not announced", extended)
        sequence(run, video, audio, name)
    except BaseException:
        text = stopped_log(player)
        print(f"player exit {player.process.poll()}, messages {player.messages[-20:]}\nlog end:\n{text[-6000:]}",
              file=sys.stderr)
        raise
    else:
        text = stopped_log(player)
    finally:
        if player.process.poll() is None:
            player.stop()
    lines = [line.split("] ", 1)[-1] for line in text.splitlines() if "trick: " in line]
    print(f"{len(lines)} trick lines, the last ones:\n  " + "\n  ".join(lines[-16:]))
    # f32 over about 80 s of the file: 9.6 s steps, read over to at least
    # 4.8 s; a seek of MPEG-TS landing on the next keyframe each time (1 s)
    # gives 70 and more
    begin = max(i for i, line in enumerate(lines) if line.startswith("trick: speed 32"))
    pictures = sum(1 for line in lines[begin:] if line.startswith("trick: keyframe") and " as " in line)
    assert pictures < 25, (name, "f32: the steps of the trick play are too short", pictures)
    print(f"PASS {name} f32: {pictures} pictures written (steps of at least half of 32 x 0.3 s)")


def trick_lines(text):
    return [line.split("] ", 1)[-1] for line in text.splitlines()
            if "trick: " in line or "PLAYBACK" in line or "seek" in line]


def changes(run, commands, interval, name):
    """each command interval s after the last one; the position must move to
    the next keyframe (5 s GOP) from the one on screen within the interval"""
    for command in commands:
        before = run.position()
        start = time.monotonic()
        reply = run.answer(command, "PLAYBACK_FASTFORWARD" if command[0] == "f" else "PLAYBACK_FASTBACKWARD")
        assert reply["sts"] == 0, (name, command, reply)
        values = []
        while time.monotonic() < start + interval:
            values.append(run.position())
            time.sleep(0.1)
        moved = [v for v in values if v != before]
        assert moved, (name, command, "the position stands after the change of the speed", before, values)
        step = moved[0] - before
        assert (step > 0) == (command[0] == "f"), (name, command, "moved the wrong way", before, values)
        # from the keyframe on screen to the next one in the direction (b32:
        # 9.6 s steps, one GOP more), not from one read for the old speed
        # (the first from the playback: to the keyframe before or after the picture)
        limit = 10500 if command in ("b32", "f32") else 5500
        least = 4000 if command != commands[0] else 200
        assert least <= abs(step) <= limit, (name, command, "not to the next keyframe", before, values)
        print(f"PASS {name} {command} {interval} s after the last change: {before} -> {moved[0]} ms "
              f"(position {values.index(moved[0]) + 1} of {len(values)})")


def quick_changes(args, media, lead):
    """speed changes every 0.9 s on a TS with a keyframe every 5 s"""
    video, audio = Path(args.video_output), Path(args.audio_output)
    name = f"5 s GOP lead {lead} ms"
    player = integration.Player(args.player, "-L", "FFMPEG_DEBUG_LEVEL:10", str(media),
                                env=dict(os.environ, EP3_FAKE_VIDEO_LEAD=lead))
    run = Run(player, video, audio)
    try:
        player.wait("PLAYBACK_PLAY")
        time.sleep(1)
        player.command("gf 110")
        time.sleep(3)
        count = len(player.messages)
        changes(run, ("b2", "b4", "b8", "b16", "b32"), 0.9, name)
        end = run.answer(None, "PLAYBACK_TRICK_END", timeout=12, count=count)
        assert end.get("dir") == -1, (name, end)
        start = stands(run, f"{name} b32 at the start")
        assert start <= 5000, (name, "rewind ended before the start", start)
        took = run.resume(f"{name} c after b32")
        print(f"PASS {name} b2..b32: PLAYBACK_TRICK_END dir -1 at {start} ms, c answered after {took:.2f} s")

        time.sleep(1.5)
        player.command("gf 20")
        time.sleep(3)
        changes(run, ("f2", "f4", "f8"), 0.9, name)
        took = run.resume(f"{name} c after f8")
        time.sleep(2)
        # f2 on its own: a 0.6 s step over a 5 s GOP goes on keyframe by keyframe
        first = run.position()
        reply = run.answer("f2", "PLAYBACK_FASTFORWARD")
        assert reply["sts"] == 0, reply
        positions = run.track(4)
        assert positions[-1] - first >= 5000, (name, "f2: not one GOP on in 4 s", first, positions)
        took2 = run.resume(f"{name} c after f2")
        print(f"PASS {name} f2/f4/f8, c after {took:.2f} s; f2 alone {first} -> {positions[-1]} ms in 4 s, "
              f"c after {took2:.2f} s")

        # a seek while it winds ends the trick play and is done (enigma2
        # winding with jumps sends no c): relative from the picture on screen
        time.sleep(1.5)
        reply = run.answer("f8", "PLAYBACK_FASTFORWARD")
        assert reply["sts"] == 0, reply
        time.sleep(1)
        shown = run.position()
        reply = run.answer("kc 10", "PLAYBACK_SEEK")
        assert reply["sts"] == 0, (name, "kc while winding refused", reply)
        time.sleep(1.5)
        positions = run.track(1.5)
        assert shown + 4000 <= positions[0] <= shown + 13000, (name, "kc 10 not from the picture", shown, positions)
        assert positions[-1] - positions[0] >= 700, (name, "kc 10: does not play", positions)
        reply = run.answer("b4", "PLAYBACK_FASTBACKWARD")
        assert reply["sts"] == 0, reply
        time.sleep(1)
        reply = run.answer("gf 60", "PLAYBACK_SEEK_ABS")
        assert reply["sts"] == 0, (name, "gf while winding refused", reply)
        time.sleep(1.5)
        after = run.track(1.5)
        assert 55000 <= after[0] <= 63000 and after[-1] - after[0] >= 700, (name, "gf 60 while winding", after)
        print(f"PASS {name} kc 10 while f8 at {shown} ms: plays {positions[0]} -> {positions[-1]} ms; "
              f"gf 60 while b4: plays {after[0]} -> {after[-1]} ms")
    except BaseException:
        text = stopped_log(player)
        print(f"player exit {player.process.poll()}, messages {player.messages[-20:]}\ntrick lines:\n  "
              + "\n  ".join(trick_lines(text)[-100:]), file=sys.stderr)
        raise
    finally:
        if player.process.poll() is None:
            player.stop()


def fake_range(args, media, after):
    """winding over http goes by bytes; a server that sends data from before
    the range ends it at once, the input is not wound any more. after: "c"
    (plays on at the picture), "gf" (a seek while the picture stands, as
    enigma2 sends them when it winds with jumps: done, plays from there)"""
    video, audio = Path(args.video_output), Path(args.audio_output)
    data = media.read_bytes()
    state, ranges = {"lie": False}, []
    server = http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), ts_http.make_fake_range_handler(data, ranges, SECONDS, state=state))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_address[1]}/media.ts"
    # FFMPEG_SILENT:0: the error lines too
    player = integration.Player(args.player, "-L", "FFMPEG_DEBUG_LEVEL:10", "-L", "FFMPEG_SILENT:0",
                                "--start", "40", url, env=dict(os.environ, EP3_FAKE_VIDEO_LEAD="200"))
    run = Run(player, video, audio)
    name = f"http, then {after}"
    text = None
    try:
        player.wait("PLAYBACK_PLAY")
        time.sleep(2)
        p0 = run.position()
        assert 38000 <= p0 <= 50000, (name, "--start 40", p0)
        if after == "c":
            # a server that answers right: wound by bytes, nothing found wrong
            reply = run.answer("f8", "PLAYBACK_FASTFORWARD")
            assert reply["sts"] == 0, reply
            positions = run.track(2)
            assert positions[-1] - positions[0] >= 4000, (name, "f8 over http: not wound", p0, positions)
            took = run.resume(f"{name} c after f8")
            assert not any("PLAYBACK_TRICK_FAILED" in m for m in player.messages), \
                (name, "a right server taken for a liar")
            print(f"PASS {name} f8 {positions[0]} -> {positions[-1]} ms, c after {took:.2f} s")
            time.sleep(2)

        state["lie"] = True
        p1 = run.position()
        count = len(player.messages)
        reply = run.answer("f8", "PLAYBACK_FASTFORWARD")
        assert reply["sts"] == 0, reply
        failed = run.answer(None, "PLAYBACK_TRICK_FAILED", timeout=5, count=count)
        assert failed.get("dir") == 1, failed
        extended = [m["EPLAYER3_EXTENDED"] for m in player.messages[count:] if "EPLAYER3_EXTENDED" in m]
        assert extended and extended[-1].get("trick") == 0 and extended[-1].get("seekms") == 1, (name, extended)
        stand = stands(run, f"{name} f8 on a server that sends data before the range")
        assert p1 - 2000 <= stand <= p1 + 6000, (name, "the picture does not stay", p1, stand)
        if after == "c":
            state["lie"] = False
            took = run.resume(f"{name} c after the failed f8")
            time.sleep(1.5)
            plays = run.position()
            assert stand - 1000 <= plays <= stand + 5000, (name, "c: not at the picture on screen", stand, plays)
            how = f"c after {took:.2f} s plays at {plays} ms"
        else:
            # the server answers right again: a normal seek on a lying server
            # (the binary search of MPEG-TS) is not the matter here
            state["lie"] = False
            start = time.monotonic()
            reply = run.answer("gf 30", "PLAYBACK_SEEK_ABS")
            took = time.monotonic() - start
            assert reply["sts"] == 0, (name, "seek after the failed f8 refused", reply)
            assert took < 1.0, (name, "seek answered only after", took)
            time.sleep(1.5)
            positions = run.track(1.5)
            assert 29000 <= positions[0] <= 36000, (name, "gf 30: not played from 30 s", positions)
            assert positions[-1] - positions[0] >= 700, (name, "gf 30: does not play", positions)
            state["lie"] = False
            how = f"gf 30 answered sts 0 after {took:.2f} s, plays {positions[0]} -> {positions[-1]} ms"
        reply = run.answer("b8", "PLAYBACK_FASTBACKWARD")
        assert reply["sts"] != 0, (name, "winding not refused after the server was seen to lie", reply)
        text = stopped_log(player)
    except BaseException:
        if text is None:
            text = stopped_log(player)
        print(f"player exit {player.process.poll()}, messages {player.messages[-20:]}, range starts {ranges[-20:]}"
              f"\ntrick lines:\n  " + "\n  ".join(trick_lines(text)[-100:]), file=sys.stderr)
        raise
    finally:
        if player.process.poll() is None:
            player.stop()
        server.shutdown()
    # the error line (stderr or the log)
    errors = "".join(player.raw_stderr)
    assert "the server sent data before the range" in errors + text, (errors[-3000:], trick_lines(text)[-40:])
    print(f"PASS {name} a server that sends data before the range: f8 from {p1} ms ended at once "
          f"(PLAYBACK_TRICK_FAILED, EPLAYER3_EXTENDED trick 0), stands at {stand} ms, {how}, b8 refused then")


def smooth(args, media, lead):
    """the decoder plays every frame at the speed (EP3_FAKE_FAST_FORWARD)"""
    video, audio = Path(args.video_output), Path(args.audio_output)
    name = f"smooth, lead {lead} ms"
    env = dict(os.environ, EP3_FAKE_VIDEO_LEAD=lead, EP3_FAKE_FAST_FORWARD="1", EP3_SMOOTH_FF="8")

    def runs_at(positions, seconds, speed, what):
        assert positions == sorted(positions), (name, what, "position not rising", positions)
        moved = (positions[-1] - positions[0]) / 1000
        assert speed * seconds * 0.6 <= moved <= speed * seconds * 1.2, (name, what, "not at the speed", positions)

    player = integration.Player(args.player, "-L", "FFMPEG_DEBUG_LEVEL:10", str(media), env=env)
    run = Run(player, video, audio)
    try:
        player.wait("PLAYBACK_PLAY")
        time.sleep(3)
        for command, speed in (("f4", 4), ("f8", 8)):
            before = run.position()
            positions, pes, audio_bytes = wound(run, command, 2)
            types = picture_types(pes)
            assert before <= positions[0] <= before + 1500 * speed, (name, command, before, positions)
            runs_at(positions, 2, speed, command)
            # with a long lead all may be written already
            assert not types or 2 in types, (name, command, "keyframes only", types[:40])
            assert types or lead == "20000", (name, command, "nothing written")
            assert audio_bytes == 0, (name, command, "audio written", audio_bytes)
            print(f"PASS {name} {command}: {before} ms, {positions[0]} -> {positions[-1]} ms in 2 s, "
                  f"{len(types)} pictures, no audio")

        # above the limit on keyframes, and back
        positions, pes, _ = wound(run, "f16", 1.5)
        types = picture_types(pes)
        assert types and set(types) == {1}, (name, "f16: not only keyframes", types[:40])
        shown = run.position()
        reply = run.answer("gf 10", "PLAYBACK_SEEK_ABS")
        assert reply["sts"] == 0, reply
        time.sleep(1.5)
        after = run.track(1)
        assert 9000 <= after[0] <= 13500, (name, "gf 10 while f16", after)
        reply = run.answer("f16", "PLAYBACK_FASTFORWARD")
        assert reply["sts"] == 0, reply
        time.sleep(1)
        shown = run.position()
        positions, _, audio_bytes = wound(run, "f4", 2)
        assert shown - 1500 <= positions[0] <= shown + 10000, (name, "f4 after f16", shown, positions)
        runs_at(positions, 2, 4, "f4 after f16")
        assert audio_bytes == 0, (name, "f4 after f16: audio written", audio_bytes)
        print(f"PASS {name} f16 on keyframes, f4 on all pictures again: {shown} ms, "
              f"{positions[0]} -> {positions[-1]} ms")

        # every way out plays on at the picture on screen, with audio
        for way in ("c", "p", "kc 5"):
            reply = run.answer("gf 10", "PLAYBACK_SEEK_ABS")
            assert reply["sts"] == 0, reply
            time.sleep(1.5)
            reply = run.answer("f4", "PLAYBACK_FASTFORWARD")
            assert reply["sts"] == 0, reply
            time.sleep(1.5)
            shown = run.position()
            if way == "p":
                reply = run.answer("p", "PLAYBACK_PAUSE")
                assert reply["sts"] == 0, reply
                time.sleep(0.7)
                stands(run, f"{name} pause")
            if way == "kc 5":
                reply = run.answer(way, "PLAYBACK_SEEK")
                assert reply["sts"] == 0, reply
            else:
                run.resume(f"{name} {way}")
            time.sleep(1)
            a0 = size(audio)
            after = run.track(1.5)
            more = 5000 if way == "kc 5" else 0
            assert shown + more - 1500 <= after[0] <= shown + more + 4000, (name, way, "not at the picture", shown, after)
            runs_at(after, 1.5, 1, way)
            assert size(audio) > a0, (name, way, "no audio")
            print(f"PASS {name} f4, then {way}: from {shown} ms plays {after[0]} -> {after[-1]} ms with audio")

        reply = run.answer("f4", "PLAYBACK_FASTFORWARD")
        assert reply["sts"] == 0, reply
        time.sleep(3)
        positions, pes, _ = wound(run, "b8", 1.5)
        assert positions == sorted(positions, reverse=True), (name, "b8 after f4", positions)
        assert set(picture_types(pes)) <= {1}, (name, "b8 after f4: not on keyframes")
        run.resume(f"{name} c after b8")

        # to the end: the playback ends as without winding
        time.sleep(1)
        run.answer("gf 75", "PLAYBACK_SEEK_ABS")
        time.sleep(1.5)
        run.answer("f8", "PLAYBACK_FASTFORWARD")
        player.process.wait(timeout=20)
        print(f"PASS {name} b8 after f4 on keyframes, f8 to the end: the player ends")
    except BaseException:
        text = stopped_log(player)
        print(f"player exit {player.process.poll()}, messages {player.messages[-20:]}\ntrick lines:\n  "
              + "\n  ".join(trick_lines(text)[-60:]), file=sys.stderr)
        raise
    finally:
        if player.process.poll() is None:
            player.stop()

    player = integration.Player(args.player, str(media), env=dict(env, EP3_SMOOTH_FF="0"))
    run = Run(player, video, audio)
    try:
        player.wait("PLAYBACK_PLAY")
        time.sleep(2)
        _, pes, _ = wound(run, "f8", 1.5)
        types = picture_types(pes)
        assert types and set(types) == {1}, (name, "EP3_SMOOTH_FF=0: not only keyframes", types[:40])
        print(f"PASS {name} EP3_SMOOTH_FF=0: f8 on keyframes")
    finally:
        player.stop()

    if lead != "20000":
        return
    player = integration.Player(args.player, "-L", "FFMPEG_DEBUG_LEVEL:10", str(media),
                                env=dict(env, EP3_FAKE_FAST_FORWARD="2", EP3_SMOOTH_FF="4"))
    run = Run(player, video, audio)
    try:
        player.wait("PLAYBACK_PLAY")
        time.sleep(3)
        reply = run.answer("f4", "PLAYBACK_FASTFORWARD")
        assert reply["sts"] == 0, reply
        positions = run.track(3)
        runs_at(positions, 3, 4, "starved, the buffered video")
        positions = run.track(5)
        assert positions == sorted(positions) and positions[-1] >= 28000, (name, "starved: stands", positions)
        start = size(video)
        rest = run.track(2)
        types = picture_types(video.read_bytes()[start:])
        assert types and set(types) == {1}, (name, "starved: not on keyframes", types[:40])
        run.resume(f"{name} c after the keyframes")
        _, pes, _ = wound(run, "f4", 1.5)
        types = picture_types(pes)
        assert types and set(types) == {1}, (name, "f4 again: not on keyframes", types[:40])
        run.resume(f"{name} c")
        before = run.position()
        reply = run.answer("f2", "PLAYBACK_FASTFORWARD")
        assert reply["sts"] == 0, reply
        runs_at(run.track(2), 2, 2, "f2 after it")
        print(f"PASS {name} no data taken in f4: on with keyframes, {positions[0]} -> {rest[-1]} ms, "
              f"f4 again on keyframes, f2 from {before} ms on all pictures")
    except BaseException:
        text = stopped_log(player)
        print(f"player exit {player.process.poll()}, messages {player.messages[-20:]}\ntrick lines:\n  "
              + "\n  ".join(trick_lines(text)[-60:]), file=sys.stderr)
        raise
    finally:
        if player.process.poll() is None:
            player.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player", required=True)
    parser.add_argument("--ffmpeg", required=True)
    parser.add_argument("--video-output", required=True)
    parser.add_argument("--audio-output", required=True)
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory(prefix="exteplayer3-trick-") as directory:
            root = Path(directory)
            media = root / "media.ts"
            integration.run(args.ffmpeg, "-y", "-f", "lavfi", "-i", f"testsrc=size=64x64:rate=25:duration={SECONDS}",
                            "-f", "lavfi", "-i", f"sine=frequency=440:sample_rate=48000:duration={SECONDS}",
                            "-map", "0:v", "-map", "1:a", "-c:v", "mpeg2video", "-g", "25", "-bf", "0",
                            "-c:a", "aac", "-ac", "2", "-f", "mpegts", str(media))
            for lead in ("200", "20000"):
                check(args, media, lead)
                smooth(args, media, lead)

            gop5 = root / "gop5.ts"
            integration.run(args.ffmpeg, "-y", "-f", "lavfi", "-i", f"testsrc=size=64x64:rate=25:duration={GOP5_SECONDS}",
                            "-f", "lavfi", "-i", f"sine=frequency=440:sample_rate=48000:duration={GOP5_SECONDS}",
                            "-map", "0:v", "-map", "1:a", "-c:v", "mpeg2video", "-g", "125", "-bf", "0",
                            "-c:a", "aac", "-ac", "2", "-f", "mpegts", str(gop5))
            for lead in ("200", "20000"):
                quick_changes(args, gop5, lead)

            # a rate of some Mbit/s: a step is a new request, not a read on in the buffer
            heavy = root / "heavy.ts"
            integration.run(args.ffmpeg, "-y", "-f", "lavfi", "-i", f"testsrc=size=320x240:rate=25:duration={SECONDS}",
                            "-f", "lavfi", "-i", f"sine=frequency=440:sample_rate=48000:duration={SECONDS}",
                            "-map", "0:v", "-map", "1:a", "-vf", "noise=alls=40:allf=t", "-c:v", "mpeg2video",
                            "-g", "25", "-bf", "0", "-q:v", "4", "-c:a", "aac", "-ac", "2", "-f", "mpegts", str(heavy))
            fake_range(args, heavy, "c")
            fake_range(args, heavy, "gf")

            video, audio = Path(args.video_output), Path(args.audio_output)
            live = integration.Player(args.player, "-v", str(media), env=dict(os.environ, EP3_FAKE_VIDEO_LEAD="200"))
            try:
                live.wait("PLAYBACK_PLAY")
                time.sleep(2)
                reply = Run(live, video, audio).answer("f8", "PLAYBACK_FASTFORWARD")
                assert reply["sts"] != 0, ("live TS mode: trick play not refused", reply)
                print("PASS live TS mode (-v): f8 refused")
            finally:
                live.stop()
    finally:
        Path(args.video_output).unlink(missing_ok=True)
        Path(args.audio_output).unlink(missing_ok=True)


if __name__ == "__main__":
    main()
