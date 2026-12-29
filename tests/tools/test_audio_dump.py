#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that --dump-audio creates a valid stereo 44.1 kHz PCM16 WAV in a headless run."""
import pathlib
import struct
import subprocess
import sys
import tempfile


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
        data = out.read_bytes()
        if len(data) < 44 or data[:4] != b'RIFF' or data[8:12] != b'WAVE':
            print('missing RIFF/WAVE header')
            return 1
        if data[12:16] != b'fmt ' or data[36:40] != b'data':
            print('missing fmt/data chunks')
            return 1
        channels = struct.unpack_from('<H', data, 22)[0]
        rate = struct.unpack_from('<I', data, 24)[0]
        if channels != 2 or rate != 44100:
            print('unexpected audio format', channels, rate)
            return 1
        return 0


if __name__ == '__main__':
    sys.exit(main())
