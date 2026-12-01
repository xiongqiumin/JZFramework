"""导出 JZGame mini_games/war 用的素材 (地形图集 / 兵种图集 / 城堡 / 金矿 + manifest)。

用法:
    python export_assets.py [Heroes3 目录或 Data 目录] [-o 输出目录]

    Heroes3 目录可以给根目录也可以直接给 Data 目录 (里面要有 H3sprite.lod)。
    不给时用环境变量 H3_DATA; 没有就生成占位素材。
    目录/LOD 不存在 (或 --placeholder) 时**生成一套占位素材**: 纯色草地、程序画的
    道路/海岸、几何体兵种。占位素材只为让 mini game 能编能跑, 不追求好看。

输出目录默认是同级的 assets/ (mini_games/war/assets), 可用 -o 或环境变量 HEX_ASSETS 覆盖。
素材本身不入库 (见 assets/.gitignore), 换机器就用这个脚本重建。

地形图集布局 (48 列 x 3 行, 每砖 64px):
    行 0 草地: 16 张平铺变体 (同掩码的可选砖, 引擎按格子 hash 挑)
    行 1 道路: 4 邻 16 掩码, 每种掩码一张 (规范件 + 导出期旋转烘焙)
    行 2 海面: blob47 的 47 个掩码, 每种一张 (按象限合成)
H3 原素材不按掩码排: dirtrd 只有 17 帧 8 向碎片, Watrtl 只有"边 / 外角 / 内角 /
纯水"四张规范件 (它的地图是手工画的, 海岸总是整边推进)。随机地图会走出一格一格的
台阶海岸, 掩码里带"边 + 角位"混合的 47 种组合, H3 没有对应美术, 所以海面砖按
掩码逐象限从前述规范件里取块拼出来 —— 岸线一定贴格边。
所有朝向都在导出期烘焙/合成好, 运行期只做 mask -> tile id 查表。
"""
import argparse
import json
import math
import os
import random
import sys

from PIL import Image, ImageDraw

BASE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, BASE)
import deffmt
import lodfmt

# 默认输出到脚本上一级的 assets/ (即 mini_games/war/assets), 跟着仓库走
DEFAULT_OUT = os.path.join(os.path.dirname(BASE), 'assets')

SOURCE_W, SOURCE_H = 224, 256
BOX_W, BOX_H = 210, 240
ATLAS_COLS = 4

TILE_SRC, TILE_DST = 32, 64
TERRAIN_COLS = 48       # 海面一行要放 blob47 的 47 张合成砖
GRASS_VARIANTS = 16
ROW_GRASS, ROW_ROAD, ROW_SEA = 0, 1, 2
GRASS_BASE = ROW_GRASS * TERRAIN_COLS
ROAD_BASE = ROW_ROAD * TERRAIN_COLS
SEA_BASE = ROW_SEA * TERRAIN_COLS
TERRAIN_ROWS = 3

GOLD_MINE_DEF = 'OVMINES.def'
GOLD_MINE_FRAME = 6       # PrMinGld
CASTLE_DEF = 'AVCCAST0.def'      # 冒险地图城堡 (不是城镇界面大图)

# 名称, LOD 条目, idle组, move组, attack组, die组
# 组号**按素材实测**, 不要照抄 deffmt.CREATURE_GROUP_NAMES (那张表对这三个文件是错的):
#   g0 = 移动 (迈步, 包围盒宽: 剑士 69x81)
#   g1 = 站立 (静止, 又窄又高: 剑士 35x89)
#   g3 = 攻击 (动作幅度最大的那组: 剑士横挥 / 弓兵拉弓放箭 / 骑兵长枪下刺)
#        g4 是"举着武器待命", 帧间几乎不动, 拿它当攻击会看不出在打人
#   g5 = 死亡 (末帧躺平: 剑士 43x37; g7 是 2 帧又高又窄的姿势, 不是死亡)
UNITS = [
    ('sword',  'Csword.def',  1, 0, 3, 5),
    ('archer', 'CLCBOW.def',  1, 0, 3, 5),
    ('knight', 'CCAVLR.def',  1, 0, 3, 5),
]
UNIT_KEYS = [u[0] for u in UNITS]
# 非攻击动作每帧显示秒数 (绝对时间, 不随帧数缩放)。
# die 用 0.15: 死亡组是 6~8 帧, 0.4 会拖到 2s 以上。
FRAME_SECONDS = {'idle': 0.15, 'walk': 0.15, 'die': 0.15}
# 攻击用固定总时长/hit时机, 不随真素材/占位素材帧数变化:
# 第一帧铺到 hit 时刻, 其余平均铺满到总时长。hit 事件固定落在第 1 帧。
ATTACK_TOTAL_SECONDS = 0.9
ATTACK_HIT_SECONDS = 0.45
# (图集里的动作名, manifest 里 clip/action 名, 是否循环)
ACTIONS = (('idle', 'idle', True), ('walk', 'move', True),
           ('attack', 'attack', False), ('die', 'die', False))
# 占位素材每组的帧数
PLACEHOLDER_FRAMES = {'idle': 4, 'walk': 4, 'attack': 3, 'die': 2}


def action_frame_seconds(action, n):
    """生成一组逐帧时长: attack 固定总长/hit时刻, 其它动作按固定每帧时长。"""
    if n <= 0:
        return []
    if action != 'attack':
        return [FRAME_SECONDS[action]] * n
    if n == 1:
        return [ATTACK_TOTAL_SECONDS]
    head = min(ATTACK_HIT_SECONDS, ATTACK_TOTAL_SECONDS)
    tail = (ATTACK_TOTAL_SECONDS - head) / (n - 1)
    return [head] + [tail] * (n - 1)

# ---- 规范件表 -------------------------------------------------------------
# 帧号 = 该 def 的 group 0 里的下标; mask = 该零件对应的掩码。
# 掩码按边带实测得出 (不是肉眼猜):
#   f0 0x6 拐角 / f6 0x7 丁字 / f10 0x5 竖直 / f12 0xA 水平 / f15 0x2 端点 / f16 0xF 十字
#
# 道路: 4 邻, bit0=N 1=E 2=S 3=W (与 JZTileAutoTiler 的 Four 位序一致)
ROAD_PIECES = [
    ('end',      15, 0x2),    # 只通 E
    ('straight', 10, 0x5),    # N + S
    ('straight', 12, 0xA),    # E + W
    ('corner',    0, 0x6),    # E + S
    ('tee',       6, 0x7),    # N + E + S
    ('cross',    16, 0xF),    # 四向
]
# 海面: 8 邻, bit0=N 1=NE 2=E 3=SE 4=S 5=SW 6=W 7=NW
# 掩码记的是"水"的方向。H3 只画了三种规范件 (边 / 外角 / 内角) + 纯水,
# 因为它的地图是手工画的, 海岸线总是整边推进; 我们这种随机游走出来的海岸会
# 出现"边 + 角位"混合的 47 种组合, H3 素材里没有 -> 这里按象限合成补齐。
SEA_SOURCES = {
    'water':  20,   # 纯水 (Watrtl 的深海帧, 20 起同形)
    'edge':    8,   # 陆地在 N
    'corner':  0,   # 陆地在 N+W
    'inner':  12,   # 只在 SE 角有陆地
}
ROAD_DOT_SRC = 16         # 道路掩码 0 (孤立一格) 从十字件中心裁一块合成
ROAD_DOT_CROP = 14

# 占位素材的规范件 (名称, 掩码), 图像由程序画
PH_ROAD_PIECES = [('end', 0x2), ('straight', 0x5), ('straight', 0xA),
                  ('corner', 0x6), ('tee', 0x7), ('cross', 0xF)]
PH_SEA_MASKS = {'water': 0xFF, 'edge': 0x7C, 'corner': 0x1C, 'inner': 0xF7}


def blob47_masks():
    """cornerMerge 后合法的 47 个八邻掩码 (角位置 1 要求两条相邻边也为 1)。"""
    out = []
    for m in range(256):
        ok = True
        for corner, (ea, eb) in ((1, (0, 2)), (3, (2, 4)),
                                 (5, (4, 6)), (7, (6, 0))):
            if m >> corner & 1 and not ((m >> ea & 1) and (m >> eb & 1)):
                ok = False
                break
        if ok:
            out.append(m)
    return out


BLOB_MASKS = blob47_masks()

# 占位素材配色
PH_GRASS = (92, 126, 58)
PH_ROAD = (150, 116, 72)
PH_ROAD_EDGE = (108, 80, 50)
PH_WATER = (36, 72, 120)
PH_SAND = (198, 176, 120)
PH_UNIT = {'sword': (110, 150, 210), 'archer': (110, 190, 140),
           'knight': (190, 150, 110)}


# ---- def/LOD 读取 ---------------------------------------------------------
def load_def(lod, name):
    entry = next((e for e in lod['entries']
                  if e['name'].lower() == name.lower()), None)
    if entry is None:
        raise RuntimeError('LOD 中找不到 %s' % name)
    data = lodfmt.extract_entry(lod, entry)
    return data, deffmt.parse_def(data)


def frame_image(data, d, frame):
    f = deffmt.decode_frame(data, frame['offset'])
    return deffmt.frame_to_image(d['palette'], f)


def raw_group_frames(data, d, group_id):
    """该组全部原始帧 (不裁不缩放), 保持 DEF 里的画布与偏移。"""
    g = next(g for g in d['groups'] if g['group_id'] == group_id)
    return [frame_image(data, d, fr) for fr in g['frames']]


def fit_frames(imgs):
    """**整组帧共用**一个包围盒和缩放, 各帧按相对位置摆进去。

    必须整组一起来: 逐帧各自裁透明边 + 居中会让同一只单位在待机/行走/攻击之间
    尺寸跳变、身体左右滑动 (H3 的帧画布一样, 但可见内容宽高逐帧不同)。
    """
    boxes = [im.getbbox() for im in imgs]
    boxes = [b for b in boxes if b]
    if not boxes:
        blank = Image.new('RGBA', (SOURCE_W, SOURCE_H), (0, 0, 0, 0))
        return [blank.copy() for _ in imgs]
    x0 = min(b[0] for b in boxes)
    y0 = min(b[1] for b in boxes)
    x1 = max(b[2] for b in boxes)
    y1 = max(b[3] for b in boxes)
    w, h = max(1, x1 - x0), max(1, y1 - y0)
    scale = min(BOX_W / w, BOX_H / h)
    size = (max(1, int(w * scale)), max(1, int(h * scale)))
    origin = ((SOURCE_W - size[0]) // 2, (SOURCE_H - size[1]) // 2)
    out = []
    for im in imgs:
        crop = im.crop((x0, y0, x1, y1)).resize(size, Image.NEAREST)
        canvas = Image.new('RGBA', (SOURCE_W, SOURCE_H), (0, 0, 0, 0))
        canvas.paste(crop, origin, crop)
        out.append(canvas)
    return out


def green_ratio(img):
    px = list(img.getdata())
    opaque = sum(1 for r, g, b, a in px if a > 0)
    green = sum(1 for r, g, b, a in px
                if a > 0 and g > r + 15 and g > b + 15)
    return green / max(1, opaque)


# ---- 旋转 / 规范件烘焙 -----------------------------------------------------
def _check_rot():
    """确认 ROTATE_270 = 顺时针 90° (左上像素应转到右上)。"""
    t = Image.new('RGBA', (4, 4), (0, 0, 0, 0))
    t.putpixel((0, 0), (255, 0, 0, 255))
    if t.transpose(Image.ROTATE_270).getpixel((3, 0))[0] != 255:
        raise RuntimeError('PIL ROTATE_270 不是顺时针 90°, 旋转表会错位')


_check_rot()


def rot_cw(img, k):
    for _ in range(k % 4):
        img = img.transpose(Image.ROTATE_270)
    return img


def rot_mask4(m, k):
    """顺时针旋转 k 次后的掩码 (bit0=N 1=E 2=S 3=W)。"""
    out = 0
    for d in range(4):
        if m >> d & 1:
            out |= 1 << ((d + k) % 4)
    return out


def rot_mask8(m, k):
    """顺时针旋转 k 次后的掩码 (bit0=N 1=NE 2=E ... 每格 45°)。"""
    out = 0
    for d in range(8):
        if m >> d & 1:
            out |= 1 << ((d + 2 * k) % 8)
    return out


def make_dot(img, crop=ROAD_DOT_CROP):
    """从十字件裁中心小块, 当成"孤立一格"的路面。"""
    w, h = img.size
    c = img.crop(((w - crop) // 2, (h - crop) // 2,
                  (w + crop) // 2, (h + crop) // 2))
    canvas = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    canvas.paste(c, ((w - crop) // 2, (h - crop) // 2), c)
    return canvas


def bake_pieces(sources, rot_mask):
    """[(图, 掩码, 名字)] + 4 个旋转 -> [(图, 掩码, 标签)]，重复掩码只留第一张。"""
    out, seen = [], set()
    for img, mask, name in sources:
        for k in range(4):
            m = rot_mask(mask, k)
            if m in seen:
                continue
            seen.add(m)
            out.append((rot_cw(img, k), m, '%s/%d' % (name, k)))
    return out


# 象限按旋转顺序编号: 0=NW 1=NE 2=SE 3=SW
# 每个象限贴着两条边 + 一个对角角位 (位号见 8 邻掩码定义)
QUADS = (
    # (左半?, 上半?, 边A, 边B, 对角角位)
    (True,  True,  0, 6, 7),   # NW: N(0) W(6) NW(7)
    (False, True,  0, 2, 1),   # NE: N(0) E(2) NE(1)
    (False, False, 4, 2, 3),   # SE: S(4) E(2) SE(3)
    (True,  False, 4, 6, 5),   # SW: S(4) W(6) SW(5)
)


def synth_sea_pieces(sources):
    """按 blob47 的 47 个掩码合成海砖: 每个 1/4 象限单独挑源贴回去。

    源只有四张 (纯水 / 陆地N的边 / 陆地NW的外角 / 陆地SE的内角), 旋转后取同一
    象限即可覆盖"边、边+角位填充、外角、内角、纯水"全部组合, 岸线一定贴格边。
    """
    water = sources['water']
    w, h = water.size
    half = w // 2

    def rect(q):
        left = 0 if QUADS[q][0] else half
        top = 0 if QUADS[q][1] else half
        return (left, top, left + half, top + half)

    out = []
    for mask in BLOB_MASKS:
        canvas = Image.new('RGBA', water.size, (0, 0, 0, 0))
        for q in range(4):
            _, _, sa, sb, corner = QUADS[q]
            land_a = not (mask >> sa & 1)
            land_b = not (mask >> sb & 1)
            land_c = not (mask >> corner & 1)
            if land_a and land_b:
                src = rot_cw(sources['corner'], q)        # 外角
            elif land_a:
                src = rot_cw(sources['edge'], (sa // 2))  # 单边
            elif land_b:
                src = rot_cw(sources['edge'], (sb // 2))
            elif land_c:
                src = rot_cw(sources['inner'], (q + 2) % 4)   # 内角
            else:
                src = water
            r = rect(q)
            canvas.paste(src.crop(r), (r[0], r[1]))
        out.append((canvas, mask, 'blob%02x' % mask))
    return out


def build_table(baked, table_size, base):
    """把已烘焙的零件摊成掩码表; 缺的掩码取汉明距离最近的一张。"""
    by_mask = {}
    for i, (img, m, tag) in enumerate(baked):
        by_mask.setdefault(m, i)
    table, exact = [], 0
    for mask in range(table_size):
        if mask in by_mask:
            table.append(base + by_mask[mask])
            exact += 1
            continue
        pick = min(range(len(baked)),
                   key=lambda i: (bin(baked[i][1] ^ mask).count('1'),
                                  -bin(baked[i][1]).count('1')))
        table.append(base + pick)
    print('    覆盖 %d/%d 个掩码, 其余取最近件' % (exact, table_size))
    return table


# ---- 占位素材 (没有 H3 数据时) ---------------------------------------------
def ph_grass(seed):
    rnd = random.Random(seed)
    s = TILE_SRC
    img = Image.new('RGBA', (s, s))
    px = img.load()
    for y in range(s):
        for x in range(s):
            k = rnd.randint(-14, 14)
            px[x, y] = (max(0, min(255, PH_GRASS[0] + k)),
                        max(0, min(255, PH_GRASS[1] + k)),
                        max(0, min(255, PH_GRASS[2] + k // 2)), 255)
    return img


def ph_road(mask):
    """4 邻掩码 -> 一根从中心伸向各连通方向的粗线。"""
    s = TILE_SRC
    img = Image.new('RGBA', (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    c = s // 2
    w = max(4, s // 5)
    dirs = ((0, -1), (1, 0), (0, 1), (-1, 0))
    if mask == 0:
        d.ellipse((c - w, c - w, c + w, c + w), fill=PH_ROAD)
        return img
    for i, (dx, dy) in enumerate(dirs):
        if mask >> i & 1:
            d.line(((c, c), (c + dx * c, c + dy * c)), fill=PH_ROAD, width=w)
    d.ellipse((c - w // 2, c - w // 2, c + w // 2, c + w // 2), fill=PH_ROAD)
    return img


def ph_sea(mask):
    """8 邻掩码 (记录水的方向) -> 蓝色水面 + 陆地侧的沙边。"""
    s = TILE_SRC
    band = s * 3 // 8
    img = Image.new('RGBA', (s, s), PH_WATER + (255,))
    px = img.load()
    rnd = random.Random(mask)
    wob = [rnd.randint(-3, 3) for _ in range(s)]

    def land_at(x, y):
        dn, de, ds, dw = y, s - 1 - x, s - 1 - y, x
        bn, be, bs, bw = band + wob[x], band + wob[y], band + wob[x], band + wob[y]
        if not (mask >> 0) & 1 and dn < bn:
            return True
        if not (mask >> 2) & 1 and de < be:
            return True
        if not (mask >> 4) & 1 and ds < bs:
            return True
        if not (mask >> 6) & 1 and dw < bw:
            return True
        if not (mask >> 1) & 1 and dn < bn and de < be:
            return True
        if not (mask >> 3) & 1 and ds < bs and de < be:
            return True
        if not (mask >> 5) & 1 and ds < bs and dw < bw:
            return True
        if not (mask >> 7) & 1 and dn < bn and dw < bw:
            return True
        return False

    for y in range(s):
        for x in range(s):
            if land_at(x, y):
                k = rnd.randint(-10, 10)
                px[x, y] = (max(0, PH_SAND[0] + k), max(0, PH_SAND[1] + k),
                            max(0, PH_SAND[2] + k), 255)
    return img


def ph_unit_frame(color, action, i, n):
    """占位兵种帧: 一个会上下浮动的小方块 + 头。"""
    img = Image.new('RGBA', (SOURCE_W, SOURCE_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    bob = int(4 * math.sin(i / max(1, n) * 2 * math.pi))
    w, h = 76, 108
    x0 = (SOURCE_W - w) // 2
    y0 = SOURCE_H - h - 44 + bob
    if action == 'die':
        h = max(18, h // (i + 2))
        y0 = SOURCE_H - h - 44
    d.rectangle((x0, y0, x0 + w, y0 + h), fill=color + (255,))
    d.rectangle((x0 + 6, y0 + 6, x0 + w - 6, y0 + 6 + 8),
                fill=(255, 255, 255, 90))
    r = 17
    cy = y0 - r + 2
    d.ellipse((SOURCE_W // 2 - r, cy - r, SOURCE_W // 2 + r, cy + r),
              fill=color + (255,))
    return img


def ph_castle():
    img = Image.new('RGBA', (96, 96), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rectangle((16, 34, 80, 92), fill=(150, 150, 165, 255))
    for i in range(4):
        d.rectangle((16 + i * 17, 22, 16 + i * 17 + 10, 34),
                    fill=(170, 170, 185, 255))
    d.rectangle((40, 58, 56, 92), fill=(70, 60, 60, 255))
    return img


def ph_mine():
    img = Image.new('RGBA', (48, 48), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.polygon(((24, 4), (44, 20), (24, 44), (4, 20)), fill=(232, 200, 92, 255))
    d.polygon(((24, 12), (36, 21), (24, 36), (12, 21)), fill=(255, 232, 150, 255))
    return img


# ---- 素材来源: H3 数据 或 占位 --------------------------------------------
def collect_from_h3(lod):
    """读三套地形 def + 兵种 + 城堡 + 金矿。"""
    src = {'kind': 'h3', 'grass': [], 'road': [], 'sea': [],
           'units': {}, 'castle': None, 'mine': None}

    data, d = load_def(lod, 'GRASTL.def')
    decoded = [frame_image(data, d, fr) for fr in d['groups'][0]['frames']]
    # 只取纯绿帧 (H3 的 tgrb 系列), 去掉带大块泥土的草地砖。
    src['grass'] = [im for _, im in sorted(
        ((green_ratio(im), im) for im in decoded),
        key=lambda pair: pair[0], reverse=True)[:GRASS_VARIANTS]]

    data, d = load_def(lod, 'dirtrd.def')
    decoded = [frame_image(data, d, fr) for fr in d['groups'][0]['frames']]
    src['road'] = [(decoded[idx], mask, name) for name, idx, mask in ROAD_PIECES]
    src['road'].append((make_dot(decoded[ROAD_DOT_SRC]), 0, 'dot'))

    data, d = load_def(lod, 'Watrtl.def')
    decoded = [frame_image(data, d, fr) for fr in d['groups'][0]['frames']]
    src['sea'] = {key: decoded[idx] for key, idx in SEA_SOURCES.items()}

    for key, def_name, idle_g, move_g, atk_g, die_g in UNITS:
        data, d = load_def(lod, def_name)
        raw = {
            'idle': raw_group_frames(data, d, idle_g),
            'walk': raw_group_frames(data, d, move_g),
            'attack': raw_group_frames(data, d, atk_g),
            'die': raw_group_frames(data, d, die_g),
        }
        # 一只单位的**所有动作**共用同一个包围盒/缩放, 切换动作时尺寸才不会跳。
        flat = [im for action, _, _ in ACTIONS for im in raw[action]]
        fitted = iter(fit_frames(flat))
        src['units'][key] = {action: [next(fitted) for _ in raw[action]]
                             for action, _, _ in ACTIONS}

    data, d = load_def(lod, CASTLE_DEF)
    castle = frame_image(data, d, d['groups'][0]['frames'][0])
    box = castle.getbbox()
    if box:
        castle = castle.crop(box)      # 冒险地图城堡保持原比例
    src['castle'] = castle

    data, d = load_def(lod, GOLD_MINE_DEF)
    mine = frame_image(data, d, d['groups'][0]['frames'][GOLD_MINE_FRAME])
    box = mine.getbbox()
    if box:
        mine = mine.crop(box)
    src['mine'] = mine.resize((mine.width * 2, mine.height * 2), Image.NEAREST)
    return src


def collect_placeholder():
    src = {'kind': 'placeholder',
           'grass': [ph_grass(i * 7919 + 13) for i in range(GRASS_VARIANTS)],
           'road': [(ph_road(mask), mask, name) for name, mask in PH_ROAD_PIECES]
                   + [(ph_road(0), 0, 'dot')],
           'sea': {key: ph_sea(mask) for key, mask in PH_SEA_MASKS.items()},
           'units': {}, 'castle': ph_castle(), 'mine': ph_mine()}
    for key in UNIT_KEYS:
        src['units'][key] = {
            action: [ph_unit_frame(PH_UNIT[key], action, i, n)
                     for i in range(n)]
            for action, n in PLACEHOLDER_FRAMES.items()
        }
    return src


# ---- 写地形图集 + 掩码表头 ------------------------------------------------
def export_terrain(src, out_dir):
    atlas = Image.new('RGBA', (TILE_DST * TERRAIN_COLS, TILE_DST * TERRAIN_ROWS),
                      (0, 0, 0, 0))
    road_table, sea_table = [], []
    sea_water = SEA_BASE

    # 草地: 同一种地貌的平铺变体, 由引擎按格子 hash 挑, 不参与掩码表。
    grass = src['grass'][:GRASS_VARIANTS]
    for i, img in enumerate(grass):
        img = img.resize((TILE_DST, TILE_DST), Image.NEAREST)
        atlas.paste(img, (i * TILE_DST, ROW_GRASS * TILE_DST), img)
    print('terrain grass: %d 变体' % len(grass))

    # 道路: 4 邻 16 掩码, 规范件 + 旋转烘焙。
    # 海面: blob47 的 47 个掩码, 按象限合成 (H3 素材只有边/外角/内角三族)。
    jobs = (('road', ROW_ROAD, bake_pieces(src['road'], rot_mask4), 16),
            ('sea', ROW_SEA, synth_sea_pieces(src['sea']), 256))
    for key, row, baked, table_size in jobs:
        if len(baked) > TERRAIN_COLS:
            raise RuntimeError('%s 烘焙出 %d 张, 超过图集一行 %d 列'
                               % (key, len(baked), TERRAIN_COLS))
        table = build_table(baked, table_size, row * TERRAIN_COLS)
        if key == 'road':
            road_table = table
        else:
            sea_table = table
            sea_water = (row * TERRAIN_COLS +
                         next(i for i, b in enumerate(baked) if b[1] == 0xFF))
        for i, (img, mask, tag) in enumerate(baked):
            img = img.resize((TILE_DST, TILE_DST), Image.NEAREST)
            atlas.paste(img, (i * TILE_DST, row * TILE_DST), img)
            print('terrain %-5s -> row %d tile %2d  mask 0x%02x  %s' %
                  (key, row, i, mask, tag))

    atlas.save(os.path.join(out_dir, 'terrain_atlas.png'))
    src['mine'].save(os.path.join(out_dir, 'gold_mine.png'))

    header = os.path.join(os.path.dirname(os.path.abspath(out_dir)),
                          'terrain_tiles.h')
    with open(header, 'w', encoding='utf-8') as f:
        f.write('// 由 war/tools/export_assets.py 生成, 不要手改。\n')
        f.write('// 图集 %d 列 x %d 行, 每格 %dpx: 行0 草地变体 / 行1 道路 4 邻 / '
                '行2 海面 8 邻。\n' % (TERRAIN_COLS, TERRAIN_ROWS, TILE_DST))
        f.write('// 道路/海面的朝向是导出期旋转烘焙好的, 运行期只查表。\n')
        f.write('#pragma once\n\nnamespace warterrain {\n\n')
        f.write('const int kCols = %d;\n' % TERRAIN_COLS)
        f.write('const int kTileSize = %d;\n' % TILE_DST)
        f.write('const int kGrassBase = %d;   // 草地变体起点\n' % GRASS_BASE)
        f.write('const int kGrassCount = %d;\n' % len(grass))
        f.write('const int kRoadBase = %d;    // 4 邻 16 掩码起点\n' % ROAD_BASE)
        f.write('const int kSeaBase = %d;     // 8 邻 256 掩码起点\n' % SEA_BASE)
        f.write('const int kSeaWater = %d;    // 纯水砖 (无岸)\n' % sea_water)
        f.write('\n// 4 邻掩码 (bit0=N 1=E 2=S 3=W) -> tile id\n')
        f.write('const int kRoadByMask[16] = {\n')
        for i in range(0, 16, 8):
            f.write('    ' + ', '.join(str(v) for v in road_table[i:i + 8]) + ',\n')
        f.write('};\n')
        f.write('\n// 8 邻掩码 (bit0=N 1=NE 2=E 3=SE 4=S 5=SW 6=W 7=NW) -> tile id\n')
        f.write('const int kSeaByMask[256] = {\n')
        for i in range(0, 256, 16):
            f.write('    ' + ', '.join(str(v) for v in sea_table[i:i + 16]) + ',\n')
        f.write('};\n\n} // namespace warterrain\n')
    print('tiles header ->', header)


# ---- 写兵种图集 / plist / manifest ----------------------------------------
def write_plist(path, names, texture, rows):
    lines = ['<?xml version="1.0" encoding="UTF-8"?>', '<plist version="1.0">',
             '<dict>', '<key>frames</key><dict>']
    for i, name in enumerate(names):
        x = (i % ATLAS_COLS) * SOURCE_W
        y = (i // ATLAS_COLS) * SOURCE_H
        lines += [
            '<key>%s</key><dict>' % name,
            '<key>frame</key><string>{{%d,%d},{%d,%d}}</string>' %
            (x, y, SOURCE_W, SOURCE_H),
            '<key>offset</key><string>{0,0}</string>',
            '<key>sourceSize</key><string>{%d,%d}</string>' % (SOURCE_W, SOURCE_H),
            '<key>rotated</key><false/>',
            '<key>sourceColorRect</key><string>{{0,0},{%d,%d}}</string>' %
            (SOURCE_W, SOURCE_H),
            '</dict>',
        ]
    lines += ['</dict>', '<key>metadata</key><dict>',
              '<key>textureFileName</key><string>%s</string>' % texture,
              '<key>size</key><string>{%d,%d}</string>' %
              (SOURCE_W * ATLAS_COLS, SOURCE_H * rows),
              '</dict>', '</dict>', '</plist>']
    with open(path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines) + '\n')


def export_unit(key, groups, out_dir):
    groups['idle'][0].save(os.path.join(out_dir, 'unit_%s.png' % key))

    names, sheets = [], []
    for action, _, _ in ACTIONS:
        for i, im in enumerate(groups[action]):
            names.append('%s_%s_%d' % (key, action, i))
            sheets.append(im)

    rows = max(1, math.ceil(len(sheets) / ATLAS_COLS))
    atlas = Image.new('RGBA', (SOURCE_W * ATLAS_COLS, SOURCE_H * rows),
                      (0, 0, 0, 0))
    for i, im in enumerate(sheets):
        atlas.paste(im, ((i % ATLAS_COLS) * SOURCE_W,
                         (i // ATLAS_COLS) * SOURCE_H), im)
    atlas_name = '%s_atlas.png' % key
    atlas.save(os.path.join(out_dir, atlas_name))
    write_plist(os.path.join(out_dir, '%s.plist' % key),
                names, atlas_name, rows)
    print('%s -> %s  idle=%d walk=%d attack=%d die=%d' %
          ((key, atlas_name) + tuple(len(groups[a]) for a, _, _ in ACTIONS)))


def build_manifest(unit_groups):
    """manifest 完全由本脚本生成 (以前是读旧文件改, 新环境没有就起不来)。"""
    man = {'textures': {}, 'atlases': {}, 'clips': {}, 'actionSets': {}}
    files = {'castle_blue': 'castle_blue.png', 'gold_mine': 'gold_mine.png',
             'terrain': 'terrain_atlas.png'}
    for name, file_name in files.items():
        man['textures'][name] = {'file': 'war_assets/%s' % file_name}
    for key in UNIT_KEYS:
        man['textures']['unit_%s' % key] = {
            'file': 'war_assets/unit_%s.png' % key}
        sheet = '%s_sheet' % key
        man['atlases'][sheet] = {
            'texture': 'war_assets/%s_atlas.png' % key,
            'plist': 'war_assets/%s.plist' % key}
        actions = {}
        for action, clip_name, loop in ACTIONS:
            n = len(unit_groups[key][action])
            durations = action_frame_seconds(action, n)
            # loop 必须**显式写全**: 资源管理器对缺失的 loop 键按 true 处理,
            # 一旦 die/attack 少写这个键就会循环播放 —— die 永远播不完,
            # 完成回调不触发, 死亡的兵永远不会被移除。
            clip = {'atlas': sheet,
                    'duration': durations[0] if durations else 0.1,
                    'loop': bool(loop),
                    'frames': [{'name': '%s_%s_%d' % (key, action, i),
                                'duration': durations[i]} for i in range(n)]}
            man['clips']['%s_%s' % (key, clip_name)] = clip
            actions[clip_name] = {'clip': '%s_%s' % (key, clip_name)}
        # hit 固定落在第 1 帧 (第一帧时长 = ATTACK_HIT_SECONDS), 与帧数无关。
        attack_n = len(unit_groups[key]['attack'])
        actions['attack']['events'] = {
            str(1 if attack_n > 1 else 0): 'hit'}
        man['actionSets'][key] = actions
    return man


# ---- main -----------------------------------------------------------------
def resolve_h3_data(arg):
    """允许传 Heroes3 根目录 (里面有 Data) 或直接传 Data 目录。"""
    if not arg:
        return None
    for cand in (arg, os.path.join(arg, 'Data')):
        if os.path.isfile(os.path.join(cand, 'H3sprite.lod')):
            return cand
    return None


def main(argv=None):
    parser = argparse.ArgumentParser(
        description='导出 mini_games/war 的素材 (没有 H3 数据就生成占位素材)')
    parser.add_argument('h3_data', nargs='?',
                        default=os.environ.get('H3_DATA'),
                        help='Heroes3 根目录或 Data 目录 (含 H3sprite.lod); '
                             '默认读环境变量 H3_DATA, 没有就生成占位素材')
    parser.add_argument('-o', '--out', default=os.environ.get('HEX_ASSETS',
                                                             DEFAULT_OUT),
                        help='输出目录 (默认 mini_games/war/assets)')
    parser.add_argument('--placeholder', action='store_true',
                        help='强制生成占位素材, 不读 H3 数据')
    args = parser.parse_args(argv)

    data_dir = None if args.placeholder else resolve_h3_data(args.h3_data)
    if data_dir:
        print('H3 数据:', data_dir)
        src = collect_from_h3(lodfmt.read_lod(os.path.join(data_dir, 'H3sprite.lod')))
    else:
        print('没有找到 H3 数据 (%s), 生成占位素材' % args.h3_data)
        src = collect_placeholder()

    out_dir = args.out
    os.makedirs(out_dir, exist_ok=True)
    src['castle'].save(os.path.join(out_dir, 'castle_blue.png'))
    export_terrain(src, out_dir)
    for key in UNIT_KEYS:
        export_unit(key, src['units'][key], out_dir)

    manifest_path = os.path.join(out_dir, 'manifest.json')
    with open(manifest_path, 'w', encoding='utf-8') as f:
        json.dump(build_manifest(src['units']), f,
                  ensure_ascii=False, indent=2)
        f.write('\n')
    print('manifest ->', manifest_path)
    print('done (%s) -> %s' % (src['kind'], out_dir))


if __name__ == '__main__':
    main()
