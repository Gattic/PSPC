#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check --dump-audio and the smoke harness audio-level helper."""
import pathlib
import struct
import subprocess
import sys
import tempfile
import wave

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent.parent / 'tools'))
import smoke_games  # noqa: E402


def check_header(data):
    if len(data) < 44 or data[:4] != b'RIFF' or data[8:12] != b'WAVE':
        print('missing RIFF/WAVE header')
        return False
    if data[12:16] != b'fmt ' or data[36:40] != b'data':
        print('missing fmt/data chunks')
        return False
    channels = struct.unpack_from('<H', data, 22)[0]
    rate = struct.unpack_from('<I', data, 24)[0]
    if channels != 2 or rate != 44100:
        print('unexpected audio format', channels, rate)
        return False
    data_bytes = struct.unpack_from('<I', data, 40)[0]
    if data_bytes != len(data) - 44:
        print('data chunk size %d does not match file size %d' % (data_bytes, len(data) - 44))
        return False
    # AudioUpdate writes fixed 64-frame stereo PCM16 blocks (256 bytes).
    if data_bytes % 256 != 0:
        print('audio data is not made of whole mixer blocks:', data_bytes)
        return False
    return True


def write_wav(path, rate, samples):
    with wave.open(str(path), 'wb') as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(b''.join(struct.pack('<hh', s, s) for s in samples))


def check_levels():
    rate = 44100
    # 1 s of silence followed by 1 s of a full-scale square wave; VBlank 60 covers 0-1 s,
    # VBlank 120 covers 1-2 s.
    tone = [12000 if (i // 50) % 2 else -12000 for i in range(rate)]
    with tempfile.TemporaryDirectory(prefix='pspc-audio-levels-') as temp:
        path = pathlib.Path(temp) / 'levels.wav'
        write_wav(path, rate, [0] * rate + tone)
        levels = smoke_games.checkpoint_audio_levels(path, [(60, 0.0, 'start'), (120, 0.0, 'tone')])
        if levels[60][1] is not True or levels[60][0] != 0.0:
            print('expected silence before VBlank 60:', levels[60])
            return False
        rms, silent = levels[120]
        if silent or abs(rms - 12000.0) > 1.0:
            print('expected a tone at VBlank 120:', levels[120])
            return False
    return True


def main():
    pspc = pathlib.Path(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix='pspc-audio-dump-') as temp:
        out = pathlib.Path(temp) / 'out.wav'
        cmd = [str(pspc), '--config', 'none', '--headless', '--timeout', '15',
               '--log', 'warn', '--net-selftest', 'inet', '--dump-audio', str(out)]
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        if r.returncode != 0:
            print(r.stderr.decode('utf-8', 'replace'))
            return 1
        if not out.exists():
            print('--dump-audio did not create the WAV file')
            return 1
        if not check_header(out.read_bytes()):
            return 1
    if not check_levels():
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
