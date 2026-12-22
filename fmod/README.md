# ampaac — AAC Decoding for FMOD

`ampaac` is an FMOD codec plugin that decodes AAC with the Fraunhofer FDK AAC decoder in this repository.
It builds for macOS, iOS, Android, Windows and Linux and lets FMOD play AAC files and HTTP netstreams, which
FMOD's built-in codecs do not (FMOD's platform AAC codecs on iOS and Android decode only files on disk). It
decodes only: the encoder is never compiled. Run-time behavior is verified on macOS with FMOD 2.04.01 and on
Linux x86_64 with FMOD 2.03.14; the iOS, Android and Windows libraries are verified by `make check` only.

This directory is the art.media.platform (AMP) addition to the fork. The fork also changes the FDK AAC Codec,
so the decoder it builds is the "Third-Party Modified Version of the Fraunhofer FDK AAC Codec Library for
Android" (see [Changes to the FDK AAC Codec](#changes-to-the-fdk-aac-codec)).

## What It Decodes

- **Profiles:** AAC-LC, HE-AAC (SBR) and HE-AACv2 (PS), covered by the fixtures. xHE-AAC (USAC) in MP4
  goes through the same decoder path; no fixture covers it yet.
- **Containers:** ADTS (`.aac`), including ID3v2 prefixes and streams that start mid-frame (ICY captures);
  MP4/M4A with `moov` before or after `mdat`, within the first 64 top-level boxes. Fragmented MP4 is
  rejected. An MP4 audio track must have one sample description, ordered chunk runs that cover every
  declared sample, and a valid sync-sample table when present. Files requiring sample-description
  switching are rejected. A truncated media body still decodes its complete access units.
- **Output:** 16-bit PCM in WAV channel order: 1, 2 or 6 channels. A 3–5 channel stream opens as 5.1 with
  the missing channels silent; fdk's mixer downmixes 7 and 8 channels to 5.1 (its default output limit is 6).
  The count is pinned at open, so a mid-stream layout change cannot change FMOD's format.
- **Level:** fdk's loudness normalization is off (`AAC_DRC_REFERENCE_LEVEL` = -1): output keeps the
  encoded level.
- **Gapless:** M4A trims the encoder's priming and padding (edit list or `iTunSMPB`) and compensates
  fdk's output delay, so output is sample-aligned with the encoder's input. ADTS carries no gapless data:
  its priming plays, as it does with Apple's decoder.

## Behavior in FMOD

FMOD 2.03 ends a stream at the length its codec declares at open: it plays on to that length when the
codec's data ends sooner, cuts the tail when the data runs longer, and never asks for the length again. So:

- **Length:** M4A declares its exact length (for a truncated file, the length of the access units it holds).
  ADTS declares an unknown length, so FMOD ends it at the decoder's end of stream: implicit SBR can double a
  frame's samples with no change in its header, so no header count is exact. Its length travels as the tag
  `AMP_AAC_LENGTH_MS` (`FMOD_TAGTYPE_USER`, 32-bit integer). An ADTS open walks the frame headers of the stream's
  first 128 KiB (the bytes FMOD buffers before READY at a 128 KiB stream buffer). Its 100 ms budget is checked
  every 16 frames, between reads that can each wait up to FMOD's network timeout on a still-arriving stream, and a
  transport fault in the walk ends the open. If the walk reaches the end, the tag reports the walked sample count in
  ms. Otherwise the estimate uses mean bytes per PCM sample. A change of header rate or profile stops the walk.
  A 90 s VBR speech file with a quiet opening estimates 97 s at open (the
  first 8 KB alone gave 126 s). A decode from the start to the end tags the decoded total; an end reached after
  an estimated seek replaces only an estimate. A stream without a size gets no walk and no estimate. The walk
  needs a server with Range support: it reads past what FMOD can rewind without one, and the rewind that follows
  is a seek. Measured on FMOD 2.03.14: a sized ADTS stream from a server that does not advertise `Accept-Ranges`
  fails its open with `FMOD_ERR_FILE_COULDNOTSEEK`. With `FMOD_ACCURATETIME`, ADTS walks a sized stream's frame
  headers at open to its end, unless the sampling rate or profile changes on the way or the samples, with the
  decoder's lead, would pass FMOD's 32-bit PCM positions (about 27 h at 44.1 kHz): the walk stops there.
- **Seeking:** M4A seeks are sample-exact: decoding restarts 8 access units ahead of the target (xHE-AAC: from
  the sync sample at or before that point) and drops the pre-roll output. An ADTS seek to within 256 KiB of
  the nearest known frame walks frame headers forward, for up to 100 ms and at most 256 KiB, and lands exactly
  wherever the walk reaches. A farther target, or one past the budget, is estimated from the same mean
  (close for CBR, approximate for VBR), so a netstream's first request after the seek is for the target's
  bytes: a walk's read on a still-arriving stream would wait for them, and its budget cannot cut a read short.
  `FMOD_ACCURATETIME` indexes the stream as far as that walk reaches, and seeks inside it land exactly.
  A frame that decodes at another size under the opening header (implicit SBR switching) drops the walked
  positions past it and ends walking for the stream: later seeks use decoded positions or the estimate.
- **Sample-rate changes** (implicit SBR found after open) arrive as FMOD's `Sample Rate Change` FLOAT tag.
- **Netstreams** (measured on FMOD 2.03.14 against a Range server):
  - At open FMOD reads each file's tail: a Range from `floor((size − 128) / 2048) × 2048` to the end
    (128–2,175 bytes; some sizes get a second, shorter one). The open waits on it, up to the network
    timeout, unless the server answers it; a 503 there changes nothing.
  - A seek outside FMOD's receive ring (twice the stream buffer) is a new Range request, from the target
    rounded down to the ring size; within the ring, none. ampaac reads through forward jumps of up to
    256 KiB rather than seeking.
  - A seek whose request fails or outlives the network timeout leaves the channel stranded: it reads as
    playing at the target and never ends, and `Sound::getOpenState` returns the error (24 after a 503, 43
    after the timeout). FMOD's own codecs behave the same. Both FMOD's MP3 codec and ampaac send a failed
    request once more first (ampaac not after a timeout, see Errors), so a single 503 recovers.
  - A body that stalls past the network timeout: `getOpenState` returns 43 from then on. FMOD's MP3 codec
    stops the channel; an ampaac stream plays on from stale bytes (below), and its open state reads ERROR
    for only a few milliseconds, so check the result `getOpenState` returns, not only the state.
- **A body cut short:** when an HTTP body ends before its Content-Length, FMOD neither fails nor
  reconnects, and reads keep succeeding up to that length, so the codec cannot see the cut. Once FMOD's
  receive ring has wrapped, the missing bytes are its stale contents, cycling; before that, zeros or an
  early end of file. FMOD's MP3 and WAV codecs and ampaac's ADTS decode the stale bytes as audio, so the
  missing span loops the ring's audio to the declared end (measured at 16 and 128 KiB stream buffers).
  M4A access units read from stale bytes fail to decode, and fdk's concealment holds the output near
  silence (under −66 dBFS) to the declared end. A server must never cut a body.
- **Data ending before an M4A's declared length** (a failed decoder, a cut before the ring wraps): ampaac plays
  silence to that length. What FMOD itself plays past a codec's early end is unmeasured. ADTS ends with its data.
- **Errors:** open returns `FMOD_ERR_FORMAT` for data that is not AAC. Before the data shows `ftyp` or an
  ADTS frame chain, a network failure (`FMOD_ERR_NET_SOCKET_ERROR`, `FMOD_ERR_NET_CONNECT`, `FMOD_ERR_HTTP*`)
  ends the open as it is, and any other file error answers `FMOD_ERR_FORMAT`, which FMOD's codec API treats
  as "not this format": it tries its next codec, which may still read the stream its own way. Measured (FMOD
  2.03.14, network timeout 3 s): FMOD's next codec meets the same stall, so answering `FMOD_ERR_FORMAT` for a
  stall inside the probe failed the open after two timeouts instead of one, with the same final result. A
  fault while reading through an ID3v2 tag's body answers `FMOD_ERR_FORMAT` as well: FMOD's MPEG codec skips a
  tag with a hard seek, a new request. A fault at or past the last tag's end passes through, since that codec
  requests the same bytes. Every failed read is first retried once, at once, from the same offset (on a
  netstream, a new request, as FMOD's MP3 codec does), except after a timeout (`FMOD_ERR_NET_SOCKET_ERROR`),
  which a retry would only repeat. Past the AAC evidence, a second failure passes through unchanged.
- **Damage and limits:** a stream with a size or an access-unit table conceals damaged frames and decodes
  what follows. An ADTS stream of unknown size (a live source) ends after 10 s of unbroken concealment
  (logged in FMOD's debug log); any stream ends after 16 decoder failures in a row, and ADTS when a resync
  finds no frame in 1 MiB (over a hundred maximum-size frames; not logged). These ends read as a normal end
  of file, leave the length an estimate, and a later seek past them plays.
- **Memory:** the codec's state and tables come from FMOD's allocator; fdk's decoder calls `calloc`.
  The reader and PCM carry are reused across reads. ADTS keeps at most 4,096 seek anchors (32 KiB);
  MP4 retains its `moov` (at most 32 MiB) and four bytes per access-unit offset (at most 32 MiB).
- **Stack:** A decode peaks near 50 KB on arm64 and x86_64. `make test` enforces a 64 KiB limit outside ASan.
  FMOD's default STREAM (96 KiB) and NONBLOCKING (112 KiB) thread stacks hold that with under 2× headroom on
  STREAM; raise both with `FMOD_Thread_SetAttributes` before the first System is created (192 KiB leaves 3.9×).

FMOD reports a sound opened by a plugin codec as `FMOD_SOUND_TYPE_UNKNOWN`.
Two `FMOD_TAGTYPE_USER` tags describe the audio. `AMP_AAC_PROFILE` (string) reports `AAC-LC`, `HE-AAC`, `HE-AACv2`,
`xHE-AAC` or `AAC` at open. Clean frames update it after startup, even at unchanged Hz. Drain frames are ignored.
`AMP_AAC_BITRATE_BPS` (32-bit integer) measures access-unit payload alone, excluding headers, CRCs and cover art.
M4A reports the encoded average at open. ADTS checks its running mean every 256 handouts and at the end,
sending changes only. Each frame uses its own duration. Replayed regions count again and skipped regions do not.

## Registering

Every build exports `AMPAAC_GetCodecDescription`; the shared libraries also export FMOD's standard
`FMODGetCodecDescription`, so `System::loadPlugin` can load them.

```c
FMOD_CODEC_DESCRIPTION* AMPAAC_GetCodecDescription(void);

unsigned int handle = 0;
FMOD_System_RegisterCodec(system, AMPAAC_GetCodecDescription(), &handle, 1000);
```

Registering before or after `System::init` both work. FMOD's manual lists its built-in priorities
(`System::registerCodec`): WAV 600, Ogg Vorbis 800, AIFF 1000, FLAC 1100, AudioQueue 2200, MediaCodec 2250,
MPEG 2400. Priority 1000 places ampaac after WAV (measured: between 500 and 700) and Ogg, level with AIFF
(each rejects the other's data), and before FLAC, MPEG (measured: between 2150 and 2500) and the platform
codecs, which cannot netstream AAC. Formats tried after ampaac pay its probe: an MP3 open over HTTP made 6
requests instead of 4. FMOD then rewinds the stream for its next codec. A server without Range support is
rewound only inside the sound's file buffer (`FMOD_CREATESOUNDEXINFO::filebuffersize`, 2 KiB by default), and
ampaac reads through up to 4 ID3v2 tags (up to 256 KiB each), then up to 16 KiB, before it rejects a stream:
unhinted, an MP3 from a server without Range failed to open, live or sized (`FMOD_ERR_FILE_COULDNOTSEEK`). The
same 16 KiB bounds what opens as ADTS: three frame headers must fit in it from the first frame found, so a stream
of multi-block frames over about 5.4 KB that starts mid-frame (an ICY capture) can fail to open. Hint
the codec for content you know is not AAC (`FMOD_CREATESOUNDEXINFO::suggestedsoundtype`, e.g.
`FMOD_SOUND_TYPE_MPEG`): FMOD tries it
first, and an AAC stream hinted MPEG still opens through ampaac. A larger file buffer also opens the live MP3,
but it moves FMOD's tail read at open to `floor((size - 128) / buffer) * buffer`. FMOD for Unity's C# wrapper
has no `registerCodec`: P/Invoke `FMOD5_System_RegisterCodec(IntPtr system, IntPtr description, out uint
handle, uint priority)` from FMOD's library, and `AMPAAC_GetCodecDescription` from `ampaac` (`__Internal` on
iOS, where `libampaac.a` links into the app).

## Building

**Prerequisite:** the FMOD Engine SDK's core headers (`api/core/inc`: `fmod.h`, `fmod_codec.h`, …). They
come with the SDK under the FMOD EULA and are never committed here. The Makefile looks for the 2.04.01
SDK unpacked at `~/Applications/fmodstudioapi20401mac`; `FMOD_API_INC=<dir>` points it elsewhere. Every leg
builds against these headers: the plugin uses only FMOD's codec API, whose header 2.04 left unchanged.

```sh
make osx                                                 # one leg: osx | ios | android | windows | linux
make all                                                 # every leg
make check                                               # check every built library (below)
make install                                             # copy into UNITY_LIBS/<subdir>/ (temp + rename)
```

A build writes only under `build/`; `make install` copies into the Unity project's libs tree
(`UNITY_LIBS`). `make help` lists the targets and overrides.

| Leg | Output (install subdir) | Toolchain | Floor |
|---|---|---|---|
| macOS | `OSX/libampaac.dylib` (x86_64 + arm64) | Xcode clang | macOS 10.15 (arm64: 11.0) |
| iOS | `iOS/libampaac.a` (arm64, one prelinked object, one global symbol) | Xcode clang | iOS 12.4 |
| Android | `Android/arm64-v8a/libampaac.so` (16 KB page aligned) | NDK r27c | API 27 |
| Windows | `Windows/x86_64/ampaac.dll` (`ampaac.pdb` beside it, not shipped) | llvm-mingw 20260922 (UCRT) | Windows 10 |
| Linux | `Linux/x86_64/libampaac.so` | zig 0.16.0 | glibc 2.28 |

The Android leg takes the NDK from the Unity editor of the AMP Unity project (`UNITY_PROJ`), or from
`ANDROID_NDK=<ndk>`. The FMOD SDK and the cross toolchains are pinned by release and download hash and
unpacked outside the repository; the Makefile looks for them under `~/Applications/<download name>`, or at
`FMOD_API_INC`, `LLVM_MINGW_ROOT` and `ZIG`:

| Toolchain | Download | SHA-256 |
|---|---|---|
| FMOD Engine 2.04.01 (build 171161) | `fmodstudioapi20401mac-installer.dmg` (fmod.com, account required; its `FMOD Programmers API` folder) | `4fc037ad52c32513632faa5d93ac910c683a2da46fc884b77dc625fb70d7ae38` |
| llvm-mingw 20260922 (LLVM 23.1.2) | [`llvm-mingw-20260922-ucrt-macos-universal.tar.xz`](https://github.com/mstorsjo/llvm-mingw/releases/tag/20260922) | `52e5f5a7b131021d0c39a37a38fa380a1da7885cd04bd61afd0cd4ecfb8bc1f3` |
| zig 0.16.0 | [`zig-aarch64-macos-0.16.0.tar.xz`](https://ziglang.org/download/0.16.0/zig-aarch64-macos-0.16.0.tar.xz) | `b23d70deaa879b5c2d486ed3316f7eaa53e84acf6fc9cc747de152450d401489` |

Every leg builds with stack protection, keeps the builder's paths out of the binary, and stamps
`ampaac fdk-aac <revision>` into it (the fork's short commit hash, `-dirty` for uncommitted changes).
`make check` verifies each built library against its row above: architecture, OS floor (the Windows floor
follows from its UCRT imports), dependencies, no C++ runtime (imports, and the PDB of the statically linked
Windows DLL), exports, stack protection, embedded paths, and a revision stamp equal to `HEAD`.

## Testing

- `make test` — host tests on macOS (both slices when Rosetta is present; `SAN=1` adds ASan + UBSan, and
  traps unsigned wraps in ampaac's C): per fixture the rate, channels, tone, length, seeks and trickled
  reads; gapless alignment against chirp fixtures; unknown size, truncation and corruption; read faults and
  their retry; damage and the stream-ending limits; rate changes; far seeks; peak stack depth. A watchdog
  fails a run that passes 600 s.
- `make harness` — the host tests, then the shipped `libampaac.dylib` on the shipped FMOD for Unity macOS
  library through `test/fmod_harness.c` (`HARNESS_CODEC` and `FMOD_MAC_LIB` override them): the runtime
  check `make linux-test` runs (`test/harness_check.py`), which is step 6 of the FMOD update
  (`amp.3D.unity.assets/Assets/Plugins/FMOD/README.md`).
- `make linux-test` — the host tests on x86_64 Linux, then FMOD's own Linux library playing every fixture
  as an HTTP netstream (`test/serve_range.py`), with seeks, a length re-query and a WAV control, in an amd64
  container (`test/harness_check.py`).
- `make fuzz` (`test/fuzz.sh`, `FUZZ_SECONDS`) — libFuzzer + ASan + UBSan in a Linux container, seeded with
  the fixtures and two longer streams. Inputs grow up to 512 KiB at once (`-max_len`, `-len_control=0`), and
  the fuzz build lowers the ADTS resync limit to 32 KiB so they reach it; four leading control bytes steer
  the source (size, trickle, faults once or for good), the seeks and the limits.
- `test/fmod_harness.c` — drives a real FMOD library with the codec registered: open, play, seek, length,
  pause, and a System release during an open or a seek; its header lists the settings.
- `test/make_fixtures.py` — regenerates `test/fixtures/` (macOS `afconvert`).

## AAC Encoding Assessment

AAC encoding is feasible with the encoder already present in this repository. FMOD's [codec API](https://www.fmod.com/docs/2.04/api/plugin-api-codec.html) reads compressed audio and returns PCM; it has no encoder or compressed-output callback. Encoding therefore needs a PCM source and an encoder API alongside the decoder plugin.

For recording a channel or the mixed output, attach a native pass-through DSP to that channel or channel group. Its callback copies PCM into a preallocated queue; a worker converts the floats to interleaved `INT_PCM`, calls `aacEncEncode`, and writes the encoded bytes. FMOD's [DSP audio callbacks run on the mixer thread](https://www.fmod.com/docs/2.04/api/dsp-plugin-api-guide.html#thread-safety), so encoding, allocation, locks, file writes and network writes belong on the worker. The AMP client's `av.FMOD/~support~/tap.cpp` already demonstrates the copy-and-queue pattern. Its visualization queue has one consumer: an encoder needs its own queue or an explicit fan-out, and must report any dropped PCM rather than silently shortening a recording. Capture the intended signal: a channel tap records that channel; a master-group tap records the mix after preceding DSPs.

An optional companion library keeps encoder code out of playback-only builds and preserves the decoder's existing entry points. It needs `libAACenc`, `libMpegTPEnc`, `libSBRenc`, `libSACenc` and the shared `libFDK`, `libPCMutils`, `libSYS` modules, with the same architecture, symbol visibility, stack protection and binary checks. Export a small C API for configuration, PCM input, packet output, draining and close. Hide FDK symbols as the decoder does, including in the iOS prelinked archive. Keep each encoder instance and its input/output buffers owned by one worker; query `aacEncInfo` for frame size, output capacity, configuration bytes and delay.

Start with mono/stereo AAC-LC at the capture rate, normally 44.1 or 48 kHz. LC uses 1,024 input frames per packet (23.2 or 21.3 ms respectively); that packet duration excludes encoder delay, FMOD buffering and queue latency. HE-AAC and HE-AACv2 are available for lower bitrates; the encoder's AOT switch does not support xHE-AAC/USAC. Afterburner trades CPU for quality; choose it from measurements on the slowest supported device. FMOD's float PCM must be checked for nonfinite values, scaled and clipped to the library's signed integer range, with explicit channel ordering. A capture-rate or channel-layout change needs resampling/remapping or a new encoded segment, rather than changing an established file's format silently. These are implementation choices, not measured encoder performance claims.

ADTS output is the smaller first implementation for streaming or `.aac` recordings, but it cannot preserve exact priming and padding. For sample-aligned recordings, request raw access units plus the AudioSpecificConfig and add an MP4/M4A muxer. FDK generates AAC packets, not MP4 files; this repository's MP4 reader is not a muxer. Track the input-frame total and the encoder's delay fields, finish partial input, drain until `AACENC_ENCODE_EOF`, and write matching gapless metadata. The encoder and its [API documentation](../cpp/libAACenc/include/aacenc_lib.h) provide the packet and delay information.

Acceptance should cover encode/decode round trips, channel order, clipping, variable input block sizes, exact M4A presentation length, ADTS output, partial-final-frame draining, concurrent playback, queue overflow, cancellation and device format changes. Measure worker CPU, queue occupancy, memory, added library size and mixer callback time on target devices. Adding a PCM capture/worker with ADTS output is a moderate extension; reliable M4A output adds muxing and gapless accounting. The recommendation is an optional AAC-LC encoder with native capture, then M4A support when sample-aligned recording is required. Encoding is assessed here and is not implemented by the decoder build.

## Licensing

The decoder is the Third-Party Modified Version of the Fraunhofer FDK AAC Codec Library for Android, under the
license in [`../NOTICE`](../NOTICE). A product that ships a binary built here takes on its conditions:

- Ship the complete text of `NOTICE` in the product's documentation or other materials.
- Offer the complete source free of charge to everyone who receives the binary: this repository at the
  revision stamped in the binary.
- Do not use Fraunhofer's name to endorse or promote the product, and charge no copyright license fee for
  the library.
- The license grants no patent rights (`NOTICE` §3). Patent licenses for AAC decoding are available through
  Via Licensing Alliance or the patent owners; obtain the ones that apply before distributing a product that
  decodes AAC.

## Changes to the FDK AAC Codec

`NOTICE` §2 requires a modified version to carry prominent notices of its changes and their dates.

- **2026-09-27** — `fmod/` added: the FMOD codec plugin, its build, tests and fixtures. The plugin compiles
  the decoder modules under `cpp/` (`libAACdec`, `libArithCoding`, `libDRCdec`, `libFDK`, `libMpegTPDec`, `libPCMutils`,
  `libSACdec`, `libSBRdec`, `libSYS`) with the library's own `SUPPRESS_BUILD_DATE_INFO` switch defined.
- **2026-12-22** — `cpp/libMpegTPDec/src/tpdec_lib.cpp` ([PR #188](https://github.com/mstorsjo/fdk-aac/pull/188)): in an ADTS frame of several raw data blocks, the bits
  already used count from the frame's start, not from the current block's. The decoder no longer waits for
  the next frame before decoding a frame's last block, so a stream's final block decodes.
- **2026-12-22** — `check-archive.sh`: the release-archive check skips `fmod/`, which the autotools tarball does not ship.

This fork records each FDK change here and dates the notice at the changed site.
