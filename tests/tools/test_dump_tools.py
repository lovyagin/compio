#!/usr/bin/env python3
"""The scripts in tools/ share no code with the library, so what they make of an archive checks both.

Usage: test_dump_tools.py SAMPLE_ARCHIVE_EXECUTABLE TOOLS_DIRECTORY
"""
import os
import subprocess
import sys
import tempfile


def run(*command):
    done = subprocess.run(command, capture_output=True, text=True)
    if done.returncode != 0:
        sys.exit(f'{command} failed:\n{done.stdout[-2000:]}{done.stderr[-2000:]}')
    return done.stdout


def check(condition, message, output):
    if not condition:
        sys.exit(f'{message}\n{output}')


def main(sample, tools):
    with tempfile.TemporaryDirectory() as directory:
        for codec, features in [(1, 0), (2, 0), (3, 0), (4, 0), (5, 0), (2, 1)]:
            path = os.path.join(directory, f'{codec}{features}')
            run(sample, path, str(codec), str(features))
            layout = run(sys.executable, os.path.join(tools, 'dump_archive.py'), path)
            check('unaccounted' not in layout, 'bytes that belong to nothing', layout)
            check('overlaps' not in layout, 'bytes used twice', layout)
            check(('shuffled by 8' in layout) == bool(features), 'shuffled blocks', layout)
            summary = layout.splitlines()[-1]
            entries, blocks = (int(part.split('=')[1]) for part in summary.split()[:2])
            check(entries > 60 and (blocks < entries) == bool(features), 'shared blocks', layout)

            with open(path, 'r+b') as archive:
                archive.truncate(os.path.getsize(path) // 2)
            cut = subprocess.run([sys.executable, os.path.join(tools, 'dump_archive.py'), path],
                                 capture_output=True, text=True)
            check(cut.returncode == 1 and 'damaged: ' in cut.stderr and 'Traceback' not in cut.stderr,
                  'half of an archive', cut.stdout + cut.stderr)

            journal = run(sys.executable, os.path.join(tools, 'dump_wal.py'), path + '.wal')
            check('checksum mismatches=0' in journal, 'journal checksums', journal)
            check(f'parsed {os.path.getsize(path + ".wal")} bytes' in journal, 'journal length', journal)
            check('CREATE' in journal and 'WRITE' in journal and 'COMMIT' in journal, 'journal records', journal)


if __name__ == '__main__':
    main(*sys.argv[1:])
