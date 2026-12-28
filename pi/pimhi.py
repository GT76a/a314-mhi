#!/usr/bin/python3
# -*- coding: utf-8 -*-
#
# pimhi - MHI back end service for the A314 (Raspberry Pi side).
# Framing / a314d protocol modelled on piaudio.py by Niklas Ekstrom.
#
# Amiga -> Pi (payload of MSG_DATA, multi-byte values big endian):
#   'P'                       play (resume if paused)
#   'S'                       stop (discard all queued data)
#   'A'                       pause
#   'O' <'P'|'A'>             output: Paula via piaudio / Pi sound card via ALSA
#   'Q'                       send 'I' again when idle (answers may have been lost)
#   'Y' <tok>                 sync: answered with 'Y' <tok> <n> after all earlier
#                             commands are done, n = chunks not acknowledged yet
#   'V' <vol 0..100>          volume
#   'E' <param> <value 0..100> equalizer band / preamp (MHIP_* 3..13), 50 = unity
#   'D' <addr:u32> <len:u16>  chunk of MP3 data in A314 memory at addr
# Pi -> Amiga:
#   'K'                       one 'D' chunk has been copied out of A314 memory;
#                             the Amiga may reuse that buffer
#   'Y' <tok> <n>             answer to 'Y' (WHDLoad.Audio: start of a new stream,
#                             chunks in flight after the OS was active)
#   'I'                       idle: everything was played out (or nothing arrived
#                             for PIMHI_IDLE seconds) -> MHIF_OUT_OF_DATA
#
# Back pressure: a chunk is acknowledged after it has been written into the
# decoder's stdin pipe. The kernel may still have some of those bytes buffered;
# PIMHI_BUFFER controls additional data allowed to wait in pimhi's own queue.
# The Amiga keeps at most 2 chunks in flight.

import array
import errno
import fcntl
import logging
import os
import select
import shlex
import signal
import socket
import struct
import subprocess
import sys
import time

try:                                # optional: only needed for the equalizer
    import numpy as np
except ImportError:
    np = None

logging.basicConfig(format='%(levelname)s, %(asctime)s, %(name)s, line %(lineno)d: %(message)s')
logger = logging.getLogger('pimhi')
logger.setLevel(logging.INFO)

SERVICE_NAME = b'pimhi'
# Software volume (default): mpg123 decodes to raw PCM, we scale the samples and
# pipe them to aplay. Works even if the sound card has no usable hardware mixer.
# PIMHI_SOFTVOL=0: mpg123 plays directly; volume only via amixer if PIMHI_MIXER is set.
SOFTVOL = os.environ.get('PIMHI_SOFTVOL', '1') != '0'
# Where the sound goes:
#  'piaudio' (default): into the named pipe of piaudio.py, as 8 bit signed stereo at
#                       18 kHz. The sound is then played by the Amiga's Paula chip.
#                       The Amiga side (mhia314.library) starts the playback process itself;
#                       piaudio.py must be registered with a314d.
#  'alsa':              to the Pi's own sound output via aplay.
SINK_MODE = os.environ.get('PIMHI_SINK_MODE', 'piaudio')
PIAUDIO_PIPE = os.environ.get('PIMHI_PIAUDIO_PIPE', '/tmp/piaudio_pipe')
# Touched on stop: piaudio.py (patched version) then discards its own buffers and the Amiga's
# chip RAM buffers. Harmless with an unpatched piaudio.py.
PIAUDIO_FLUSH = os.environ.get('PIMHI_PIAUDIO_FLUSH', '/tmp/piaudio_flush')
PIAUDIO_RATE = 18000                    # must match FREQ in piaudio.py and AU_FREQ in mhia314.c
PIPE_MODE = SOFTVOL and SINK_MODE == 'piaudio' and 'PIMHI_SINK' not in os.environ
RATE = PIAUDIO_RATE if PIPE_MODE else 44100
PLAYER_CMD = shlex.split(os.environ.get(
    'PIMHI_PLAYER', ('mpg123 -q -s -e s16 -r %d --stereo --resync-limit -1 -' % RATE) if SOFTVOL
    else 'mpg123 -q --resync-limit -1 -'))
# Decoder switch (pimhi-formats): the first bytes of every title decide the decoder.
# MP3/MP2 (and anything unknown) -> PLAYER_CMD (mpg123) as before.
# FLAC, Ogg (Vorbis/FLAC/Opus), M4A/MP4/AAC (ADTS), WAV, AIFF -> FFMPEG_CMD.
# A leading ID3v2 tag is dropped on the Pi (it can be far larger than the 8 KB the Amiga
# keeps in flight, and neither decoder needs it). PIMHI_FFMPEG=off disables the switch.
FFMPEG_CMD = shlex.split(os.environ.get(
    'PIMHI_FFMPEG', 'ffmpeg -hide_banner -loglevel error -nostdin -i pipe:0 -vn '
                    '-f s16le -acodec pcm_s16le -ac 2 -ar %d pipe:1' % RATE))
if not SOFTVOL or os.environ.get('PIMHI_FFMPEG', '').lower() == 'off':
    FFMPEG_CMD = None       # ffmpeg path only feeds the software volume / piaudio pipeline
# "--resync-limit -1": after a seek the stream starts at an arbitrary byte; the default (1024
# bytes) makes mpg123 give up and exit if no frame header is found within that distance.
# NOTE: "-e s16" is essential. Newer mpg123 versions write 32 bit float to stdout by default,
# which would be misread as 16 bit PCM and sound like loud noise.
# Debug: "touch /tmp/pimhi_debug" switches on recording of
#   /tmp/pimhi_in.mp3  - all MP3 data received from the Amiga
#   /tmp/pimhi_out.s8  - the 8 bit stereo audio written to piaudio's pipe
DEBUG_FLAG = '/tmp/pimhi_debug'
dump_in = None
dump_out = None
ALSA_DEVICE = os.environ.get('PIMHI_ALSA_DEVICE')   # e.g. plughw:1,0 ; unset = default
if 'PIMHI_SINK' in os.environ:
    SINK_CMD = shlex.split(os.environ['PIMHI_SINK'])
else:
    SINK_CMD = (['aplay', '-q', '-t', 'raw', '-f', 'S16_LE', '-c', '2', '-r', str(RATE)] +
                (['-D', ALSA_DEVICE] if ALSA_DEVICE else []) + ['-'])
MIXER = os.environ.get('PIMHI_MIXER')       # only used with PIMHI_SOFTVOL=0

# Output switch (pimhi-output): mhia314.library 1.3 sends 'O' 'P' (Paula via piaudio) or
# 'O' 'A' (Pi sound card via ALSA) right after connecting, from ENV:mhia314/Output.
# Without 'O' (older library) the mode from PIMHI_SINK_MODE is used, as before.
DEFAULT_SINK_MODE = SINK_MODE


def configure(mode):
    """(Re)compute everything that depends on the output mode."""
    global SINK_MODE, PIPE_MODE, RATE, PLAYER_CMD, FFMPEG_CMD, SINK_CMD
    SINK_MODE = mode
    PIPE_MODE = SOFTVOL and SINK_MODE == 'piaudio' and 'PIMHI_SINK' not in os.environ
    RATE = PIAUDIO_RATE if PIPE_MODE else 44100
    PLAYER_CMD = shlex.split(os.environ.get(
        'PIMHI_PLAYER', ('mpg123 -q -s -e s16 -r %d --stereo --resync-limit -1 -' % RATE) if SOFTVOL
        else 'mpg123 -q --resync-limit -1 -'))
    FFMPEG_CMD = shlex.split(os.environ.get(
        'PIMHI_FFMPEG', 'ffmpeg -hide_banner -loglevel error -nostdin -i pipe:0 -vn '
                        '-f s16le -acodec pcm_s16le -ac 2 -ar %d pipe:1' % RATE))
    if not SOFTVOL or os.environ.get('PIMHI_FFMPEG', '').lower() == 'off':
        FFMPEG_CMD = None
    if 'PIMHI_SINK' in os.environ:
        SINK_CMD = shlex.split(os.environ['PIMHI_SINK'])
    else:
        SINK_CMD = (['aplay', '-q', '-t', 'raw', '-f', 'S16_LE', '-c', '2', '-r', str(RATE)] +
                    (['-D', ALSA_DEVICE] if ALSA_DEVICE else []) + ['-'])


configure(DEFAULT_SINK_MODE)
PIPE_SIZE = 4096
# Volume curve: gain = (volume/100) ** VOL_CURVE. 1 = linear (default), 2 = quadratic (the
# former behaviour, quieter at low settings).
VOL_CURVE = float(os.environ.get('PIMHI_VOLCURVE', '1'))
# Jitter buffer: chunks may be acknowledged while up to this many bytes remain queued in
# pimhi, before they have been written to the decoder's stdin pipe. Default 0 means there
# is no additional pimhi-side queue allowance: acknowledgement happens once the pipe accepts
# the bytes, though the kernel pipe may still buffer some data. Players such as AmigaAmp derive
# elapsed time from the buffers handed back, so acknowledging queued data early can make the
# time display run ahead (128 KB = ~8 s at 128 kbit/s).
# A value like 32768 (~2 s) trades an exact time display for more tolerance to stalls.
BUFFER_BYTES = int(os.environ.get('PIMHI_BUFFER', '0'))
# Seconds without new data after which the Pi reports 'idle'. Must exceed the audio
# pipeline latency (pipes + aplay buffer, roughly 1 s), or track ends get cut off.
IDLE_DELAY = float(os.environ.get('PIMHI_IDLE', '1.2'))

MSG_REGISTER_REQ     = 1
MSG_REGISTER_RES     = 2
MSG_READ_MEM_REQ     = 5
MSG_READ_MEM_RES     = 6
MSG_CONNECT          = 9
MSG_CONNECT_RESPONSE = 10
MSG_DATA             = 11
MSG_EOS              = 12
MSG_RESET            = 13

drv = None
rbuf = bytearray()
deferred = []

stream_id = None
player = None
sink = None
sink_fd = None             # piaudio pipe (PIPE_MODE)
sink_buf = bytearray()      # converted data waiting for the pipe
next_start = 0.0
t_stop = None               # monotonic time of the last 'S' until the first audio is written
t_stop_data = False         # first data after that 'S' already logged
gain = 65536                # 16.16 fixed point, set from the Amiga volume (0..100)
leftover = b''
playing = False
paused = False
last_activity = 0.0
last_write = 0.0
idle_sent = False
starving_since = None
outq = bytearray()
play_end = 0.0              # monotonic time at which all audio written so far has been played
total_in = 0
total_out = 0
marks = []
id3_skip = 0                # bytes of a leading ID3v2 tag still to be dropped
at_start = True             # next data is the start of a title (format detection)


# ---------------------------------------------------------------- a314d I/O

def send_msg(sid, ptype, payload=b''):
    try:
        drv.sendall(struct.pack('=IIB', len(payload), sid, ptype) + payload)
    except (BrokenPipeError, ConnectionResetError):
        # a314d went away; the main loop notices the closed socket and terminates
        logger.warning('Connection to a314d closed while sending')


def pop_frame():
    global rbuf
    if len(rbuf) < 9:
        return None
    plen, sid, ptype = struct.unpack('=IIB', bytes(rbuf[:9]))
    if len(rbuf) < 9 + plen:
        return None
    payload = bytes(rbuf[9:9 + plen])
    del rbuf[:9 + plen]
    return sid, ptype, payload


def recv_more():
    data = drv.recv(65536)
    if not data:
        logger.error('Connection to a314d was closed, terminating.')
        sys.exit(1)
    rbuf.extend(data)


def read_mem(address, length):
    """Read Amiga-visible A314 memory. Other messages arriving meanwhile are deferred."""
    send_msg(0, MSG_READ_MEM_REQ, struct.pack('=II', address, length))
    while True:
        f = pop_frame()
        if f is None:
            recv_more()
            continue
        if f[1] == MSG_READ_MEM_RES:
            return f[2]
        deferred.append(f)


# ------------------------------------------------------------------ player

# ------------------------------------------------------------------ equalizer
# Handles the 'E' protocol command (sent by mhia314.library 1.6 and later).
# Applied to the decoded PCM before the volume stage, by FFT overlap-add: windowed frames of
# EQ_FRAME samples, hop EQ_HOP. Costs a latency of EQ_HOP samples (57 ms at 18 kHz) and needs
# numpy in the Python that runs this service. Without numpy the settings are ignored.
EQ_RANGE_DB = float(os.environ.get('PIMHI_EQ_RANGE', '20'))     # 0 = -range, 50 = 0 dB, 100 = +range
EQ_FRAME = 2048
EQ_HOP = EQ_FRAME // 2
EQ_FREQS = [32, 64, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]
# MHIP parameter -> index in EQ_FREQS (3-band: 3/4/5, 5-band adds 7/8, 10-band adds 9..13)
EQ_PARAM_BAND = {9: 0, 3: 1, 10: 2, 7: 3, 11: 4, 4: 5, 12: 6, 8: 7, 13: 8, 5: 9}
EQ_PARAM_PRE = 6                    # MHIP_PREFACTOR

# Limiter behind the equalizer: raised bands push loud music above full scale. Instead of
# cutting off the peaks (distortion) the level is turned down just before a peak and
# recovers slowly. PIMHI_LIMITER=0 switches it off.
LIM_ON = os.environ.get('PIMHI_LIMITER', '1') != '0'
LIM_CEIL = 32000.0                  # highest sample value let through
LIM_BLOCK = 64                      # samples per gain step
LIM_AHEAD = 8                       # blocks of look-ahead (28 ms at 18 kHz)
LIM_RELEASE = float(os.environ.get('PIMHI_LIM_RELEASE', '4'))   # recovery in dB per second

eq_db = [0.0] * len(EQ_FREQS)       # gain per band in dB
eq_pre_db = 0.0
eq = None                           # Equalizer instance while a title is playing with EQ
eq_warned = False


def eq_nonflat():
    return eq_pre_db != 0.0 or any(g != 0.0 for g in eq_db)


def set_eq(param, value):
    """'E' command: 0 = max. cut .. 50 = unity .. 100 = max. boost."""
    global eq_pre_db, eq_warned
    db = (min(value, 100) - 50) * EQ_RANGE_DB / 50.0
    if param == EQ_PARAM_PRE:
        eq_pre_db = db
    elif param in EQ_PARAM_BAND:
        eq_db[EQ_PARAM_BAND[param]] = db
    else:
        return
    if np is None:
        if not eq_warned:
            eq_warned = True
            logger.warning('Equalizer settings received but numpy is missing (see README)')
        return
    if eq is not None:
        eq.set_curve(eq_db, eq_pre_db)


if np is not None:
    class Limiter:
        """Look-ahead peak limiter, both channels together. Takes multiples of LIM_BLOCK."""

        def __init__(self, rate):
            self.step = LIM_RELEASE * LIM_BLOCK / rate              # recovery per block in dB
            self.buf = np.zeros((LIM_AHEAD * LIM_BLOCK, 2))         # audio waiting for its gain
            self.need = [0.0] * LIM_AHEAD                           # its required gain in dB
            self.node = 0.0                                         # gain at the current block border
            self.ramp = np.arange(LIM_BLOCK) / float(LIM_BLOCK)

        def process(self, x):
            count = len(x) // LIM_BLOCK
            peak = np.abs(x).reshape(count, -1).max(axis=1)
            self.need += np.minimum(0.0, 20.0 * np.log10(LIM_CEIL / np.maximum(peak, 1.0))).tolist()
            self.buf = np.concatenate((self.buf, x))
            nodes = [self.node]
            for k in range(1, count + 1):
                # the gain at a border suits the blocks on both sides, and falls in a
                # straight line towards every peak ahead
                g = min(0.0, self.node + self.step, self.need[k - 1])
                for j in range(LIM_AHEAD):
                    need = self.need[k + j]
                    if need < g:
                        g = min(g, max(need, need + (self.node - need) * j / (j + 1.0)))
                self.node = g
                nodes.append(g)
            lin = 10.0 ** (np.array(nodes) / 20.0)
            curve = lin[:-1, None] + (lin[1:] - lin[:-1])[:, None] * self.ramp
            n = count * LIM_BLOCK
            y = self.buf[:n] * curve.reshape(-1)[:, None]
            self.buf = self.buf[n:]
            self.need = self.need[count:]
            return y

    class Equalizer:
        """Streaming FFT equalizer for 16 bit little endian stereo PCM."""

        def __init__(self, rate):
            self.win = np.hanning(EQ_FRAME + 1)[:-1][:, None]       # periodic Hann, 50 % overlap sums to 1
            self.logf = np.log(np.maximum(np.fft.rfftfreq(EQ_FRAME, 1.0 / rate), 1.0))
            self.logc = np.log(np.array(EQ_FREQS, dtype=float))
            self.inbuf = np.zeros((EQ_HOP, 2))                      # EQ_HOP zeros of start-up delay
            self.acc = np.zeros((EQ_FRAME, 2))
            self.partial = b''
            self.limiter = Limiter(rate) if LIM_ON else None
            self.set_curve(eq_db, eq_pre_db)

        def set_curve(self, band_db, pre_db):
            # gain in dB, linear in log-frequency between the band centres, constant outside
            db = np.interp(self.logf, self.logc, band_db) + pre_db
            self.gain = (10.0 ** (db / 20.0))[:, None]

        def process(self, data):
            data = self.partial + data
            n = len(data) // 4 * 4
            self.partial = data[n:]
            if not n:
                return b''
            x = np.frombuffer(data[:n], dtype='<i2').reshape(-1, 2).astype(np.float64)
            self.inbuf = np.concatenate((self.inbuf, x))
            out = []
            while len(self.inbuf) >= EQ_FRAME:
                spec = np.fft.rfft(self.inbuf[:EQ_FRAME] * self.win, axis=0) * self.gain
                self.acc += np.fft.irfft(spec, n=EQ_FRAME, axis=0)
                out.append(self.acc[:EQ_HOP].copy())
                self.acc = np.concatenate((self.acc[EQ_HOP:], np.zeros((EQ_HOP, 2))))
                self.inbuf = self.inbuf[EQ_HOP:]
            if not out:
                return b''
            y = np.concatenate(out)
            if self.limiter:
                y = self.limiter.process(y)
            return np.clip(np.rint(y), -32768, 32767).astype('<i2').tobytes()


def eq_filter(data):
    """Run decoded PCM through the equalizer if one is set (otherwise unchanged)."""
    global eq
    if np is None:
        return data
    if eq is None:
        if not eq_nonflat():
            return data                 # flat: no processing, no latency
        eq = Equalizer(RATE)
        logger.info('Equalizer active')
    return eq.process(data)


def set_volume(v):
    global gain
    gain = int(65536 * (v / 100.0) ** VOL_CURVE)
    if SOFTVOL or not MIXER:
        return
    try:
        subprocess.Popen(['amixer', '-q', 'sset', MIXER, '%d%%' % v],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError as e:
        logger.warning('Cannot run amixer: %s', e)


def detect_format(head):
    """'ffmpeg' or 'mpg123' from the first bytes of a stream."""
    if head[:4] in (b'fLaC', b'OggS', b'RIFF', b'FORM'):
        return 'ffmpeg'
    if head[4:8] == b'ftyp':                         # MP4 / M4A
        return 'ffmpeg'
    if len(head) >= 2 and head[0] == 0xFF and (head[1] & 0xF6) == 0xF0:
        return 'ffmpeg'                              # AAC ADTS (layer bits 00)
    return 'mpg123'


def id3_length(head):
    """Total size of an ID3v2 tag at the start of head, 0 if none, None if head is too short."""
    if len(head) < 3:
        return None
    if head[:3] != b'ID3':
        return 0
    if len(head) < 10:
        return None
    size = (head[6] & 0x7f) << 21 | (head[7] & 0x7f) << 14 | (head[8] & 0x7f) << 7 | (head[9] & 0x7f)
    return 10 + size + (10 if head[5] & 0x10 else 0)


def start_player(cmd=None):
    global player, sink, sink_fd, leftover, next_start, eq
    if cmd is None:
        cmd = PLAYER_CMD
    leftover = b''
    eq = None                   # fresh equalizer state for every title
    del sink_buf[:]
    next_start = time.monotonic() + 1.0     # retry at most once per second
    try:
        if PIPE_MODE:
            sink_fd = os.open(PIAUDIO_PIPE, os.O_WRONLY | os.O_NONBLOCK)
        elif SOFTVOL:
            sink = subprocess.Popen(SINK_CMD, stdin=subprocess.PIPE,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        player = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE if SOFTVOL else subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL)
    except OSError as e:
        if PIPE_MODE and e.errno == errno.ENXIO:
            logger.error('Nobody reads %s - did mhia314.library start its audio process (see T:mhia314.log on the Amiga)?', PIAUDIO_PIPE)
        else:
            logger.error('Cannot start player/sink: %s', e)
        kill_player()
        return
    if t_stop is not None:
        logger.info('Timing: player started %.0f ms after stop', (time.monotonic() - t_stop) * 1000)
    fd = player.stdin.fileno()
    try:
        fcntl.fcntl(fd, 1031, PIPE_SIZE)    # F_SETPIPE_SZ
    except OSError:
        pass
    os.set_blocking(fd, False)
    logger.info('Player started: %s', cmd[0])


def drain_piaudio_pipe():
    """Throw away audio that is already queued in piaudio's pipe (up to 64 KB = ~1.8 s).

    Closing our write end does not flush it, so on stop the tail of the old title would
    still be played. A FIFO can be opened for reading a second time; we read and discard
    until it is empty. Must be called while we still hold the write end (sink_fd)."""
    try:
        rfd = os.open(PIAUDIO_PIPE, os.O_RDONLY | os.O_NONBLOCK)
    except OSError:
        return
    try:
        while os.read(rfd, 65536):
            pass
    except OSError:         # EAGAIN: pipe is empty
        pass
    finally:
        os.close(rfd)


def flush_piaudio():
    """Ask piaudio.py to drop the audio it holds (see PIAUDIO_FLUSH): it watches the mtime."""
    try:
        with open(PIAUDIO_FLUSH, 'ab'):
            pass
        t = time.time_ns()
        os.utime(PIAUDIO_FLUSH, ns=(t, t))
    except OSError:
        pass


def kill_player():
    global player, sink, sink_fd, play_end, at_start
    play_end = 0.0
    at_start = True             # whatever comes next starts a new decoder: detect again
    if sink_fd is not None:
        drain_piaudio_pipe()
        flush_piaudio()
        try:
            os.close(sink_fd)
        except OSError:
            pass
        sink_fd = None
    del sink_buf[:]
    for p in (player, sink):
        if p is None:
            continue
        try:
            p.kill()
            p.stdin.close()
            if p.stdout:
                p.stdout.close()
        except (OSError, ValueError):
            pass
        p.wait()
    player = sink = None


def pump_out():
    """Decoder PCM -> volume -> aplay (software volume mode)."""
    global leftover, play_end
    try:
        data = os.read(player.stdout.fileno(), 8192)
    except OSError:
        data = b''
    if not data:
        logger.info('Decoder ended')
        kill_player()
        return
    data = leftover + data
    if len(data) & 1:
        leftover, data = data[-1:], data[:-1]
    else:
        leftover = b''
    if np is not None and (eq is not None or eq_nonflat()):
        data = eq_filter(data)
        if not data:
            return                      # equalizer still collecting its first frame
    if PIPE_MODE:
        # 16 bit signed (little endian) -> volume -> 8 bit signed, as piaudio.py expects
        a = array.array('h')
        a.frombytes(data)
        if sys.byteorder == 'big':
            a.byteswap()
        g = gain
        conv = bytes([(127 if v > 127 else -128 if v < -128 else v) & 255
                      for v in [((x * g >> 16) + 128) >> 8 for x in a]])
        sink_buf.extend(conv)
        global t_stop
        if t_stop is not None:
            logger.info('Timing: first audio %.0f ms after stop', (time.monotonic() - t_stop) * 1000)
            t_stop = None
        # 8 bit stereo at RATE: the Amiga drains the pipe in real time
        play_end = max(play_end, time.monotonic()) + len(conv) / (RATE * 2.0)
        if dump_out:
            dump_out.write(conv)
            dump_out.flush()
        flush_sink()
        return
    if gain != 65536:
        a = array.array('h')
        a.frombytes(data)
        if sys.byteorder == 'big':
            a.byteswap()
        g = gain
        a = array.array('h', [(x * g) >> 16 for x in a])
        if sys.byteorder == 'big':
            a.byteswap()
        data = a.tobytes()
    play_end = max(play_end, time.monotonic()) + len(data) / (RATE * 4.0)   # 16 bit stereo
    try:
        sink.stdin.write(data)
        sink.stdin.flush()
    except (BrokenPipeError, OSError, ValueError):
        logger.warning('Audio sink died')
        kill_player()


def flush_sink():
    """Write converted audio to piaudio's pipe; the Amiga drains it in real time."""
    if sink_fd is None or not sink_buf:
        return
    try:
        n = os.write(sink_fd, bytes(sink_buf[:4096]))
    except BlockingIOError:
        return
    except OSError:
        logger.warning('piaudio pipe was closed (audio process on the Amiga stopped?)')
        kill_player()
        return
    del sink_buf[:n]


def touch():
    global last_activity, idle_sent
    last_activity = time.monotonic()
    idle_sent = False


def check_idle():
    global idle_sent
    now = time.monotonic()
    # Idle only when (a) nothing new arrived for IDLE_DELAY (covers data still inside the
    # decoder) and (b) everything already decoded has really been played out
    # (pipe to piaudio / aplay buffer drained, estimated via play_end).
    if (playing and not paused and not outq and not marks and not idle_sent
            and not sink_buf and stream_id is not None
            and now - last_activity >= IDLE_DELAY
            and now >= play_end + 0.3):
        idle_sent = True
        send_msg(stream_id, MSG_DATA, b'I')


def check_starvation():
    """Log when the decoder runs out of data while playing (= audible gap)."""
    global starving_since
    if (playing and not paused and player is not None and not outq and not sink_buf
            and starving_since is None and time.monotonic() - last_write >= 0.3):
        starving_since = last_write
        logger.warning('Buffer empty: no data from the Amiga for 0.3 s (audible gap if the '
                       'decoder was still playing)')


def send_acks():
    while marks and marks[0] - total_out <= BUFFER_BYTES:
        marks.pop(0)
        if stream_id is not None:
            send_msg(stream_id, MSG_DATA, b'K')


def do_stop():
    global playing, paused, outq, total_out, next_start, t_stop, t_stop_data, id3_skip, at_start
    id3_skip = 0
    at_start = True
    t_stop = time.monotonic()
    t_stop_data = False
    next_start = 0.0            # an explicit stop (e.g. seek) must not delay the next start
    kill_player()
    playing = False
    paused = False
    touch()
    outq = bytearray()
    total_out = total_in
    send_acks()                 # give every in-flight chunk back to the Amiga


def do_play():
    global playing, paused
    playing = True
    touch()
    if paused:
        paused = False
        if player is not None:
            player.send_signal(signal.SIGCONT)


def do_pause():
    global paused
    if playing and not paused:
        paused = True
        if player is not None:
            player.send_signal(signal.SIGSTOP)


def pump():
    """Write as much queued data as the decoder pipe accepts."""
    global total_out, player, last_write, id3_skip, at_start
    if not playing or paused or not outq:
        return
    if player is None:
        if time.monotonic() < next_start:
            return
        cmd = PLAYER_CMD
        if FFMPEG_CMD is not None and at_start:
            if id3_skip == 0:
                n = id3_length(outq)
                if n is None:
                    return              # wait for more bytes (a chunk is 4 KB, so rare)
                id3_skip = n
            if id3_skip:
                n = min(id3_skip, len(outq))
                del outq[:n]            # drop the tag: counts as consumed for the acks
                id3_skip -= n
                total_out += n
                touch()
                send_acks()
                if id3_skip or not outq:
                    return
            if len(outq) < 12 and time.monotonic() - last_activity < 0.5:
                return
            if detect_format(outq) == 'ffmpeg':
                cmd = FFMPEG_CMD
            logger.info('Format detected: %s', cmd[0])
        start_player(cmd)
        if player is None:
            return
        at_start = False
    try:
        n = os.write(player.stdin.fileno(), bytes(outq[:PIPE_SIZE]))
    except BlockingIOError:
        return
    except (BrokenPipeError, OSError):
        logger.warning('Player pipe broke, restarting on next data')
        kill_player()
        return
    del outq[:n]
    total_out += n
    last_write = time.monotonic()
    touch()
    send_acks()


# -------------------------------------------------------------- msg handling

def set_output(which):
    mode = 'alsa' if which == b'A' else 'piaudio'
    if mode != SINK_MODE:
        kill_player()
        configure(mode)
    logger.info('Output: %s (%d Hz)', 'Pi sound card (ALSA)' if mode == 'alsa' else 'Paula (piaudio)', RATE)


def on_amiga_data(payload):
    global total_in, idle_sent
    if not payload:
        return
    cmd = payload[0:1]
    if cmd == b'P':
        do_play()
    elif cmd == b'S':
        do_stop()
    elif cmd == b'A':
        do_pause()
    elif cmd == b'E' and len(payload) >= 3:
        set_eq(payload[1], payload[2])
    elif cmd == b'Y' and len(payload) >= 2:
        # sync (WHDLoad.Audio): every 'D' before has been read out of A314 memory,
        # len(marks) chunks still wait for their 'K'
        if stream_id is not None:
            send_msg(stream_id, MSG_DATA, b'Y' + bytes([payload[1], min(len(marks), 255)]))
    elif cmd == b'Q':
        # query (WHDLoad.Audio after the OS was active): report 'I' again if idle
        idle_sent = False
    elif cmd == b'O' and len(payload) >= 2:
        set_output(payload[1:2])
    elif cmd == b'V' and len(payload) >= 2:
        set_volume(min(payload[1], 100))
    elif cmd == b'D' and len(payload) >= 7:
        addr, length = struct.unpack('>IH', payload[1:7])
        data = read_mem(addr, length) if length else b''
        if dump_in:
            dump_in.write(data)
            dump_in.flush()
        outq.extend(data)
        touch()
        global t_stop_data
        if t_stop is not None and not t_stop_data:
            t_stop_data = True
            logger.info('Timing: first data %.0f ms after stop', (time.monotonic() - t_stop) * 1000)
        global starving_since
        if starving_since is not None:
            logger.warning('Data from the Amiga resumed after %.1f s',
                           time.monotonic() - starving_since)
            starving_since = None
        total_in += len(data)
        marks.append(total_in)
        send_acks()             # zero-length chunks are acked immediately
    else:
        logger.warning('Unknown command %r', payload[:8])


def process_msg(sid, ptype, payload):
    global stream_id
    if ptype == MSG_CONNECT:
        if payload == SERVICE_NAME and stream_id is None:
            logger.info('Amiga connected')
            stream_id = sid
            send_msg(sid, MSG_CONNECT_RESPONSE, b'\x00')
        else:
            send_msg(sid, MSG_CONNECT_RESPONSE, b'\x03')
    elif sid == stream_id:
        if ptype == MSG_DATA:
            on_amiga_data(payload)
        elif ptype == MSG_RESET:
            logger.info('Amiga disconnected')
            do_stop()
            stream_id = None
            if SINK_MODE != DEFAULT_SINK_MODE:
                configure(DEFAULT_SINK_MODE)


# ---------------------------------------------------------------------- main

def main():
    global drv
    try:
        idx = sys.argv.index('-ondemand')
    except ValueError:
        idx = -1

    if idx != -1:
        drv = socket.socket(fileno=int(sys.argv[idx + 1]))
    else:
        drv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        drv.connect(('localhost', 7110))
        drv.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        send_msg(0, MSG_REGISTER_REQ, SERVICE_NAME)
        while True:
            f = pop_frame()
            if f is None:
                recv_more()
                continue
            if f[2][:1] != b'\x01':
                logger.error('Unable to register pimhi with a314d')
                return
            break

    global dump_in, dump_out
    if os.path.exists(DEBUG_FLAG):
        dump_in = open('/tmp/pimhi_in.mp3', 'wb')
        dump_out = open('/tmp/pimhi_out.s8', 'wb')
        logger.info('Debug recording is on (/tmp/pimhi_in.mp3, /tmp/pimhi_out.s8)')
    logger.info('pimhi service is running (player: %s)', ' '.join(PLAYER_CMD))

    while True:
        while deferred:
            process_msg(*deferred.pop(0))
        f = pop_frame()
        if f is not None:
            process_msg(*f)
            continue

        wl = []
        if player is not None and playing and not paused and outq:
            wl.append(player.stdin)
        elif playing and not paused and outq and player is None:
            pump()              # (re)start the player
        rlist = [drv]
        if SOFTVOL and player is not None and not paused and len(sink_buf) < 8192:
            rlist.append(player.stdout)
        if sink_fd is not None and sink_buf:
            wl.append(sink_fd)
        rl, wl_ready, _ = select.select(rlist, wl, [], 0.1 if playing else 1.0)
        check_idle()
        check_starvation()

        if not SOFTVOL and player is not None and player.poll() is not None:
            logger.info('Player exited')
            kill_player()
        if sink_fd is not None and sink_fd in wl_ready:
            flush_sink()
        if SOFTVOL and player is not None and player.stdout in rl:
            pump_out()
        if player is not None and player.stdin in wl_ready:
            pump()
        if drv in rl:
            data = drv.recv(65536)
            if not data:
                logger.info('a314d closed the connection')
                do_stop()
                return
            rbuf.extend(data)


if __name__ == '__main__':
    main()
