#!/usr/bin/env python3
"""Print the on-disk layout of a compio archive.

The parser is written from the format description alone and shares no code with
the library, so decoding a real archive without contradictions is a check of
both. Usage: dump_archive.py ARCHIVE [ARCHIVE ...]
"""
import hashlib
import struct
import sys
import zlib

MAGIC = 0x4F504D43  # "CMPO"
SLOT_SIZE = 256
SLOT_OFFSETS = (0, 4096)
DATA_START = 8192
SHARED_BLOCKS = 1  # bits of incompat_flags
SHUFFLED_BLOCKS = 2
RECORD_HEADER_SIZE = 2 + 8 + 8
NODE_SIGNATURE = 68
NODE_CRC_SIZE = 4
BLOCK_SIGNATURES = (175, 176)
BLOCK_META_SIZE = 1 + 4 + 8 + 8 + 16 + 4 + 4
COMPRESSION_ZLIB = 2
CODEC_CUSTOM = 0x10000  # external codecs start here and are never shuffled
STATE_TRAILER_SIZE = 8 + 8 + 4

HEADER_FIELDS = ('magic', 'sha256', 'sequence_id', 'index_root', 'file_size', 'alloc_off',
                 'alloc_size', 'compression_type', 'block_size', 'b_tree_degree',
                 'files_table_addr', 'files_table_size', 'n_files', 'files_table_crc',
                 'files_table_encoding', 'compat', 'ro_compat', 'incompat')


def read_header(buf, off):
    slot = buf[off:off + SLOT_SIZE]
    h = dict(zip(HEADER_FIELDS, struct.unpack_from('<I32sQQQQQIIIQQQIIQQQ', slot)))
    h['valid'] = h['magic'] == MAGIC and hashlib.sha256(slot[:4] + slot[36:]).digest() == h['sha256']
    return h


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


def decode_files_table(data, encoding):
    """Plain table bytes, or None when the encoding needs a codec the standard library lacks."""
    if encoding == 0:
        return data
    (plain_size,) = struct.unpack_from('<Q', data, 0)
    if encoding != COMPRESSION_ZLIB:
        return None
    plain = zlib.decompress(data[8:])
    assert len(plain) == plain_size, 'files table decodes to a different size'
    return plain


def read_files_table(plain, count):
    files, pos = [], 0
    while pos < len(plain):
        name_len, file_size, file_id = struct.unpack_from('<HQQ', plain, pos)
        pos += RECORD_HEADER_SIZE
        files.append((plain[pos:pos + name_len].decode(errors='replace'), file_size, file_id))
        pos += name_len
    assert pos == len(plain) and len(files) == count, 'files table does not match the header'
    return files


def read_node(buf, off, out, depth=0, shift=0):
    sig, leaf, n = struct.unpack_from('<BBI', buf, off)
    assert sig == NODE_SIGNATURE, f'bad node signature {sig} at {off}'
    p = off + 6
    keys = [struct.unpack_from('<QQ', buf, p + 16 * i) for i in range(n)]
    p += 16 * n
    vals = [struct.unpack_from('<QQ', buf, p + 16 * i) for i in range(n)]
    p += 16 * n
    children, shifts = [], []
    if not leaf:
        children = list(struct.unpack_from(f'<{n + 1}Q', buf, p))
        p += 8 * (n + 1)
        shifts = list(struct.unpack_from(f'<{n + 1}q', buf, p))
        p += 8 * (n + 1)
    (stored_crc,) = struct.unpack_from('<I', buf, p)
    assert stored_crc == crc32c(buf[off:p]), f'index node checksum mismatch at {off}'
    p += NODE_CRC_SIZE
    out['nodes'].append((off, depth, leaf, n, p - off))
    for i in range(n + 1):
        if not leaf:
            read_node(buf, children[i], out, depth + 1, shift + shifts[i])
        if i < n:
            out['entries'].append(((keys[i][0], keys[i][1] + shift), vals[i]))
    return out


def read_block(buf, off):
    sig, codec, size, original, key_hash, key_pos, checksum, data_checksum = struct.unpack_from(
        '<BIQQQQII', buf, off)
    assert sig in BLOCK_SIGNATURES, f'bad block signature {sig} at {off}'
    return dict(sig=sig, codec=codec, size=size, original=original, key=(key_hash, key_pos),
                checksum=checksum, data_checksum=data_checksum, total=BLOCK_META_SIZE + size)


def read_allocator_state(buf, off, size):
    (count,) = struct.unpack_from('<Q', buf, off)
    list_size = 8 + 16 * count
    assert size >= list_size, 'allocator state is shorter than its entry count implies'
    free = [struct.unpack_from('<QQ', buf, off + 8 + 16 * i) for i in range(count)]
    spare = None
    if size != list_size:
        assert size >= list_size + STATE_TRAILER_SIZE
        *spare, stored_crc = struct.unpack_from('<QQI', buf, off + list_size)
        assert stored_crc == crc32c(buf[off:off + list_size + 16]), 'allocator state checksum mismatch'
    return free, spare


def dump(path):
    buf = open(path, 'rb').read()
    print(f'== {path}: {len(buf)} bytes')
    slots = [read_header(buf, off) for off in SLOT_OFFSETS]
    for i, h in enumerate(slots):
        print(f' header slot {i} @ {SLOT_OFFSETS[i]}: valid={h["valid"]} seq={h["sequence_id"]} '
              f'root={h["index_root"]} file_size={h["file_size"]} '
              f'alloc=({h["alloc_off"]},{h["alloc_size"]}) comp={h["compression_type"]} '
              f'block={h["block_size"]} degree={h["b_tree_degree"]} '
              f'ft=({h["files_table_addr"]},{h["files_table_size"]}) n_files={h["n_files"]} '
              f'ft_crc={h["files_table_crc"]:#010x} ft_encoding={h["files_table_encoding"]} '
              f'flags=({h["compat"]:#x},{h["ro_compat"]:#x},{h["incompat"]:#x})')
    valid = [s for s in slots if s['valid']]
    if not valid:
        raise AssertionError('no valid header slot')
    h = max(valid, key=lambda s: s['sequence_id'])
    print(f' active header: seq={h["sequence_id"]}')

    node_size = 96 * h['b_tree_degree'] - 22
    regions = [(0, DATA_START, 'header x2')]

    table, table_size = h['files_table_addr'], h['files_table_size']
    if table:
        data = buf[table:table + table_size]
        assert crc32c(data) == h['files_table_crc'], 'files table checksum mismatch'
        encoding = h['files_table_encoding']
        regions.append((table, table_size, f'files table ({h["n_files"]} records, encoding {encoding})'))
        plain = decode_files_table(data, encoding)
        if plain is None:
            print(f'  files table packed with codec {encoding}, not listed')
        else:
            for i, (name, size, file_id) in enumerate(read_files_table(plain, h['n_files'])):
                print(f'  file[{i}] name={name!r} size={size} file_id={file_id}')

    index = read_node(buf, h['index_root'], {'nodes': [], 'entries': []})
    for off, depth, leaf, n, used in index['nodes']:
        regions.append((off, node_size, f'index node depth={depth} leaf={leaf} keys={n} used={used}'))

    stored = 0
    owners = {}
    for (file_id, pos), (addr, original) in index['entries']:
        blk = read_block(buf, addr)
        width = blk['codec'] >> 8 if blk['codec'] < CODEC_CUSTOM else 0
        assert not width or h['incompat'] & SHUFFLED_BLOCKS, 'shuffled block without the flag'
        assert blk['original'] == original, f'block at {addr} has another size than its index entry'
        # The position in a block is the one it was written at: insertions and removals in front of
        # it change only the index.
        assert blk['key'][0] == file_id or h['incompat'] & SHARED_BLOCKS, f'block at {addr} belongs to another file'
        assert blk['codec'] != 0 or blk['size'] == blk['original'], f'stored block at {addr} has two sizes'
        owners[addr] = owners.get(addr, 0) + 1
        if owners[addr] > 1:
            assert h['incompat'] & SHARED_BLOCKS, f'block at {addr} has several owners without the flag'
            continue
        stored += blk['total']
        regions.append((addr, blk['total'],
                        f'block file_id={file_id} pos={pos} size={original} stored={blk["size"]} '
                        f'codec={blk["codec"] if not width else blk["codec"] & 0xFF}'
                        f'{f" shuffled by {width}" if width else ""} sig={blk["sig"]}'))

    if h['alloc_off']:
        free, spare = read_allocator_state(buf, h['alloc_off'], h['alloc_size'])
        regions.append((h['alloc_off'], h['alloc_size'], f'allocator state: {len(free)} free regions'))
        if spare and spare[1]:
            regions.append((spare[0], spare[1], 'allocator state, spare slot'))
        regions += [(off, size, 'free') for off, size in free]

    regions.sort()
    print(' layout:')
    end = 0
    for off, size, what in regions:
        if off > end:
            print(f'  [{end:>10} .. {off:>10})  {off - end:>9}  ??? unaccounted')
        overlap = ' !!! overlaps the previous' if off < end else ''
        print(f'  [{off:>10} .. {off + size:>10})  {size:>9}  {what}{overlap}')
        end = max(end, off + size)
    if end < len(buf):
        print(f'  [{end:>10} .. {len(buf):>10})  {len(buf) - end:>9}  ??? unaccounted tail')
    print(f' entries={len(index["entries"])} blocks={len(owners)} nodes={len(index["nodes"])} node_size={node_size} '
          f'stored_block_bytes={stored}')


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    damaged = False
    for archive_path in sys.argv[1:]:
        try:
            dump(archive_path)
        except (AssertionError, struct.error, zlib.error) as error:
            damaged = True
            print(f'{archive_path}: damaged: {error}', file=sys.stderr)
    sys.exit(damaged)
