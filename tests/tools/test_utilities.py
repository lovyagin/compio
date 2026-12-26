#!/usr/bin/env python3
"""compio_unpack and compio_repair on archives of every built-in codec.

Usage: test_utilities.py SAMPLE_ARCHIVE_EXECUTABLE COMPIO_UNPACK COMPIO_REPAIR
"""
import os
import struct
import subprocess
import sys
import tempfile


def expected():
    numbers = b''.join(struct.pack('<Q', i * i * 77 + i * 1000003) for i in range(4000))
    return numbers[:777] + b'abc' + numbers[1277:]


def main(sample, unpack, repair):
    with tempfile.TemporaryDirectory() as directory:
        for codec, features in [(1, 0), (2, 0), (3, 0), (4, 0), (5, 0), (2, 1)]:
            path = os.path.join(directory, f'{codec}{features}')
            subprocess.run([sample, path, str(codec), str(features)], check=True)
            os.remove(path + '.wal')  # unpack only reads, so it cannot replay a journal
            for tool in (unpack, repair):
                out = os.path.join(directory, 'out' + os.path.basename(tool) + os.path.basename(path), '')
                done = subprocess.run([tool, path, out], capture_output=True, text=True)
                if done.returncode != 0:
                    sys.exit(f'{tool} fails on codec {codec}: {done.stderr}')
                found = {name: open(os.path.join(out, name), 'rb').read() for name in os.listdir(out)}
                if found != {'one': b'defg' + expected(), 'two': expected(), 'three': expected()}:
                    sys.exit(f'{tool} on codec {codec}: wrong files { {k: len(v) for k, v in found.items()} }')

        if os.path.exists('/dev/full'):
            for tool in (unpack, repair):
                out = os.path.join(directory, 'full' + os.path.basename(tool), '')
                os.mkdir(out)
                os.symlink('/dev/full', os.path.join(out, 'one'))
                done = subprocess.run([tool, path, out] + (['--force'] if tool == repair else []), capture_output=True)
                if done.returncode == 0:
                    sys.exit(f'{tool} does not notice a full disk')


if __name__ == '__main__':
    main(*sys.argv[1:])
