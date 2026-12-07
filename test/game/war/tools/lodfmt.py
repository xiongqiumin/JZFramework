"""HoMM3 LOD 归档格式解析/提取/重建。

结构：
- 头部 0x5C (92) 字节: "LOD\\0" + version + count + 80 字节附加数据
- 条目表: count * 32 字节 = name[16] + offset + decomp_size + type + comp_size
- 数据区: 每个条目数据为 zlib 压缩（以 0x78 开头），少数原样存储
"""
import struct
import zlib

HEADER_SIZE = 0x5C
ENTRY_SIZE = 32


def read_lod(path):
    with open(path, 'rb') as f:
        data = f.read()
    if data[:4] != b'LOD\x00':
        raise ValueError('不是 LOD 文件')
    version = struct.unpack_from('<I', data, 4)[0]
    count = struct.unpack_from('<I', data, 8)[0]
    entries = []
    for i in range(count):
        off = HEADER_SIZE + i * ENTRY_SIZE
        if off + ENTRY_SIZE > len(data):
            break
        name = data[off:off + 16].split(b'\x00')[0].decode('latin1')
        offset, decomp_size, typ, comp_size = struct.unpack_from('<IIII', data, off + 16)
        entries.append({'index': i, 'name': name, 'offset': offset,
                        'decomp_size': decomp_size, 'type': typ,
                        'comp_size': comp_size})
    return {'version': version, 'count': len(entries), 'entries': entries,
            'header': data[:HEADER_SIZE], 'raw': data}


def is_compressed(blob):
    return len(blob) >= 2 and blob[0] == 0x78 and blob[1] in (0x01, 0x5E, 0x9C, 0xDA)


def extract_entry(lod, entry):
    raw = lod['raw']
    blob = raw[entry['offset']:entry['offset'] + entry['comp_size']]
    if is_compressed(blob):
        try:
            return zlib.decompress(blob)
        except zlib.error:
            pass
    return blob


def rebuild_lod(lod, replacements):
    """replacements: {name: bytes(未压缩)}。未替换条目直接复用原始压缩数据。"""
    raw = lod['raw']
    out = bytearray(lod['header'])
    out += b'\x00' * (len(lod['entries']) * ENTRY_SIZE)

    new_entries = []
    for e in lod['entries']:
        if e['name'] in replacements:
            data = replacements[e['name']]
            comp = zlib.compress(data, 9)
            decomp_size = len(data)
        else:
            comp = raw[e['offset']:e['offset'] + e['comp_size']]
            decomp_size = e['decomp_size']
        offset = len(out)
        out += comp
        new_entries.append((e['name'], offset, decomp_size, e['type'], len(comp)))

    for i, (name, offset, decomp_size, typ, comp_size) in enumerate(new_entries):
        off = HEADER_SIZE + i * ENTRY_SIZE
        nm = name.encode('latin1', 'replace')[:16].ljust(16, b'\x00')
        struct.pack_into('<16sIIII', out, off, nm, offset, decomp_size, typ, comp_size)
    return bytes(out)
