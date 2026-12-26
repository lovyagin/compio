#!/usr/bin/env python3
"""Summarise a compio write-ahead log (the <archive>.wal file).

The parser is written from the format description alone and shares no code with
the library. Record layout, little-endian:
    type u8, epoch u64, address in the archive u64, payload size u64,
    CRC32C (FNV-1a-32 in older journals) of the fields above and the payload u32, payload.
An operation has the address 0 and the payload
    name length u16, name, position u64, size u64, bytes of a write or an insert.
Usage: dump_wal.py WAL [WAL ...]
"""
import collections
import struct
import sys

FIELDS_SIZE = 1 + 8 + 8 + 8
RECORD_HEADER_SIZE = FIELDS_SIZE + 4
RECORD_TYPES = {1: 'BLOCK', 2: 'INDEX_NODE', 5: 'META', 6: 'CREATE', 7: 'REMOVE', 8: 'WRITE',
                9: 'INSERT', 10: 'ERASE', 255: 'COMMIT'}
COMMIT = 255


CRC_TABLE = []
for byte in range(256):
    for _ in range(8):
        byte = (byte >> 1) ^ (0x82F63B78 & -(byte & 1))
    CRC_TABLE.append(byte)


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc = (crc >> 8) ^ CRC_TABLE[(crc ^ byte) & 0xFF]
    return crc ^ 0xFFFFFFFF


def fnv1a_32(data):
    h = 0x811c9dc5
    for byte in data:
        h = ((h ^ byte) * 0x01000193) & 0xffffffff
    return h


def dump(path):
    buf = open(path, 'rb').read()
    off = 0
    bad_checksums = 0
    records = collections.Counter()
    record_bytes = collections.Counter()
    epochs = collections.Counter()
    transactions = []
    in_transaction = 0

    while off + RECORD_HEADER_SIZE <= len(buf):
        kind, epoch, _addr, size, checksum = struct.unpack_from('<BQQQI', buf, off)
        payload = buf[off + RECORD_HEADER_SIZE: off + RECORD_HEADER_SIZE + size]
        if len(payload) != size or kind not in RECORD_TYPES:
            break
        covered = buf[off:off + FIELDS_SIZE] + payload
        if checksum not in (crc32c(covered), fnv1a_32(covered)):
            bad_checksums += 1
        name = RECORD_TYPES[kind]
        epochs[epoch] += 1
        records[name] += 1
        record_bytes[name] += RECORD_HEADER_SIZE + size
        if kind == COMMIT:
            transactions.append(in_transaction)
            in_transaction = 0
        else:
            in_transaction += 1
        off += RECORD_HEADER_SIZE + size

    print(f'{path}: {len(buf)} bytes, parsed {off} bytes, checksum mismatches={bad_checksums}')
    print(f'  records by epoch (sequence_id of the header they extend): {dict(epochs)}')
    for name in records:
        print(f'  {name:<11} records={records[name]:>6}  bytes={record_bytes[name]:>9}')
    if transactions:
        empty = sum(1 for n in transactions if n == 0)
        print(f'  transactions={len(transactions)}, empty (COMMIT only)={empty}, '
              f'largest={max(transactions)} records')
    if in_transaction:
        print(f'  uncommitted tail: {in_transaction} records (discarded by recovery)')


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for wal_path in sys.argv[1:]:
        dump(wal_path)
