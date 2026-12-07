"""HoMM3 DEF 动画格式解析/解码。

结构：
- 全局头 16B: type, width, height, block_count
- palette: 256 * 3 字节 RGB
- 块表: 每块 16B(group_id, image_count, unk, unk) + image_count*13 名字 + image_count*4 偏移
- 帧: 32B 帧头(size, format, full_w, full_h, w, h, left, top) + 压缩像素
"""
import struct
from PIL import Image

D32_MAGIC = b'D32F'

# 生物 DEF 的行为组名（按 group_id，依据 VCMI 官方定义 + 实测）
CREATURE_GROUP_NAMES = {
    0: '行走', 1: '移动', 2: '静止', 3: '攻击-下',
    4: '攻击/射击', 5: '死亡', 6: '受击-下', 7: '死亡', 8: '尸体',
    9: '防御-上', 10: '防御-下', 11: '近战向上攻击', 12: '近战向下攻击', 13: '转身',
    14: '远程向上', 15: '远程向下', 16: '移动-下',
    17: '特殊-上', 18: '特殊-前', 19: '特殊-下',
    20: '移动开始', 21: '移动结束', 22: '死亡后尸体',
}

# 远程单位（组 4 是射击，否则是攻击）
_SHOOTER_DEFS = {
    'CLCBOW', 'CHCBOW', 'CELF', 'CGRELF', 'CMAGE', 'CAMAGE', 'CGENIE', 'CSULTA',
    'CMEDUS', 'CMEDUQ', 'CCYCLR', 'CCYCLLOR', 'CPLIZA', 'CALIZA', 'CAELEM',
    'CICEE', 'CLICH', 'CPLICH', 'CHALF', 'CSHARP', 'CEFREE', 'CEFRES',
    'CGOG', 'CMAGOG', 'CLTITA', 'CGTITA',
}


# 按 group_id 升序（DEF 文件自然顺序）
GROUP_DISPLAY_ORDER = list(range(0, 64))


def sort_groups(groups):
    order = {gid: i for i, gid in enumerate(GROUP_DISPLAY_ORDER)}
    return sorted(groups, key=lambda g: order.get(g['group_id'], 999))


def group_name(dtype, gid, def_name=''):
    if dtype == 0x42:
        if gid == 4:  # 组 4：射手是射击，近战是攻击
            base = def_name.rsplit('.', 1)[0].upper()
            return '射击' if base in _SHOOTER_DEFS else '攻击'
        return CREATURE_GROUP_NAMES.get(gid, '组%d' % gid)
    return '组%d' % gid

# 调色板索引 0-7 的特殊含义（VCMI 兼容）
# 0=青(透明) 1/2/3/4/6/7=阴影 5=黄(阵营旗,透明)
_SPECIAL_ALWAYS = {0, 1, 4}
_SPECIAL_CHECK = {2: (255, 100, 255), 3: (255, 50, 255),
                  5: (255, 255, 0), 6: (180, 0, 255), 7: (0, 255, 0)}
_TRANSPARENT_IDX = {0, 5}


def detect_special_indices(palette):
    special = set(_SPECIAL_ALWAYS)
    for idx, rgb in _SPECIAL_CHECK.items():
        if idx < len(palette) and all(abs(palette[idx][c] - rgb[c]) <= 8 for c in range(3)):
            special.add(idx)
    return special


def is_def(data):
    if len(data) < 16:
        return False
    dtype = struct.unpack_from('<I', data, 0)[0]
    return 0x40 <= dtype <= 0x49 or data[:4] == D32_MAGIC


def parse_def(data):
    if data[:4] == D32_MAGIC:
        raise ValueError('HotA D32 格式暂不支持')
    if len(data) < 16:
        raise ValueError('文件太小')
    dtype, width, height, block_count = struct.unpack_from('<4I', data, 0)
    if not (0x40 <= dtype <= 0x49):
        raise ValueError('不是 DEF 文件（type=0x%X）' % dtype)

    pos = 16
    palette = []
    for _ in range(256):
        if pos + 3 > len(data):
            break
        r, g, b = data[pos], data[pos + 1], data[pos + 2]
        palette.append((r, g, b))
        pos += 3

    groups = []
    for _ in range(block_count):
        if pos + 16 > len(data):
            break
        gid, img_count, _u1, _u2 = struct.unpack_from('<4I', data, pos)
        pos += 16
        names = []
        for _ in range(img_count):
            nm = data[pos:pos + 13].split(b'\x00')[0].decode('cp1252', 'replace')
            names.append(nm)
            pos += 13
        offsets = list(struct.unpack_from('<%dI' % img_count, data, pos))
        pos += img_count * 4
        groups.append({'group_id': gid, 'frames': [
            {'name': n, 'offset': o} for n, o in zip(names, offsets)]})

    return {'type': dtype, 'width': width, 'height': height,
            'palette': palette, 'groups': groups}


def _rle_row(data, pos, width, code_bits):
    """解码一行/一块。code_bits=8: code,length 各 1 字节；code_bits=3: 3/5 位紧凑。"""
    out = bytearray()
    produced = 0
    if code_bits == 8:
        while produced < width:
            code = data[pos]
            length = data[pos + 1] + 1
            pos += 2
            if code == 0xFF:
                out += data[pos:pos + length]
                pos += length
            else:
                out += bytes([code]) * length
            produced += length
    else:
        while produced < width:
            seg = data[pos]
            pos += 1
            code = seg >> 5
            length = (seg & 0x1F) + 1
            if code == 7:
                out += data[pos:pos + length]
                pos += length
            else:
                out += bytes([code]) * length
            produced += length
    return out


def decode_frame(data, fstart):
    if fstart + 32 > len(data):
        raise ValueError('帧偏移越界')
    size, fmt, fw, fh, w, h, left, top = struct.unpack_from('<IIIIIIii', data, fstart)
    if w == 0 or h == 0:
        raise ValueError('空帧')
    base = fstart + 32
    out = bytearray()

    if fmt == 0:
        out = bytearray(data[base:base + w * h])
    elif fmt == 1:
        line_offsets = struct.unpack_from('<%dI' % h, data, base)
        for row in range(h):
            out += _rle_row(data, base + line_offsets[row], w, 8)
    elif fmt == 2:
        line_offsets = struct.unpack_from('<%dH' % h, data, base)
        for row in range(h):
            out += _rle_row(data, base + line_offsets[row], w, 3)
    elif fmt == 3:
        blocks = max(1, w // 32)
        for row in range(h):
            row_pos = base + row * blocks * 2
            offs = struct.unpack_from('<%dH' % blocks, data, row_pos)
            for blk in offs:
                out += _rle_row(data, base + blk, 32, 3)[:32]
        out = out[:w * h]
    else:
        raise ValueError('未知帧格式 %d' % fmt)

    return {'fmt': fmt, 'full_width': fw, 'full_height': fh, 'width': w,
            'height': h, 'left': left, 'top': top, 'pixels': bytes(out[:w * h])}


def frame_to_image(palette, frame, show_shadow=False, team_color=None):
    """team_color: 传入 '#rrggbb' 时把 H3 阵营色的蓝色调色板项染成该色。"""
    w, h = frame['width'], frame['height']
    px = frame['pixels']
    img = Image.frombytes('P', (w, h), px)
    flat = []
    for i in range(256):
        flat.extend(palette[i] if i < len(palette) else (0, 0, 0))
    img.putpalette(flat)
    rgba = img.convert('RGBA')

    special = detect_special_indices(palette)
    team_idxs = set()
    if team_color:
        color = (tuple(int(team_color[i:i + 2], 16) for i in (1, 3, 5))
                 if isinstance(team_color, str) else tuple(team_color))
        # H3 生物 DEF 的阵营色不在 5 号项, 而是若干蓝色调色板项 (如 165/173/176)。
        # 按颜色挑出这些项, 保留原来的明暗层次再换色。
        team_idxs = {i for i, c in enumerate(palette[:256])
                     if c[2] > c[0] + 40 and c[2] > c[1] + 40 and c[2] > 100}
    pix = rgba.load()
    for y in range(h):
        base = y * w
        for x in range(w):
            idx = px[base + x]
            if idx in team_idxs:
                k = min(1.25, max(0.45, palette[idx][2] / 200.0))
                pix[x, y] = tuple(min(255, int(v * k)) for v in color) + (255,)
            elif idx in special:
                if show_shadow and idx not in _TRANSPARENT_IDX:
                    pix[x, y] = (0, 0, 0, 0x70)
                else:
                    pix[x, y] = (0, 0, 0, 0)

    canvas = Image.new('RGBA', (max(1, frame['full_width']), max(1, frame['full_height'])),
                       (0, 0, 0, 0))
    canvas.paste(rgba, (frame['left'], frame['top']))
    return canvas
