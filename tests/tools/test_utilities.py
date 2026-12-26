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


def files_in(directory):
    found = {}
    for parent, _, names in os.walk(directory):
        for name in names:
            path = os.path.join(parent, name)
            found[os.path.relpath(path, directory)] = open(path, 'rb').read()
    return found


def check_names(sample, unpack, repair):
    """Files that cannot be written safely are left out, the archive survives, the rest is extracted."""
    names = ['data', 'data.wal', 'v1..v2', '..x', 'a/b', 'a//b', '../up', '/abs', 'a', 'last']
    for tool, target, rest in [
            (unpack, './', {'v1..v2': b'v1..v2', '..x': b'..x', 'a/b': b'a/b', 'last': b'last'}),
            (unpack, 'out_', {'out_data': b'data', 'out_data.wal': b'data.wal', 'out_v1..v2': b'v1..v2', 'out_..x': b'..x',
                              'out_a/b': b'a/b', 'out_last': b'last'}),
            (repair, '.', None)]:
        with tempfile.TemporaryDirectory() as parent:
            directory = os.path.join(parent, 'inner')
            os.mkdir(directory)
            subprocess.run([sample, 'data', '4', '0'] + names, check=True, cwd=directory)
            before = files_in(directory)
            done = subprocess.run([tool, 'data', target] + (['--force'] if tool == repair else []), cwd=directory,
                                  capture_output=True, text=True)
            after = files_in(directory)
            if os.listdir(parent) != ['inner'] or any(after.get(name) != data for name, data in before.items()):
                sys.exit(f'{tool} {target} changed the archive or wrote outside of the directory')
            new = {name: data for name, data in after.items() if name not in before}
            if rest is None:
                if done.returncode != 0 or sorted(new.values()) != sorted(name.encode() for name in names):
                    sys.exit(f'{tool}: exit {done.returncode}, wrong files {new}')
            elif done.returncode != 1 or new != rest:
                sys.exit(f'{tool} {target}: exit {done.returncode}, wrong files {new}\n{done.stderr}')


def main(sample, unpack, repair):
    check_names(sample, unpack, repair)
    if subprocess.run([repair, 'archive', 'directory', '--unknown'], capture_output=True).returncode == 0:
        sys.exit(f'{repair} accepts an unknown option')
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
