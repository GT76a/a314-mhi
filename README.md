# a314-mhi

MHI decoder driver for the [A314](https://github.com/niklasekstrom/a314)
(with a Raspberry Pi). Tested on the A314 for the A500 (trapdoor). The
clockport version (A600/A1200) should work but is untested. The Amiga
side, `mhia314.library`, sends the compressed stream through A314 memory to the
Pi; the service `pimhi.py` decodes it there and plays it either on Paula (via
the a314 `piaudio` service) or on a sound card connected to the Pi.

The same `pimhi.py` service is also used by the A314TD driver of
[WHDLoad.Audio](https://github.com/wepl/winstalls/tree/master/audio) (CD audio
of CDTV/CD32 games under WHDLoad).

Authors: GT76 & Claude

## Contents

| Path | |
|---|---|
| `amiga/mhia314.c`, `amiga/libstart.s` | mhia314.library 1.6 (amiga-gcc) |
| `amiga/a314_inline.h` | calls into `a314.device` for GCC (replaces `proto_a314.h`) |
| `amiga/Makefile`, `amiga/build.sh` | build files; need `mhi.h` (MHI SDK) in `amiga/` and the a314 header `a314device/a314.h` |
| `pi/pimhi.py` | decoding service for a314d on the Pi |
| `extras/FixSPFloor` | optional fix for a crash in AmigaAMP's equalizer on 68020/68030 with FPU |

## Pi installation

1. Install the decoders: `sudo apt install mpg123 ffmpeg`
   For the equalizer the Python that runs `pimhi.py` also needs numpy:
   `sudo /opt/a314/venv/bin/pip install numpy`
2. Copy `pi/pimhi.py` to `/opt/a314/pimhi.py`.
3. Add a line to `/etc/opt/a314/a314d.conf` (use the Python of your a314
   installation; the ALSA device is only needed for output on the Pi):

       pimhi /usr/bin/env PIMHI_ALSA_DEVICE=plughw:CARD=Device,DEV=0 /opt/a314/venv/bin/python3 /opt/a314/pimhi.py

   a314d.conf has no comments; keep the `piaudio` line for Paula output.
4. Restart a314d (or reboot the Pi).

Format detection: MP3 is decoded by mpg123; FLAC, Ogg Vorbis, Opus,
M4A/AAC and WAV by ffmpeg (`PIMHI_FFMPEG=off` restores the MP3-only mode).
M4A files need their index at the start:
`ffmpeg -i in.m4a -c copy -movflags +faststart out.m4a`

## Amiga installation

Build `mhia314.library` with amiga-gcc (`make` or `sh build.sh`, no other
assembler or linker needed) and copy `dist/68000/mhia314.library` or
`dist/68020/mhia314.library` to `LIBS:MHI/`. Output selection, read on every MHIAllocDecoder:

    SetEnv SAVE mhia314/Output PAULA   ; Paula, 8 bit 18 kHz (default)
    SetEnv SAVE mhia314/Output USB     ; sound card on the Pi (also ALSA or PI)

## Equalizer (1.6)

The library reports a 3, 5 and 10 band equalizer with preamp; the Pi does the
filtering, the Amiga only sends the slider positions. Each slider covers
-20..+20 dB. Both the library 1.6 and the `pimhi.py` of this release are needed.

Raised sliders push loud music above full scale. A limiter then turns the level
down just before a peak instead of clipping it, so the music gets quieter with
strongly raised sliders but stays clean. Optional settings, added after
`/usr/bin/env` in `a314d.conf`:

| Setting | |
|---|---|
| `PIMHI_EQ_RANGE=12` | range of the sliders in dB (default 20) |
| `PIMHI_LIM_RELEASE=4` | how fast the level recovers, dB per second (default 4) |
| `PIMHI_LIMITER=0` | switch the limiter off |

If AmigaAMP crashes with 80000031 when a slider is moved on a 68020/68030 with
68881/68882: that comes from `mathieeesingbas.library` 47.1 (IEEESPFloor sets
FPU exception bits by mistake), not from this driver. `extras/FixSPFloor`
repairs the function in memory.

## Protocol (Amiga -> Pi, payload of MSG_DATA)

| Command | Meaning |
|---|---|
| `P` / `S` / `A` | play (resume) / stop / pause |
| `O` `P`\|`A` | output on Paula / on the Pi's sound card |
| `Q` | report `I` again when idle (answers may have been lost) |
| `Y` tok | sync: answered with `Y` tok n when all earlier commands are done; n = chunks not acknowledged yet |
| `V` vol | volume 0..100 |
| `E` param value | equalizer: MHI parameter 3..13, value 0..100 (50 = 0 dB) |
| `D` addr len | chunk of stream data in A314 memory |

Pi -> Amiga: `K` = chunk copied, buffer can be reused; `I` = idle, everything
played out; `Y` tok n = answer to `Y`.
