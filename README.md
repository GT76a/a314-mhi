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
| `amiga/mhia314.c`, `amiga/libstart.s` | mhia314.library 1.5 (amiga-gcc) |
| `amiga/a314_inline.h` | calls into `a314.device` for GCC (replaces `proto_a314.h`) |
| `amiga/Makefile`, `amiga/build.sh` | build files; need `mhi.h` (MHI SDK) in `amiga/` and the a314 header `a314device/a314.h` |
| `pi/pimhi.py` | decoding service for a314d on the Pi |

## Pi installation

1. Install the decoders: `sudo apt install mpg123 ffmpeg`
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

## Protocol (Amiga -> Pi, payload of MSG_DATA)

| Command | Meaning |
|---|---|
| `P` / `S` / `A` | play (resume) / stop / pause |
| `O` `P`\|`A` | output on Paula / on the Pi's sound card |
| `Q` | report `I` again when idle (answers may have been lost) |
| `Y` tok | sync: answered with `Y` tok n when all earlier commands are done; n = chunks not acknowledged yet |
| `V` vol | volume 0..100 |
| `E` param value | equalizer |
| `D` addr len | chunk of stream data in A314 memory |

Pi -> Amiga: `K` = chunk copied, buffer can be reused; `I` = idle, everything
played out; `Y` tok n = answer to `Y`.
