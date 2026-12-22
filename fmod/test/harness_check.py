#!/usr/bin/env python3
"""
harness_check — the runtime check of both legs: test/linux.sh runs it in an amd64 container, `make harness` on macOS.

    harness_check.py <build-dir> <libfmod> <libampaac> <fixtures-dir>

1. ampaac_test (the host tests) on the leg's machine.
2. fmod_harness with an FMOD library (each leg passes FMOD for Unity's own) and ampaac registered at the client's
   priority: every fixture opened as an HTTP netstream from serve_range.py and played to the end, one mid-stream
   seek per container, a length re-query, two ADTS streams that change profile (one replayed from the start after the
   change), and a WAV control that FMOD's built-in codec must still open.
One line per check; exits 1 if any check fails.
"""
import hashlib
import math
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
import wave
from fractions import Fraction
from pathlib import Path

PRIORITY = "1000"          # the client's registration priority (after WAV and Ogg, before FLAC and MPEG)
PORT = 8791
TYPE_PLUGIN = 0            # FMOD reports FMOD_SOUND_TYPE_UNKNOWN for a sound a plugin codec opened
TYPE_WAV = 15
UNKNOWN_LENGTH = 0xFFFFFFFF
TONE_MS = 3000             # make_fixtures.py SECONDS
CHIRP_MS = 1500            # make_fixtures.py CHIRP_SECONDS
# make_fixtures.py MULTICHANNEL: 1 s parts; fdk's mixer pins 3 and 5 channels to 6 (3/0/2.1).
LAYOUTS = {"adts_lc_44k_3ch.aac": (1000, 6), "adts_lc_44k_5ch_then_stereo.aac": (2000, 6),
           "adts_lc_44k_silence.aac": (2000, 2)}
CONTROL_MS = 2000
ADTS_TAIL_MS = 200         # ADTS carries no gapless data: encoder priming + last-frame padding play
END_SLACK_MS = 150         # last polled position vs. the end (5 ms polls, 1024-sample mixer blocks)
SEEK_TO_MS = 2000          # fmod_harness seeks 1 s into playback
ADTS_RATES = (96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350)
# adts_lc_44k_silence.aac's frame with sampling frequency index 3 (48 kHz)
SILENT_48K = bytes.fromhex("fff94ca001a00021000340681c")
RESTART_AT_S = 4.0         # past the same-rate sequence's change at 1.9 s


class Report:
    def __init__(self):
        self.checks = 0
        self.failed = 0

    def check(self, subject, name, ok, detail):
        self.checks += 1
        self.failed += 0 if ok else 1
        print(f"{'PASS' if ok else 'FAIL'}  {subject:<28} {name:<14} {detail}", flush=True)


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()[:16]


def write_control(path):
    """A 1 kHz stereo 16-bit WAV, CONTROL_MS long."""
    rate = 48000
    frames = bytearray()
    for n in range(rate * CONTROL_MS // 1000):
        sample = int(12000 * math.sin(2 * math.pi * 1000 * n / rate))
        frames += struct.pack("<hh", sample, sample)
    with wave.open(str(path), "wb") as out:
        out.setnchannels(2)
        out.setsampwidth(2)
        out.setframerate(rate)
        out.writeframes(bytes(frames))


def harness(args, scenario, name, seek_ms=None, env=None):
    cmd = [str(args.build / "fmod_harness"), args.fmod, args.codec, scenario, f"http://127.0.0.1:{PORT}/{name}"]
    if seek_ms is not None:
        cmd.append(str(seek_ms))
    done = subprocess.run(cmd, capture_output=True, text=True, timeout=120,
                          env=dict(os.environ, AMPAAC_PRIORITY=PRIORITY, **(env or {})))
    fields, errors = {}, []
    for line in done.stdout.splitlines():
        if line.startswith("error="):
            errors.append(line)
            continue
        for pair in line.split():
            key, _, value = pair.partition("=")
            fields.setdefault(key, value)   # the first: the play loop repeats openstate and result
    if done.returncode != 0:
        errors.append(f"exit {done.returncode}: {done.stderr.strip()}")
    return fields, errors


def number(fields, key, cast=int):
    try:
        return cast(fields[key])
    except (KeyError, ValueError):
        return None


def opened(report, subject, fields, errors, want_type, want_channels, ampaac=True):
    report.check(subject, "harness", not errors, "; ".join(errors) or "no FMOD errors")
    report.check(subject, "registered", fields.get("register") == "0", f"register={fields.get('register')} "
                 f"priority={fields.get('priority')}")
    ready = fields.get("openstate") == "0"
    report.check(subject, "open", ready, f"openstate={fields.get('openstate')} in {fields.get('open_s')} s")
    ok = number(fields, "type") == want_type and number(fields, "channels") == want_channels
    detail = f"type={fields.get('type')} channels={fields.get('channels')} bits={fields.get('bits')}"
    if ampaac:
        # Only ampaac sets this tag: the plugin that opened the stream is ours.
        tag = number(fields, "tag_open_ms")
        ok = ok and bool(tag)
        detail += f"; AMP_AAC_LENGTH_MS at open {tag}"
    report.check(subject, "codec", ok, detail)
    return ready


def payload(path):
    """Bytes and seconds of a fixture's access units, from its own tables: ADTS frame headers, or the first sound
    track's stsz and stts."""
    data = Path(path).read_bytes()
    if path.suffix == ".aac":
        at, size, seconds = 0, 0, 0
        while at + 7 <= len(data) and data[at] == 0xFF and data[at + 1] & 0xF0 == 0xF0:
            blocks = (data[at + 6] & 3) + 1
            # protected: a header CRC and, with N > 1 blocks, N - 1 block positions and N block CRCs
            header = 7 if data[at + 1] & 1 else 9 + (4 * blocks - 2 if blocks > 1 else 0)
            length = ((data[at + 3] & 3) << 11) | (data[at + 4] << 3) | (data[at + 5] >> 5)
            size += length - header
            seconds += Fraction(1024 * blocks, ADTS_RATES[(data[at + 2] >> 2) & 0xF])
            at += length
        return size, seconds

    def boxes(buf):
        at = 0
        while at + 8 <= len(buf):
            length, kind = struct.unpack(">I4s", buf[at:at + 8])
            yield kind.decode("latin-1"), buf[at + 8:at + length]
            at += length

    def child(buf, kind):
        return next((body for name, body in boxes(buf) if name == kind), b"")

    moov = child(data, "moov")
    for name, trak in boxes(moov):
        mdia = child(trak, "mdia") if name == "trak" else b""
        if child(mdia, "hdlr")[8:12] != b"soun":
            continue
        mdhd = child(mdia, "mdhd")
        timescale = struct.unpack(">I", mdhd[20:24] if mdhd[0] == 1 else mdhd[12:16])[0]
        stbl = child(child(mdia, "minf"), "stbl")
        stsz, stts = child(stbl, "stsz"), child(stbl, "stts")
        uniform, count = struct.unpack(">II", stsz[4:12])
        size = uniform * count or sum(struct.unpack(f">{count}I", stsz[12:12 + 4 * count]))
        runs = struct.unpack(f">{2 * struct.unpack('>I', stts[4:8])[0]}I", stts[8:])
        return size, Fraction(sum(runs[i] * runs[i + 1] for i in range(0, len(runs), 2)), timescale)
    return None, None


def expected_profile(name):
    """The profile make_fixtures.py encoded (afconvert aac, aach, aacp)."""
    if "_hev2_" in name:
        return "HE-AACv2"
    return "HE-AAC" if "_he_" in name else "AAC-LC"


def check_tags(report, name, path, fields, want=None):
    profiles = [fields.get(f"profile_{when}") for when in ("open", "end")]
    want = want or [expected_profile(name)] * 2
    report.check(name, "profile", profiles == want, f"AMP_AAC_PROFILE at open, at the end: {profiles} (want {want})")
    size, seconds = payload(path)
    want_bps = int(size * 8 / seconds + Fraction(1, 2))
    at_open, at_end = fields.get("bitrate_open_bps"), number(fields, "bitrate_end_bps")
    ok = at_end == want_bps
    if path.suffix == ".m4a":
        ok = ok and at_open == str(at_end)
    else:
        ok = ok and at_open == "-"   # these short streams reach no publication before the end
    report.check(name, "bitrate", ok, f"AMP_AAC_BITRATE_BPS at open {at_open}, at the end {at_end}; payload {size} B over "
                 f"{float(seconds * 1000):.1f} ms = {want_bps} bps")


def expected(name):
    """Content length (ms) and FMOD channel count of a fixture."""
    if name in LAYOUTS:
        return LAYOUTS[name]
    return (CHIRP_MS if name.startswith("chirp_") else TONE_MS), (1 if "mono" in name else 2)


def check_play(report, args, name):
    want_ms, channels = expected(name)
    fields, errors = harness(args, "play", name)
    if not opened(report, name, fields, errors, TYPE_PLUGIN, channels):
        return
    check_tags(report, name, args.media / name, fields)
    declared = number(fields, "length_open_ms")
    tag_end = number(fields, "tag_end_ms")
    if name.endswith(".m4a"):
        report.check(name, "length", declared == want_ms, f"declared {declared} ms (exact {want_ms})")
        end_ms = want_ms
    else:
        # ADTS declares no length. These short files end inside the open's 128 KiB walk: its tag is their length.
        ok = tag_end is not None and declared == UNKNOWN_LENGTH and number(fields, "tag_open_ms") == tag_end and \
            want_ms <= tag_end <= want_ms + ADTS_TAIL_MS
        report.check(name, "length", ok, f"declared {'unknown' if declared == UNKNOWN_LENGTH else declared}; "
                     f"AMP_AAC_LENGTH_MS at open {fields.get('tag_open_ms')}, at end {tag_end} (content {want_ms} + priming/padding)")
        end_ms = tag_end or want_ms
    last = number(fields, "last_position_ms")
    stopped = number(fields, "stopped_after_s", float)
    ok = last is not None and end_ms - END_SLACK_MS <= last <= end_ms and stopped is not None and \
        want_ms / 1000 - 0.2 <= stopped <= end_ms / 1000 + 1.5
    report.check(name, "played", ok, f"last position {last} ms; channel stopped after {stopped} s")


def check_seek(report, args, name):
    fields, errors = harness(args, "seek", name, SEEK_TO_MS)
    subject = f"{name} (seek)"
    if not opened(report, subject, fields, errors, TYPE_PLUGIN, 2):
        return
    last = number(fields, "last_position_ms")
    stopped = number(fields, "stopped_after_s", float)
    # Unseeked, the channel would stop after ~3 s; seeking 1 s in to 2 s leaves ~1 s to play. Where the
    # codec lands is the host tests' job (bit-exact against a continuous decode); this checks FMOD's side.
    remaining = 1.0 + (TONE_MS - SEEK_TO_MS) / 1000
    ok = last is not None and last >= TONE_MS - END_SLACK_MS and stopped is not None and \
        remaining - 0.3 <= stopped <= remaining + ADTS_TAIL_MS / 1000 + 0.3
    report.check(subject, "seek", ok, f"seek {fields.get('seek_to_ms')} ms at {fields.get('seek_at_s')} s; "
                 f"stopped after {stopped} s at {last} ms")


def check_getlength(report, args, name):
    fields, errors = harness(args, "getlength", name)
    subject = f"{name} (getlength)"
    if not opened(report, subject, fields, errors, TYPE_PLUGIN, 2):
        return
    lengths = [number(fields, f"length_{when}_ms") for when in ("open", "repeat", "after1s", "end")]
    # ADTS declares no length: FMOD reports it unknown until the decoder's end of stream, then the length played.
    ok = lengths[:3] == [UNKNOWN_LENGTH] * 3 and lengths[3] == number(fields, "tag_end_ms")
    report.check(subject, "length", ok, f"at open, again, after 1 s of play, at the end: {lengths} ms; "
                 f"AMP_AAC_LENGTH_MS at end {fields.get('tag_end_ms')}")


def write_sequences(media):
    """ADTS streams that change profile: LC at 44.1 kHz then HE at 48 kHz, and LC at 48 kHz then HE at 48 kHz (a 24 kHz
    core); the second is the same output rate, so only the profile and the frame size change."""
    he = (media / "adts_he_48k_stereo.aac").read_bytes()
    sequences = {"seq_lc44_he48.aac": (media / "adts_lc_44k_stereo.aac").read_bytes() + he,
                 "seq_lc48_he48.aac": SILENT_48K * 89 + he * 2}
    for name, data in sequences.items():
        (media / name).write_bytes(data)
    return sorted(sequences)


def check_sequence(report, args, name):
    fields, errors = harness(args, "play", name)
    if not opened(report, name, fields, errors, TYPE_PLUGIN, 2):
        return
    check_tags(report, name, args.media / name, fields, ["AAC-LC", "HE-AAC"])   # the end's bitrate covers every frame
    initial, final = number(fields, "tag_open_ms"), number(fields, "tag_end_ms")
    ok = initial and final == (6455 if name == "seq_lc44_he48.aac" else 8128) and 4 * abs(initial - final) < final
    report.check(name, "length", ok, f"AMP_AAC_LENGTH_MS at open {initial}, at end {final}")


def check_restart(report, args, name):
    fields, errors = harness(args, "seek", name, 0, env={"AMPAAC_SEEK_AT": str(RESTART_AT_S)})
    subject = f"{name} (restart)"
    if not opened(report, subject, fields, errors, TYPE_PLUGIN, 2):
        return
    seconds = payload(args.media / name)[1]
    stopped = number(fields, "stopped_after_s", float)
    ok = fields.get("profile_end") == "HE-AAC" and number(fields, "bitrate_end_bps") and stopped is not None and \
        abs(stopped - RESTART_AT_S - seconds) <= 0.3 + ADTS_TAIL_MS / 1000
    report.check(subject, "profile", ok, f"seek to 0 at {fields.get('seek_at_s')} s; at the end AMP_AAC_PROFILE "
                 f"{fields.get('profile_end')}, AMP_AAC_BITRATE_BPS {fields.get('bitrate_end_bps')}; stopped after {stopped} s")


def check_control(report, args, name):
    fields, errors = harness(args, "play", name)
    if not opened(report, name, fields, errors, TYPE_WAV, 2, ampaac=False):
        return
    last = number(fields, "last_position_ms")
    report.check(name, "played", last is not None and last >= CONTROL_MS - END_SLACK_MS,
                 f"FMOD's WAV codec (ampaac registered); last position {last} ms")


def main():
    if len(sys.argv) != 5:
        sys.exit(__doc__.strip().splitlines()[2].strip())
    args = type("Args", (), {})()
    args.build, args.fmod, args.codec, fixtures = Path(sys.argv[1]), sys.argv[2], sys.argv[3], Path(sys.argv[4])
    report = Report()

    print(f"harness_check: {platform.machine()} {platform.platform()}; "
          f"codec {sha256(args.codec)}; FMOD {sha256(args.fmod)} (sha256/64)", flush=True)

    done = subprocess.run([str(args.build / "ampaac_test"), str(fixtures)], capture_output=True, text=True, timeout=300)
    summary = (done.stdout.strip().splitlines() or ["no output"])[-1]
    report.check("ampaac_test", "host tests", done.returncode == 0 and summary.endswith(" 0 failures"), summary)
    if done.returncode != 0:
        print(done.stdout + done.stderr)

    scratch = tempfile.TemporaryDirectory(prefix="harness_check-")
    media = args.media = Path(scratch.name) / "media"
    shutil.copytree(fixtures, media)
    write_control(media / "control_1k_48k.wav")
    server = subprocess.Popen([sys.executable, str(Path(__file__).with_name("serve_range.py")), str(media), str(PORT),
                               str(Path(scratch.name) / "requests.jsonl")])
    try:
        for _ in range(100):
            try:
                urllib.request.urlopen(f"http://127.0.0.1:{PORT}/control_1k_48k.wav", timeout=1).read(1)
                break
            except OSError:
                time.sleep(0.1)
        for name in sorted(p.name for p in media.iterdir() if p.suffix in (".aac", ".m4a")):
            check_play(report, args, name)
        check_seek(report, args, "adts_lc_44k_stereo.aac")
        check_seek(report, args, "m4a_he_48k_stereo.m4a")
        check_getlength(report, args, "adts_lc_44k_stereo.aac")
        sequences = write_sequences(media)
        for name in sequences:
            check_sequence(report, args, name)
        check_restart(report, args, "seq_lc48_he48.aac")
        check_control(report, args, "control_1k_48k.wav")
    finally:
        server.terminate()
        server.wait()
        scratch.cleanup()

    print(f"harness_check: {report.checks} checks, {report.failed} failed")
    sys.exit(1 if report.failed else 0)


if __name__ == "__main__":
    main()
