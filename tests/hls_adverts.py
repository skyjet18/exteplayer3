"""Adverts in HLS and MPEG-TS: sound in step with the picture and nothing missing.

Each part of the generated streams counts from its own origin, as the segments
of a server that inserts adverts do. Every frame the player writes is looked
up in the source: the A/V offset of the output is compared with the source.
"""

import argparse
from functools import partial
import http.server
from pathlib import Path
import statistics
import subprocess
import tempfile
import threading
import time
import zlib

from hls_switch import PesCapture
from integration import Player

PROGRAMME = (0x100, 0x1000)     # first PID of the streams, PID of the PMT
ADVERT = (0x200, 0x1000)
ADVERT_PMT = (0x200, 0x1100)
SECONDS = 4
TRACK_FOLLOW_BESIDE = 25        # of container_ffmpeg.c


def fingerprint(kind, codec, payload):
    """of a frame, without what the writers of the player change"""
    if kind == "video":
        payload = payload[payload.index(b"\0\0\1\0"):].rstrip(b"\0")
    elif codec == "aac":
        payload = payload[7:]
    return kind, zlib.adler32(payload), len(payload)


def frames(data):
    """(PID, stream id, PTS, payload) of a TS with one frame in each PES"""
    running, found = {}, []

    def finish(pid):
        pes = running.pop(pid, None)
        if not pes:
            return
        p = pes[9:14]
        pts = (p[0] & 14) << 29 | p[1] << 22 | (p[2] & 254) << 14 | p[3] << 7 | p[4] >> 1
        size = int.from_bytes(pes[4:6], "big")
        found.append((pid, pes[3], pts, bytes(pes[9 + pes[8]:6 + size if size else None])))

    for start in range(0, len(data), 188):
        packet = data[start:start + 188]
        pid = (packet[1] & 31) << 8 | packet[2]
        offset = 4 + (1 + packet[4] if packet[3] & 32 else 0)
        if not packet[3] & 16:
            continue
        if packet[1] & 64:
            if packet[offset:offset + 3] != b"\0\0\1":
                continue
            finish(pid)
            running[pid] = bytearray(packet[offset:])
        elif pid in running:
            running[pid] += packet[offset:]
    for pid in list(running):
        finish(pid)
    return found


def make_part(ffmpeg, path, codec, number, longer, pids, second_audio=False):
    """number: which part, its content and origin; longer: audio against video in s"""
    noise = f"anoisesrc=r=48000:a=0.3:seed={number + 1}"
    command = [ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-t", str(SECONDS), "-i",
               f"testsrc2=size=160x120:rate=25,noise=alls=30:allf=t:all_seed={number + 1}",
               "-f", "lavfi", "-t", str(SECONDS + longer), "-i", noise]
    if second_audio:
        command += ["-f", "lavfi", "-t", str(SECONDS), "-i", f"anoisesrc=r=48000:a=0.3:seed={number + 100}"]
    command += ["-map", "0", "-map", "1"] + (["-map", "2"] if second_audio else [])
    command += ["-c:v", "mpeg2video", "-g", "25", "-bf", "0", "-b:v", "600k",
                "-c:a", codec, "-ac", "2", "-b:a", "128k", "-pes_payload_size", "0",
                "-output_ts_offset", str(100 + number * 7919 % 5000),
                "-mpegts_start_pid", str(pids[0]), "-mpegts_pmt_start_pid", str(pids[1]),
                "-f", "mpegts", str(path)]
    subprocess.run(command, check=True, timeout=60)


def playlist(names, tag=True):
    text = f"#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:{SECONDS + 1}\n#EXT-X-MEDIA-SEQUENCE:0\n"
    for number, name in enumerate(names):
        text += "#EXT-X-DISCONTINUITY\n" if number and tag else ""
        text += f"#EXTINF:{SECONDS:.3f},\n{name}\n"
    return text + "#EXT-X-ENDLIST\n"


class Handler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass    # quiet


class Server:
    def __init__(self, root):
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), partial(Handler, directory=str(root)))
        self.base = f"http://127.0.0.1:{self.server.server_port}"

    def __enter__(self):
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        return self.base

    def __exit__(self, *args):
        self.server.shutdown()
        self.server.server_close()


def play(args, codec, parts, options=(), tag=True, single=False, commands=False, second_audio_from=None):
    """[(frames written / in the source of video and audio, A/V shift at the start and end in ms)]"""
    captures = {"video": PesCapture(Path(args.video_output), 0xe0),
                "audio": PesCapture(Path(args.audio_output), 0xc0)}
    with tempfile.TemporaryDirectory(prefix="exteplayer3-adverts-") as directory:
        root, names, reference = Path(directory), [], {}
        for number, (longer, pids) in enumerate(parts):
            second = second_audio_from is not None and number >= second_audio_from
            names.append(f"part{number}.ts")
            make_part(args.ffmpeg, root / names[-1], codec, number, longer, pids, second)
            for pid, stream, pts, payload in frames((root / names[-1]).read_bytes()):
                if pid <= pids[0] + 1:
                    kind = "video" if stream == 0xe0 else "audio"
                    reference[fingerprint(kind, codec, payload)] = (number, pts)
        (root / "list.m3u8").write_text(playlist(names, tag))
        (root / "all.ts").write_bytes(b"".join((root / name).read_bytes() for name in names))
        written, foreign = {}, 0
        with Server(root) as base:
            player = Player(args.player, "-a", "0", *options, base + ("/all.ts" if single else "/list.m3u8"))
            try:
                last = asked = time.monotonic()
                while time.monotonic() - last < 5:
                    ended = player.process.poll() is not None
                    if commands and not ended and time.monotonic() - asked > 0.05:
                        asked = time.monotonic()
                        try:
                            player.command("al")
                        except BrokenPipeError:
                            pass
                    for kind, capture in captures.items():
                        for pts, payload in capture.read():
                            last = time.monotonic()
                            source = reference.get(fingerprint(kind, codec, payload))
                            if source is None:
                                foreign += 1
                            elif pts is not None:
                                written.setdefault((source[0], kind), []).append((pts - source[1], source[1]))
                    if ended:
                        break
                    time.sleep(0.02)
            finally:
                try:
                    player.stop()
                finally:
                    for path in (args.video_output, args.audio_output):
                        Path(path).unlink(missing_ok=True)
        result = []
        for number in range(len(parts)):
            source = {kind: sum(1 for key, value in reference.items() if key[0] == kind and value[0] == number)
                      for kind in captures}
            first = {kind: min(value[1] for key, value in reference.items() if key[0] == kind and value[0] == number)
                     for kind in captures}
            for kind in captures:
                # a frame missing at the start of the video would be its keyframe
                assert written[(number, kind)][0][1] == first[kind], (number, kind, "starts late")
            offsets = {kind: [offset for offset, _ in written[(number, kind)]] for kind in captures}
            shift = tuple(round((statistics.median(offsets["audio"][where]) -
                                 statistics.median(offsets["video"][where])) / 90)
                          for where in (slice(0, 8), slice(-8, None)))
            result.append((tuple((len(offsets[kind]), source[kind]) for kind in ("video", "audio")), shift))
        return result, foreign


def check(args, name, codec, parts, start=2, end=2, lost=0, foreign_limit=0, **how):
    result, foreign = play(args, codec, parts, **how)
    print(name, result, "foreign", foreign)
    for number, (counts, shift) in enumerate(result):
        for written, source in counts:
            assert source - lost <= written <= source, (name, number, counts)
        assert abs(shift[0]) <= start and abs(shift[1]) <= end, (name, number, shift)
    assert foreign <= foreign_limit, (name, foreign)
    print(f"PASS {name}")


def check_description(args, name, media, wanted):
    """media: (NAME, attributes) in the order of the playlist"""
    with tempfile.TemporaryDirectory(prefix="exteplayer3-description-") as directory:
        root = Path(directory)
        make_part(args.ffmpeg, root / "part.ts", "aac", 0, 0, PROGRAMME)
        subprocess.run([args.ffmpeg, "-v", "error", "-i", str(root / "part.ts"), "-map", "0:v", "-c", "copy",
                        str(root / "video.ts"), "-map", "0:a", "-c", "copy", str(root / "audio.ts")],
                       check=True, timeout=30)
        text = "#EXTM3U\n#EXT-X-VERSION:4\n"
        for number, (title, attributes) in enumerate(media):
            text += (f'#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="g",LANGUAGE="en",NAME="{title}",{attributes}'
                     f'AUTOSELECT=YES,URI="audio{number}.m3u8"\n')
            (root / f"audio{number}.m3u8").write_text(playlist(["audio.ts"]))
        (root / "video.m3u8").write_text(playlist(["video.ts"]))
        (root / "master.m3u8").write_text(
            text + '#EXT-X-STREAM-INF:BANDWIDTH=500000,CODECS="mp2v,mp4a.40.2",AUDIO="g"\nvideo.m3u8\n')
        with Server(root) as base:
            player = Player(args.player, "-a", "0", base + "/master.m3u8")
            try:
                assert player.wait("PLAYBACK_PLAY")["sts"] == 0
                assert [track["t"] for track in player.wait("a_l")] == [title for title, _ in media]
                chosen = player.wait("a_c")["t"]
            finally:
                try:
                    player.stop()
                finally:
                    for path in (args.video_output, args.audio_output):
                        Path(path).unlink(missing_ok=True)
        assert chosen == wanted, (name, chosen)
    print(f"PASS {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--player", required=True)
    parser.add_argument("--ffmpeg", required=True)
    parser.add_argument("--audio-output", required=True, help="Isolated HOST_AUDIO_OUTPUT compiled into the player")
    parser.add_argument("--video-output", required=True, help="Isolated HOST_VIDEO_OUTPUT compiled into the player")
    args = parser.parse_args()
    for path in (args.audio_output, args.video_output):
        assert not Path(path).exists(), "Use a new isolated output file"

    def adverts(longer, count=5):
        return [(0, PROGRAMME)] + [(longer, PROGRAMME)] * count + [(0, PROGRAMME)]

    three = [(0, PROGRAMME), (0, ADVERT), (0, PROGRAMME)]
    # The dejitter takes back what a join leaves: the end of each part is in step.
    check(args, "AAC, adverts with 30 ms more audio", "aac", adverts(0.03), start=60, end=5)
    check(args, "AAC, adverts with 80 ms less audio", "aac", adverts(-0.08), start=100, end=30)
    check(args, "AAC, adverts with 150 ms more audio", "aac", adverts(0.15), start=200, end=5)
    # Joins the demuxer knows nothing of: one clock for both tracks.
    for longer in (0.15, -0.15):
        check(args, f"no discontinuity tag, {longer * 1000:+.0f} ms audio", "mp2", adverts(longer), tag=False)
        check(args, f"one MPEG-TS, {longer * 1000:+.0f} ms audio", "mp2", adverts(longer), single=True)
    # Other PIDs in the advert.
    for name, how in (("with the tag", {}), ("no tag", {"tag": False}), ("one MPEG-TS", {"single": True})):
        # The MPEG-TS demuxer gives a frame out with the start of the next one
        # or at the end of the file: the last ones of a PID that ends (one in
        # the demuxer, one in the parser) come too late.
        lost = 2 if how else 0
        check(args, f"other PIDs, {name}", "mp2", three, lost=lost, **how)
        check(args, f"other PIDs and PMT, {name}", "mp2",
              [(0, PROGRAMME), (0, ADVERT_PMT), (0, PROGRAMME)], lost=lost, **how)
        check(args, f"other PIDs, start in the advert, {name}", "mp2",
              [(0, ADVERT), (0, PROGRAMME), (0, PROGRAMME)], lost=lost, **how)
        # the PIDs at the end are known from the start, see stream_waits()
        check(args, f"other PIDs, adverts by turns, {name}", "mp2",
              [(0, ADVERT), (0, PROGRAMME), (0, ADVERT), (0, PROGRAMME)], lost=lost, **how)
        check(args, f"other PIDs, track list asked for meanwhile, {name}", "mp2", three, lost=lost,
              commands=True, **how)
    # A second audio track that comes later is no advert.
    for name, how in (("no tag", {"tag": False}), ("one MPEG-TS", {"single": True})):
        check(args, f"second audio track later, {name}", "mp2", [(0, PROGRAMME)] * 3, lost=TRACK_FOLLOW_BESIDE, foreign_limit=TRACK_FOLLOW_BESIDE,
              second_audio_from=1, **how)
    describes = 'CHARACTERISTICS="public.accessibility.describes-video",'
    check_description(args, "description first, by its flag",
                      [("English AD", describes), ("English", "")], "English")
    check_description(args, "description first, by its name",
                      [("English Audio Description", ""), ("English", "")], "English")
    check_description(args, "description as default",
                      [("English AD", "DEFAULT=YES," + describes), ("English", "")], "English")
    check_description(args, "description alone", [("English AD", describes)], "English AD")


if __name__ == "__main__":
    main()
