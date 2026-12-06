"""导出 JZGame mini_games/war 用的素材 (地形/兵种/城堡/金矿/音频 + manifest)。

用法:
    python export_assets.py [Heroes3 目录或 Data 目录] [-o 输出目录]

    Heroes3 目录可以给根目录也可以直接给 Data 目录 (里面要有 H3sprite.lod)。
    不给时用环境变量 H3_DATA; 找不到 H3 数据会直接报错退出。
    没有 H3 数据就没有素材 (war 启动会报错), 本脚本是唯一的素材来源。

输出目录默认是同级的 assets/ (mini_games/war/assets), 可用 -o 或环境变量 HEX_ASSETS 覆盖。
素材本身不入库 (见 assets/.gitignore), 换机器就用这个脚本重建。

输出布局 (v2 分级资源):
    data/*.csv                    玩法/表现数据表 (仓库内维护, 本脚本不生成)
    data/h3_asset_index.xml       H3sprite.lod 全量素材索引 (生成物, 不入库;
                                  只记有哪些 DEF/MSK, 不作为导出取值的来源)
    data/h3_creatures.csv         H3 生物属性表 (H3bitmap.lod/CRTRAITS.TXT 转出,
                                  生成物, 不入库; 兵种数值由它提供)
    manifest.json                 总览: 版本/data/textures/terrain/animations 索引
    terrain/terrain.png           地形图集; terrain/terrain.json 描述掩码表
    terrain/gold_mine.png
    castles/castle_blue.png / castle_red.png
    units/unit_<kind>.png         兵种图标
    units/<kind>_<team>/
        sheet.png                 紧裁帧图集 (无空白)
        frames.plist              标准 Cocos2D plist: 帧矩形/sourceSize/offset
        animation.json            本文件自己的 clips/loop/时长/actionSets
    flags/flags.json              玩家颜色旗帜索引 (色序/帧尺寸/文件/组矩形)
    flags/flag_<color>.png        8 个玩家色的旗子 (红蓝棕绿橙紫青粉)
    flags/flag_small_<dir>.png    左右小旗 6 帧横条 (城堡/中立建筑头顶)
    flags/abf0?_<color>.png       建筑上的玩家色旗帜: ABF01/02/03 x 8 色,
                                  行 = 10 种旗形/锚点, 列 = 8 帧摆动
    audio/*.wav                   BGM/战斗层/选中/3 种命中音 (war_scene.cpp 按名加载)

路径规则: manifest 里的路径相对 manifest 所在目录; animation.json 里的
texture/plist 相对它自己所在目录; plist 的 textureFileName 相对 plist 所在目录。

音频提取 (H3 素材不是直接能用的 PCM WAV):
  * Data/Heroes3.snd = u32 条目数 + 每条目 48 字节目录 (名字/ext/偏移/长度) + WAV 块;
    内嵌 WAV 全是 IMA ADPCM (tag 17), 而 JZGameAudio 只认 PCM, 必须转码。
    BUTTON -> select.wav; SWRDWNCE/CAVAWNCE/MONKWNCE -> hit1/2/3.wav。
  * MP3/GRASS.MP3、MP3/COMBAT01.MP3 取一段转成单声道 22050Hz PCM WAV, 并给循环层
    两端做淡入淡出, 避免接缝爆音。
  * 用 ffmpeg (PATH / FFMPEG 环境变量 / 本机 E:\\libs\\ffmpeg); 找不到或提取失败
    就不产出该文件, 游戏侧按"文件不存在"静音, 不再合成兜底音。

导出原则 (不要再加裁剪/补帧逻辑):
  1. 所有动作整组导出: DEF 的 group 里原来有多少帧就写多少帧, 一帧不裁、一帧不补。
  2. 保留 H3 原始体型: 取所有兵种全部动作的并集框, 全场共用同一个缩放系数;
     每个兵种再按自己所有帧的内容并集作为统一 sourceSize, 各帧 sourceColorRect/offset
     保留动作间的相对位移, 不留透明空白也不逐帧抖动。
  3. 动作组号按 H3 实测: 0 行走 / 2 静止 / 5 死亡 / 11 近战向上攻击 /
     12 近战向下攻击 / 14 远程向上 / 15 远程向下。近战攻击用 g12, 远程攻击用 g15。
  4. 攻击帧间隔 = ATTACK_TOTAL_SECONDS(0.9s) / 组帧数; animations.csv 的 hit 列
     只配"有没有命中事件", 命中帧统一取组里最后一帧 (近战/远程都一样)。
  5. 其它动作的每帧时长由 animations.csv 的 firstDuration/duration 平均得出,
     保证总时长与数据表一致; loop 必须显式写全, 否则 die/attack 会被当循环播。
  6. 阵营色按蓝色调色板项换成 blue/red, 保留原明暗层次。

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
import csv
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import wave
from xml.sax.saxutils import escape

from PIL import Image

BASE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, BASE)
import deffmt
import lodfmt

# 默认输出到脚本上一级的 assets/ (即 mini_games/war/assets), 跟着仓库走
DEFAULT_OUT = os.path.join(os.path.dirname(BASE), 'assets')

SOURCE_W, SOURCE_H = 224, 256
# 全场共用一个缩放框: 先按所有兵种的并集算出唯一 scale, 再统一套用,
# 这样相对体型与 H3 一致, 又不会留一大片空白。
BOX_W, BOX_H = 210, 240
# 阵营色: H3 的 DEF 里, 这些颜色替掉调色板里的蓝色项, 同一份素材烘出两队。
TEAM_COLORS = {'blue': '#5aaaff', 'red': '#ff6e6e'}
# 仓库存的玩法数据表: manifest 的 data 索引按这些文件名生成。
DATA_FILES = ('units.csv', 'skill_effects.csv', 'skills.csv', 'buffs.csv',
              'stars.csv', 'animations.csv', 'effects.csv')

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

# ---- 玩家颜色旗帜 ----
# 1) itgflags.def: 8 帧 = 8 个玩家色的旗子 (H3 玩家色序: 红蓝棕绿橙紫青粉)
FLAG_DEF = 'itgflags.def'
FLAG_COLORS = ('red', 'blue', 'tan', 'green', 'orange', 'purple', 'teal', 'pink')
# 2) CMFLAGL/R: 17x15 6 帧的左右小旗 (城堡/中立建筑头顶那种)
SMALL_FLAG_DEFS = (('left', 'CMFLAGL.def'), ('right', 'CMFLAGR.def'))
# 3) ABF01/02/03 + 颜色字母: 贴在建筑上的玩家色旗帜 (真正标识归属的那面旗)
#    每个 DEF 10 组 = 10 种旗形/锚点, 每组 8 帧摆动; 三族是同一批旗形在三个高度上。
FLAG_FAMILIES = ('ABF01', 'ABF02', 'ABF03')
# 文件名后缀 -> 玩家色 (实测: B 橙 / D 绿 / G 蓝 / K 粉 / L 红 / P 紫 / R 棕 / W 青)
FLAG_DEF_COLORS = (('B', 'orange'), ('D', 'green'), ('G', 'blue'), ('K', 'pink'),
                   ('L', 'red'), ('P', 'purple'), ('R', 'tan'), ('W', 'teal'))

# ---- 音频: 文件名与 war_scene.cpp 的 kAudio* 一一对应 ----
SND_FILE = 'Heroes3.snd'
SND_SELECT = 'BUTTON'                                 # UI 按钮音 -> 选中单位
SND_HITS = ('SWRDWNCE', 'CAVAWNCE', 'MONKWNCE')       # 剑士/骑士/僧侣受击 -> 3 个变体
MP3_BGM = 'GRASS.MP3'                                 # 草地地图主题
MP3_BATTLE = 'COMBAT01.MP3'                           # 战斗层 (叠加在 BGM 上)
AUDIO_SR = 22050
# 循环层只取片段, 常驻内存 (JZGameAudio 不支持流式); fade 压掉循环接缝。
AUDIO_LOOPS = {'bgm.wav': (12.0, 8.0), 'battle.wav': (8.0, 4.0)}
AUDIO_GAIN = {'bgm.wav': 0.55, 'battle.wav': 0.70}
LOOP_FADE_SECONDS = 0.20
# H3 曲子不同段落响度差很大: 直接截取的一段可能只有 -30dB RMS, 听感像没声音。
# 循环层统一抬到目标 RMS, 同时留峰值余量防爆音。
AUDIO_TARGET_RMS = 0.080
AUDIO_PEAK_CAP = 0.70

# 兵种素材来源: data/units.csv 的 def 列 (仓库内维护), 脚本里不写死 'Csword.def'
# 这类名字; 阵营色不区分, 同一份 DEF 烘蓝/红两套。

# 非攻击动作每帧显示秒数 (绝对时间, 不随帧数缩放)。
# die 用 0.15: 死亡组是 6~8 帧, 0.4 会拖到 2s 以上。
FRAME_SECONDS = {'idle': 0.15, 'walk': 0.15, 'die': 0.15}
# 攻击用固定总时长/hit时机, 不随真素材帧数变化:
# 第一帧铺到 hit 时刻, 其余平均铺满到总时长。hit 事件固定落在第 1 帧。
ATTACK_TOTAL_SECONDS = 0.9
ATTACK_HIT_SECONDS = 0.45
# (图集里的动作名, manifest 里 clip/action 名, 是否循环)
ACTIONS = (('idle', 'idle', True), ('walk', 'move', True),
           ('attack', 'attack', False), ('die', 'die', False))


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


# ---- def/LOD 读取 ---------------------------------------------------------
def find_entry(lod, name):
    """按 DEF 名在 LOD 里查条目 (大小写不敏感)。"""
    return next((e for e in lod['entries']
                 if e['name'].lower() == name.lower()), None)


def load_def(lod, name):
    entry = find_entry(lod, name)
    if entry is None:
        raise RuntimeError('LOD 中找不到 %s' % name)
    data = lodfmt.extract_entry(lod, entry)
    return data, deffmt.parse_def(data)


def frame_image(data, d, frame, team_color=None):
    f = deffmt.decode_frame(data, frame['offset'])
    return deffmt.frame_to_image(d['palette'], f, team_color=team_color)


def raw_group_frames(data, d, group_id, team_color=None):
    """该组全部原始帧 (不裁不缩放), 保持 DEF 里的画布与偏移。"""
    g = next((g for g in d['groups'] if g['group_id'] == group_id), None)
    if not g:
        return []
    return [frame_image(data, d, fr, team_color) for fr in g['frames']]


def fit_frames(imgs, gbox):
    """按**全场唯一**的 scale 摆放帧, 保留兵种间原始相对体型。

    gbox 是所有兵种所有动作内容的并集 (450x400 画布上的坐标)。所有帧都裁这同一
    个窗口、用同一个 scale, 因此骑士仍比弓箭手大, 但整体缩放到填满 224x256 帧。
    """
    x0, y0, x1, y1 = gbox
    w, h = max(1, x1 - x0), max(1, y1 - y0)
    scale = min(BOX_W / w, BOX_H / h)
    size = (max(1, int(w * scale)), max(1, int(h * scale)))
    origin = ((SOURCE_W - size[0]) // 2, (SOURCE_H - size[1]) // 2)
    out = []
    for im in imgs:
        crop = im.crop(gbox).resize(size, Image.NEAREST)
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


# ---- 兵种取帧规格 (代码知识) + 素材索引 (扫描产物) -------------------------
# H3 生物 DEF 的动作组号: idle/move/die 在全部 C*.def 上实测一致 (g2 静止 / g0 移动 /
# g5 死亡), 攻击组按近战/远程分 (g12 近战向下 / g15 远程向下)。这是"导出某个兵种该
# 取哪些帧"的取帧知识, 不属于 LOD 素材本身, 所以不进索引, 只在导出时用。
CREATURE_GROUPS = (('idle', 2), ('move', 0), ('die', 5))
ATTACK_GROUPS = {'melee': 12, 'ranged': 15}
INDEX_FILE = 'h3_asset_index.xml'

# ---- H3 生物属性表 (CRTRAITS.TXT -> data/h3_creatures.csv) -----------------
# H3bitmap.lod 里的 CRTRAITS.TXT 是 H3 的生物属性表 (GBK, tab 分隔, 前两行表头)。
# 兵种的 hp/攻防/伤害/速度/造价/产量一律从它来, units.csv 只留项目自己的配置。
H3_CREATURES_FILE = 'h3_creatures.csv'
CRTRAITS_LOD = 'H3bitmap.lod'
CRTRAITS_ENTRY = 'CRTRAITS.TXT'
# (输出列名, CRTRAITS.TXT 的列下标); 前 9 列是游戏读的, 后面留着做参照。
# CRTRAITS 列: 0 名字 1 复数 2-7 资源造价 8 金币 9 战力 10 AI值 11 产量 12 巢产量
#              13 HP 14 速度 15 攻 16 防 17 伤害低 18 伤害高 19 弹药 20 法术
#              21/22 冒险地图 23 特技说明 24 属性标记
CRTRAITS_FIELDS = (
    ('name', 0), ('hp', 13), ('speed', 14), ('attack', 15), ('defense', 16),
    ('damage_min', 17), ('damage_max', 18), ('cost', 8), ('growth', 11),
    ('shots', 19), ('fight_value', 9), ('ai_value', 10), ('abilities', 23),
)


def data_file_path(out_dir, name):
    """数据表查找顺序: 导出目录自带的 data/ 优先, 其次仓库维护的 assets/data/。"""
    for base in (out_dir, DEFAULT_OUT):
        path = os.path.join(base, 'data', name)
        if os.path.isfile(path):
            return path
    return None


def unit_list_from_csv(out_dir, lod):
    """兵种导出顺序与素材来源: units.csv 的 icon/def/attack_type + 取帧常量。

    返回 [{'kind','def','groups'(idle,move,attack,die)}], 顺序即导出顺序。
    kind 取 icon 去 'unit_' 前缀 (与 WarUnitType::resName 同一口径), DEF 取 def 列。
    没有占位美术了: DEF 不存在或动作组缺失直接报错。
    """
    csv_path = data_file_path(out_dir, 'units.csv')
    if not csv_path:
        raise RuntimeError('缺少玩法数据表 data/units.csv, 无法确定兵种素材来源')
    units, seen = [], set()
    with open(csv_path, newline='', encoding='utf-8') as f:
        rows = csv.DictReader(line for line in f if not line.startswith('#'))
        for row in rows:
            icon = (row.get('icon') or '').strip()
            kind = icon[5:] if icon.startswith('unit_') else icon
            kind = (kind or (row.get('kind') or '')).strip().lower()
            def_name = (row.get('def') or '').strip()
            if not kind or not def_name:
                continue   # 不导出素材的行 (如 Hero, 复用别的兵种 actionSet)
            if not def_name.lower().endswith('.def'):
                def_name += '.def'
            if kind in seen:
                raise RuntimeError('%s: kind 重复 (%s), 每行 icon 必须唯一'
                                   % (csv_path, kind))
            seen.add(kind)
            attack_type = (row.get('attack_type') or '').strip()
            if attack_type not in ATTACK_GROUPS:
                raise RuntimeError('%s: 兵种 %s 的 attack_type 必须是 melee/ranged'
                                   % (csv_path, kind))
            if find_entry(lod, def_name) is None:
                missing_asset(kind, def_name, 'DEF 不在 LOD 里')
            groups = dict(CREATURE_GROUPS, attack=ATTACK_GROUPS[attack_type])
            units.append({'kind': kind, 'def': def_name,
                          'groups': (groups['idle'], groups['move'],
                                     groups['attack'], groups['die'])})
    if not units:
        raise RuntimeError('%s 里没有任何带 def 的兵种行' % csv_path)
    return units


def scan_asset_index(lod):
    """扫 H3sprite.lod 全量条目: def 记画布/帧数/组号表, msk 只记名字。

    只收原始事实 (名字/尺寸/帧数/组号), 不含"哪组是 idle"这类取帧判断。
    """
    defs, masks, bad = [], [], []
    for entry in lod['entries']:
        name = entry['name']
        low = name.lower()
        if low.endswith('.msk'):
            masks.append(name)
            continue
        if not low.endswith('.def'):
            continue
        try:
            d = deffmt.parse_def(lodfmt.extract_entry(lod, entry))
        except Exception:       # 少数条目结构不是标准 DEF, 单独列出来
            bad.append(name)
            continue
        groups = ' '.join('%d:%d' % (g['group_id'], len(g['frames']))
                          for g in d['groups'])
        defs.append((name, d['width'], d['height'],
                     sum(len(g['frames']) for g in d['groups']), groups))
    defs.sort()
    masks.sort()
    bad.sort()
    return defs, masks, bad


def write_asset_index(path, lod):
    """把全量素材索引写成 XML (生成物, 不入库)。"""
    defs, masks, bad = scan_asset_index(lod)
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<!--',
        '  Heroes3 素材索引: H3sprite.lod 全量扫描结果, 只说明"有哪些素材"。',
        '  不参与导出取值 —— 兵种取哪个 DEF 在 data/units.csv 的 def 列, 取哪些组',
        '  由 tools/export_assets.py 的取帧常量决定。本文件由导出脚本生成, 不入库。',
        '    <def name width height frames groups="组号:帧数 ..."/>  动画素材',
        '    <mask name/>  地形掩码图;   <bad name/>  非标准 DEF 结构的条目',
        '-->',
        '<assetIndex version="1" defs="%d" masks="%d" bad="%d">'
        % (len(defs), len(masks), len(bad)),
        '  <defs>',
    ]
    for name, w, h, frames, groups in defs:
        lines.append('    <def name="%s" width="%d" height="%d" frames="%d" '
                     'groups="%s"/>' % (escape(name), w, h, frames, groups))
    lines += ['  </defs>', '  <masks>']
    for name in masks:
        lines.append('    <mask name="%s"/>' % escape(name))
    lines += ['  </masks>', '  <bad>']
    for name in bad:
        lines.append('    <bad name="%s"/>' % escape(name))
    lines += ['  </bad>', '</assetIndex>', '']
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines))
    print('素材索引: %d defs / %d masks / %d bad -> %s'
          % (len(defs), len(masks), len(bad), path))


def ensure_asset_index(out_dir, lod, lod_path):
    """索引缺了或比 LOD 旧就重扫 (全量约 1 秒, 生成的索引不入库)。"""
    path = os.path.join(out_dir, 'data', INDEX_FILE)
    if (os.path.isfile(path) and
            os.path.getmtime(path) >= os.path.getmtime(lod_path)):
        return path
    write_asset_index(path, lod)
    return path


# ---- H3 生物属性: CRTRAITS.TXT -> data/h3_creatures.csv -------------------
def read_crtraits(data_dir):
    """从 H3bitmap.lod 取 CRTRAITS.TXT (GBK) 并解析成生物属性行。"""
    lod_path = os.path.join(data_dir, CRTRAITS_LOD)
    if not os.path.isfile(lod_path):
        raise RuntimeError('找不到 %s (H3 生物属性表 CRTRAITS.TXT 在里面)'
                           % lod_path)
    lod = lodfmt.read_lod(lod_path)
    entry = find_entry(lod, CRTRAITS_ENTRY)
    if entry is None:
        raise RuntimeError('%s 里没有 %s' % (CRTRAITS_LOD, CRTRAITS_ENTRY))
    text = lodfmt.extract_entry(lod, entry).decode('gbk', 'replace')
    rows = []
    for line in text.splitlines():
        if not line.strip():
            continue                      # 阵营之间的空行
        cols = [c.strip() for c in line.split('\t')]
        if cols[0] in ('Name', 'Singular'):
            continue                      # 两行表头
        if len(cols) < 24 or not cols[0]:
            continue
        if cols[0].startswith('NOT USED'):
            continue                      # 预留位, 没有生物
        # 战争机器/箭塔这类不是可招募兵种 (产量 0), 不进兵种表。
        if not cols[13].isdigit() or int(cols[13]) <= 0 or not cols[11].isdigit() \
                or int(cols[11]) <= 0:
            continue
        rows.append(cols)
    if not rows:
        raise RuntimeError('%s 没有解析出任何生物行' % CRTRAITS_ENTRY)
    return rows


def export_h3_creatures(out_dir, data_dir):
    """把 H3 原表的兵种数值导成 data/h3_creatures.csv (生成物, 不入库)。

    游戏侧 WarSkills 按 units.csv 的 h3 列 (生物名) 到这张表取 hp/攻防/伤害/
    速度/造价/产量; 名字对不上就是配置错误, 启动直接报错。
    """
    rows = read_crtraits(data_dir)
    path = os.path.join(out_dir, 'data', H3_CREATURES_FILE)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='', encoding='utf-8') as f:
        f.write('# H3 生物属性: 由 tools/export_assets.py 从 %s/%s 导出, 不入库。\n'
                % (CRTRAITS_LOD, CRTRAITS_ENTRY))
        f.write('# units.csv 的 h3 列按 name 查这张表; 数值要改请改 H3 原表。\n')
        w = csv.writer(f, lineterminator='\n')
        w.writerow([name for name, _ in CRTRAITS_FIELDS])
        for cols in rows:
            w.writerow([cols[i] for _, i in CRTRAITS_FIELDS])
    print('H3 生物属性: %d 行 -> %s' % (len(rows), path))
    return path


# ---- 动画规格 (animations.csv 是权威) -------------------------------------
def read_anims(out_dir):
    """读仓库维护的 animations.csv, 缺失时用内置默认值。"""
    defaults = {'idle': (2, 0.30, 0.30, True, False),
                'move': (4, 0.15, 0.15, True, False),
                'attack': (3, 0.45, 0.225, False, True),
                'die': (2, 0.20, 0.20, False, False)}
    path = os.path.join(out_dir, 'data', 'animations.csv')
    out = dict(defaults)
    if not os.path.isfile(path):
        return out
    with open(path, newline='', encoding='utf-8') as f:
        rows = csv.DictReader(line for line in f if not line.startswith('#'))
        for row in rows:
            name = (row.get('action') or '').strip()
            if name not in defaults:
                continue
            out[name] = (int(row['frames']), float(row['firstDuration']),
                         float(row['duration']), int(row['loop']) != 0,
                         int(row.get('hit', '0')) != 0)
    return out


def missing_asset(kind, def_name, why):
    """素材缺失/动作组不全一律报错: 不再有用占位图顶替的分支。"""
    raise RuntimeError('兵种 %s 的素材不可用 (%s): %s\n'
                       '检查 units.csv 的 def 列与 H3 数据是否完整。'
                       % (kind, def_name, why))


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


# ---- 素材来源: H3 数据 ----------------------------------------------------
def collect_from_h3(lod, units):
    """读三套地形 def + 兵种 (DEF 名来自 units.csv 的 def 列) + 城堡 + 金矿。"""
    src = {'grass': [], 'road': [], 'sea': [],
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

    # 先扫一遍所有兵种的全部动作, 取内容并集。后面所有帧共用这个窗口和缩放,
    # 只做一次全局归一化 -> 兵种间相对大小与 H3 一致, 整体又填满帧画布。
    boxes = []
    for u in units:
        entry = find_entry(lod, u['def'])
        if entry is None:
            continue
        data = lodfmt.extract_entry(lod, entry)
        d = deffmt.parse_def(data)
        for g in d['groups']:
            if g['group_id'] in u['groups']:
                for fr in g['frames']:
                    b = frame_image(data, d, fr).getbbox()
                    if b:
                        boxes.append(b)
    if boxes:
        gbox = (min(b[0] for b in boxes), min(b[1] for b in boxes),
                max(b[2] for b in boxes), max(b[3] for b in boxes))
    else:
        gbox = (0, 0, SOURCE_W, SOURCE_H)
    print('全局兵种内容框 %s, 统一缩放 %.2fx' % (
        gbox, min(BOX_W / max(1, gbox[2] - gbox[0]),
                  BOX_H / max(1, gbox[3] - gbox[1]))))

    for u in units:
        key, def_name, groups = u['kind'], u['def'], u['groups']
        idle_g, move_g, atk_g, die_g = groups
        entry = find_entry(lod, def_name)
        if entry is None:
            missing_asset(key, def_name, 'DEF 不在 LOD 里')
        data = lodfmt.extract_entry(lod, entry)
        d = deffmt.parse_def(data)
        teams = {}
        for team, color in TEAM_COLORS.items():
            raw = {
                'idle': raw_group_frames(data, d, idle_g, color),
                'walk': raw_group_frames(data, d, move_g, color),
                'attack': raw_group_frames(data, d, atk_g, color),
                'die': raw_group_frames(data, d, die_g, color),
            }
            if any(not raw[a] for a in ('idle', 'walk', 'attack', 'die')):
                missing_asset(key, def_name,
                              '动作组缺失, 现有组 %s'
                              % sorted(g['group_id'] for g in d['groups']))
            # 全场同一个 gbox + scale, 不逐兵种归一化。
            flat = [im for action, _, _ in ACTIONS for im in raw[action]]
            fitted = iter(fit_frames(flat, gbox))
            frames = {action: [next(fitted) for _ in raw[action]]
                      for action, _, _ in ACTIONS}
            teams[team] = frames
        src['units'][key] = teams
        print('  %-7s <- %s  groups=%s  attack=%d 帧' %
              (key, def_name, groups, len(teams['blue']['attack'])))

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


# ---- 玩家颜色旗帜 ----------------------------------------------------------
def export_flags(lod, out_dir):
    """导出玩家颜色旗帜 (城堡/中立建筑头顶那个标识身份的小旗)。

        flags/flags.json            色序 + 帧尺寸 + 文件索引
        flags/flag_<color>.png      8 个玩家色静态旗 (整帧不裁, 保留旗杆位置)
        flags/flag_small_<dir>.png  左右朝向的小旗, 6 帧横向拼一条
    """
    flags_dir = os.path.join(out_dir, 'flags')
    os.makedirs(flags_dir, exist_ok=True)
    data, d = load_def(lod, FLAG_DEF)
    ims = [frame_image(data, d, fr) for fr in d['groups'][0]['frames']]
    if len(ims) < len(FLAG_COLORS):
        raise RuntimeError('%s 只有 %d 帧, 需要 %d 个玩家色'
                           % (FLAG_DEF, len(ims), len(FLAG_COLORS)))
    colors = []
    for name, im in zip(FLAG_COLORS, ims):
        file_name = 'flag_%s.png' % name
        im.save(os.path.join(flags_dir, file_name))
        colors.append({'name': name, 'file': file_name})
    defs = {'frameSize': [ims[0].width, ims[0].height], 'colors': colors}
    print('flags: %d 个玩家色 <- %s' % (len(colors), FLAG_DEF))

    small = {}
    for direction, def_name in SMALL_FLAG_DEFS:
        data, d = load_def(lod, def_name)
        frames = [frame_image(data, d, fr) for fr in d['groups'][0]['frames']]
        if not frames:
            raise RuntimeError('%s 没有帧' % def_name)
        w = max(im.width for im in frames)
        h = max(im.height for im in frames)
        sheet = Image.new('RGBA', (w * len(frames), h), (0, 0, 0, 0))
        for i, im in enumerate(frames):
            sheet.paste(im, (i * w, 0), im)
        file_name = 'flag_small_%s.png' % direction
        sheet.save(os.path.join(flags_dir, file_name))
        small[direction] = {'file': file_name, 'frameSize': [w, h],
                            'frames': len(frames)}
        print('flags: 小旗 %-5s %d 帧 <- %s' % (direction, len(frames), def_name))
    defs['small'] = small
    defs['banners'] = export_banner_flags(lod, flags_dir)

    path = os.path.join(flags_dir, 'flags.json')
    with open(path, 'w', encoding='utf-8') as f:
        json.dump(defs, f, ensure_ascii=False, indent=2)
        f.write('\n')
    print('flags def ->', path)
    return defs


def export_banner_flags(lod, flags_dir):
    """贴建筑上的玩家色旗帜: ABF01/02/03 × 8 色, 每族每色一张表。

    表布局: 行 = 组 (10 种旗形/锚点), 列 = 帧 (8 帧摆动), 单元格左上对齐;
    groups 里记每组在 96x64 画布里的矩形, 画的时候按对象位置把内容贴上去。
    """
    files = []
    for family in FLAG_FAMILIES:
        for code, color in FLAG_DEF_COLORS:
            def_name = '%s%s.def' % (family, code)
            entry = find_entry(lod, def_name)
            if entry is None:
                raise RuntimeError('缺少玩家色旗帜 %s' % def_name)
            data = lodfmt.extract_entry(lod, entry)
            d = deffmt.parse_def(data)
            rows = []
            for g in sorted(d['groups'], key=lambda g: g['group_id']):
                ims = [frame_image(data, d, fr) for fr in g['frames']]
                boxes = [im.getbbox() for im in ims if im.getbbox()]
                if not boxes:
                    continue
                box = (min(b[0] for b in boxes), min(b[1] for b in boxes),
                       max(b[2] for b in boxes), max(b[3] for b in boxes))
                rows.append((g['group_id'], box,
                             [im.crop(box) for im in ims]))
            if not rows:
                raise RuntimeError('%s 没有可用的帧' % def_name)
            cols = max(len(r[2]) for r in rows)
            cw = max(c.width for r in rows for c in r[2])
            ch = max(c.height for r in rows for c in r[2])
            sheet = Image.new('RGBA', (cw * cols, ch * len(rows)), (0, 0, 0, 0))
            groups = []
            for ri, (gid, box, cells) in enumerate(rows):
                for ci, im in enumerate(cells):
                    sheet.paste(im, (ci * cw, ri * ch), im)
                groups.append({'id': gid, 'frames': len(cells),
                               'rect': [box[0], box[1],
                                        box[2] - box[0], box[3] - box[1]]})
            file_name = '%s_%s.png' % (family.lower(), color)
            sheet.save(os.path.join(flags_dir, file_name))
            files.append({'family': family.lower(), 'color': color,
                          'def': def_name, 'file': file_name,
                          'canvas': [d['width'], d['height']],
                          'cellSize': [cw, ch], 'cols': cols,
                          'groups': groups})
    print('flags: 建筑旗帜 %d 张表 (%s x %d 色, 每张 10 组 x 8 帧)'
          % (len(files), '/'.join(FLAG_FAMILIES), len(FLAG_DEF_COLORS)))
    return {'cellNote': 'row=group, col=frame, 左上对齐; rect 是该组在原画布里的位置',
            'files': files}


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

    os.makedirs(os.path.join(out_dir, 'terrain'), exist_ok=True)
    atlas.save(os.path.join(out_dir, 'terrain', 'terrain.png'))
    src['mine'].save(os.path.join(out_dir, 'terrain', 'gold_mine.png'))

    # 地形描述数据化: 路径全部相对 terrain.json 所在目录, 不再生成 C++ 头文件。
    terrain_def = {
        'version': 1,
        'texture': 'terrain.png',
        'tileSize': [TILE_DST, TILE_DST],
        'cols': TERRAIN_COLS,
        'rows': TERRAIN_ROWS,
        'grass': {'base': GRASS_BASE, 'count': len(grass)},
        'road': {'base': ROAD_BASE, 'byMask': road_table},
        'sea': {'base': SEA_BASE, 'byMask': sea_table, 'water': sea_water},
    }
    terrain_json = os.path.join(out_dir, 'terrain', 'terrain.json')
    with open(terrain_json, 'w', encoding='utf-8') as f:
        json.dump(terrain_def, f, ensure_ascii=False, indent=2)
        f.write('\n')
    print('terrain def ->', terrain_json)


# ---- 写兵种帧条 / manifest ------------------------------------------------
def make_icon(img):
    """兵种图标: H3 待机帧缩到 64x64 (JZGame 里画在卡牌上)。"""
    return img.resize((64, 64), Image.LANCZOS)


def red_castle(img):
    """冒险城堡 H3 只有一个蓝色版本, 把蓝色部分染红做敌方城堡。"""
    out = img.copy()
    pix = out.load()
    for y in range(out.height):
        for x in range(out.width):
            r, g, b, a = pix[x, y]
            if a > 0 and b > r + 20 and b > g + 10:
                pix[x, y] = (min(255, int(b * 0.9)), int(g * 0.55),
                             min(255, int(r * 0.9)), a)
    return out


def cleanup_legacy_unit_pngs(units_dir):
    """删除旧 grid clip 留下的 <kind>_<team>_<action>.png。

    新布局是 units/<kind>_<team>/{sheet.png,frames.plist,animation.json};
    旧的平铺帧条 manifest 已不再引用, 留着只会重复占空间。
    """
    if not os.path.isdir(units_dir):
        return 0
    removed = 0
    for name in os.listdir(units_dir):
        path = os.path.join(units_dir, name)
        if not os.path.isfile(path) or not name.endswith('.png'):
            continue
        if name.startswith('unit_'):
            continue
        if len(name[:-4].split('_')) >= 3:
            os.remove(path)
            removed += 1
    return removed


def pack_frames(frames):
    """把 224x256 帧按内容紧裁装箱; frames=[(name, image)]。

    返回 (sheet, placed), placed=[(name, crop, bbox, x, y)]。
    """
    placed = []
    x = y = row_h = 0
    max_w = 1024
    for name, im in frames:
        bbox = im.getbbox()
        if not bbox:
            bbox = (0, 0, 1, 1)
        crop = im.crop(bbox)
        if x + crop.width > max_w:
            x, y, row_h = 0, y + row_h, 0
        placed.append((name, crop, bbox, x, y))
        x += crop.width
        row_h = max(row_h, crop.height)
    w = max((px + crop.width for _, crop, _, px, _ in placed), default=1)
    h = max((py + crop.height for _, crop, _, _, py in placed), default=1)
    sheet = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    for _, crop, _, px, py in placed:
        sheet.paste(crop, (px, py))
    return sheet, placed


def unit_source_box(frames):
    """整组帧的内容并集, 作为该动画文件的统一 sourceSize 画布。"""
    boxes = [im.getbbox() for _, im in frames if im.getbbox()]
    if not boxes:
        return (0, 0, 1, 1)
    return (min(b[0] for b in boxes), min(b[1] for b in boxes),
            max(b[2] for b in boxes), max(b[3] for b in boxes))


def write_unit_plist(path, placed, source_box):
    """标准 plist: 同组帧共用一个 sourceSize (整组内容并集), 保留相对位移。"""
    x0, y0, x1, y1 = source_box
    sw, sh = max(1, x1 - x0), max(1, y1 - y0)
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
        '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">',
        '<plist version="1.0">', '<dict>',
        '  <key>frames</key>', '  <dict>',
    ]
    for name, crop, bbox, px, py in placed:
        rx = bbox[0] - x0
        ry = bbox[1] - y0
        ox = rx + crop.width * 0.5 - sw * 0.5
        oy = ry + crop.height * 0.5 - sh * 0.5
        lines += [
            '    <key>%s</key>' % escape(name),
            '    <dict>',
            '      <key>frame</key><string>{{%d,%d},{%d,%d}}</string>' %
            (px, py, crop.width, crop.height),
            '      <key>offset</key><string>{%g,%g}</string>' % (ox, oy),
            '      <key>sourceSize</key><string>{%d,%d}</string>' % (sw, sh),
            '      <key>sourceColorRect</key><string>{{%d,%d},{%d,%d}}</string>' %
            (rx, ry, crop.width, crop.height),
            '      <key>rotated</key><false/>',
            '    </dict>',
        ]
    lines += [
        '  </dict>',
        '  <key>metadata</key>',
        '  <dict>',
        '    <key>textureFileName</key><string>sheet.png</string>',
        '  </dict>',
        '</dict>', '</plist>', '',
    ]
    with open(path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines))


def export_units(unit_groups, out_dir, anims, units):
    """每个 (兵种, 阵营) 一个目录: sheet.png + frames.plist + animation.json。

    兵种顺序与 set 名都按 units 表来 (表里不区分红蓝, 阵营色只是调色板烘法)。
    """
    units_dir = os.path.join(out_dir, 'units')
    os.makedirs(units_dir, exist_ok=True)
    legacy = cleanup_legacy_unit_pngs(units_dir)
    if legacy:
        print('units: removed %d legacy grid sheets' % legacy)
    textures, animations = {}, {}
    for u in units:
        key = u['kind']
        groups = unit_groups[key]
        icon = make_icon(groups['blue']['idle'][0])
        icon.save(os.path.join(units_dir, 'unit_%s.png' % key))
        textures['unit_%s' % key] = {'file': 'units/unit_%s.png' % key}

        for team in TEAM_COLORS:
            set_name = '%s_%s' % (key, team)
            unit_dir = os.path.join(units_dir, set_name)
            os.makedirs(unit_dir, exist_ok=True)
            frames, clips, actions = [], {}, {}

            for action, clip_name, loop in ACTIONS:
                imgs = groups[team][action]
                n = len(imgs)
                names = ['%s_%d' % (clip_name, i) for i in range(n)]
                frames.extend(zip(names, imgs))

                # 攻击组整组保留; 帧间隔 = 固定攻击总时长 / 帧数。
                # 其它动作的总时长仍跟 animations.csv 对齐。
                if clip_name == 'attack':
                    seconds = ATTACK_TOTAL_SECONDS / max(1, n)
                else:
                    first, dur = anims[clip_name][1], anims[clip_name][2]
                    seconds = (first + (n - 1) * dur) / max(1, n)
                clips[clip_name] = {'frames': names, 'duration': seconds,
                                    'loop': bool(loop)}
                act = {'clip': clip_name, 'loop': bool(loop)}
                # 表里只配"有没有 hit", 命中帧统一取最后一帧。
                if anims[clip_name][4]:
                    act['events'] = {str(n - 1): 'hit'}
                actions[clip_name] = act

            sheet, placed = pack_frames(frames)
            sheet.save(os.path.join(unit_dir, 'sheet.png'))
            write_unit_plist(os.path.join(unit_dir, 'frames.plist'), placed,
                             unit_source_box(frames))
            anim_def = {
                'texture': 'sheet.png',
                'plist': 'frames.plist',
                'clips': clips,
                'actionSets': {set_name: actions},
            }
            with open(os.path.join(unit_dir, 'animation.json'), 'w',
                      encoding='utf-8') as f:
                json.dump(anim_def, f, ensure_ascii=False, indent=2)
                f.write('\n')
            animations[set_name] = 'units/%s/animation.json' % set_name
        print('%s -> 2 阵营 x 4 动作 (plist)' % key)
    return textures, animations


def build_manifest(unit_groups, out_dir, units, flags):
    """v2 manifest 只做总览: 数据/贴图/地形描述/旗帜/动画文件索引。"""
    man = {
        'version': 2,
        'data': dict((name[:-4], {'file': 'data/' + name})
                     for name in DATA_FILES),
        'terrain': 'terrain/terrain.json',
        'flags': 'flags/flags.json',
        'textures': {
            'terrain': {'file': 'terrain/terrain.png'},
            'gold_mine': {'file': 'terrain/gold_mine.png'},
            'castle_blue': {'file': 'castles/castle_blue.png'},
            'castle_red': {'file': 'castles/castle_red.png'},
        },
        'animations': {},
    }
    # 玩家颜色旗帜: 每个色一个纹理 key, 小旗按朝向一个 key (6 帧横条)。
    for c in flags['colors']:
        man['textures']['flag_%s' % c['name']] = {'file': 'flags/' + c['file']}
    for direction, info in flags['small'].items():
        man['textures']['flag_small_%s' % direction] = {'file': 'flags/' + info['file']}
    for item in flags['banners']['files']:
        man['textures']['flag_%s_%s' % (item['family'], item['color'])] = \
            {'file': 'flags/' + item['file']}
    textures, animations = export_units(
        unit_groups, out_dir, read_anims(out_dir), units)
    man['textures'].update(textures)
    man['animations'].update(animations)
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


# ---- 音频提取 -------------------------------------------------------------
def find_ffmpeg():
    """ffmpeg 只用来把 ADPCM/MP3 转成引擎能播的 PCM WAV。"""
    exe = os.environ.get('FFMPEG')
    if exe and os.path.isfile(exe):
        return exe
    exe = shutil.which('ffmpeg')
    if exe:
        return exe
    exe = r'E:\libs\ffmpeg\ffmpeg\bin\ffmpeg.exe'   # 本机安装位置
    return exe if os.path.isfile(exe) else None


def read_h3_snd(path):
    """Heroes3.snd: u32 count + count*48 字节目录 + WAV 块; 返回 {大写名: wav 字节}。"""
    with open(path, 'rb') as f:
        data = f.read()
    count = struct.unpack_from('<I', data, 0)[0]
    entries = {}
    for i in range(count):
        rec = data[4 + i * 48:4 + (i + 1) * 48]
        if len(rec) < 48:
            break
        end = rec.find(b'\0')
        name = rec[:end if end >= 0 else len(rec)].decode('latin1', 'replace').upper()
        off, size = struct.unpack_from('<II', rec, 40)
        if off + size <= len(data) and data[off:off + 4] == b'RIFF':
            entries[name] = data[off:off + size]
    return entries


def ffmpeg_write(ffmpeg, args, dst, stdin_bytes=None):
    """成功才替换目标文件; 失败时保留 gen_audio 的合成兜底音。"""
    tmp = dst + '.tmp'
    cmd = [ffmpeg, '-hide_banner', '-loglevel', 'error', '-y'] + args + [
        '-f', 'wav', tmp]
    try:
        p = subprocess.run(cmd, input=stdin_bytes, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE)
        if p.returncode != 0:
            print('  ffmpeg 失败: %s' % p.stderr.decode('utf-8', 'replace').strip()[:200])
            return False
        os.replace(tmp, dst)
        return True
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)


def fade_loop_wav(path, seconds=LOOP_FADE_SECONDS):
    """循环层首尾压到 0, 循环点不爆音 (原地改 PCM 16bit)。"""
    with wave.open(path, 'rb') as w:
        ch, width, sr, frames = (w.getnchannels(), w.getsampwidth(),
                                 w.getframerate(), w.getnframes())
        pcm = bytearray(w.readframes(frames))
    if width != 2:
        return
    n = min(int(seconds * sr), frames)
    for i in range(n):
        g = i / float(n)
        for c in range(ch):
            head = (i * ch + c) * 2
            tail = ((frames - 1 - i) * ch + c) * 2
            struct.pack_into('<h', pcm, head,
                             int(struct.unpack_from('<h', pcm, head)[0] * g))
            struct.pack_into('<h', pcm, tail,
                             int(struct.unpack_from('<h', pcm, tail)[0] * g))
    with wave.open(path, 'wb') as w:
        w.setnchannels(ch)
        w.setsampwidth(width)
        w.setframerate(sr)
        w.writeframes(bytes(pcm))


def normalize_wav(path, target_rms=AUDIO_TARGET_RMS, peak_cap=AUDIO_PEAK_CAP):
    """把 PCM 16bit 响度抬到目标 RMS (只增益不衰减), 峰值封顶防削波。"""
    with wave.open(path, 'rb') as w:
        ch, width, sr, frames = (w.getnchannels(), w.getsampwidth(),
                                 w.getframerate(), w.getnframes())
        pcm = bytearray(w.readframes(frames))
    if width != 2 or not frames:
        return
    samples = struct.unpack('<%dh' % (len(pcm) // 2), bytes(pcm))
    rms = math.sqrt(sum(v * v for v in samples) / len(samples)) / 32768.0
    peak = max(abs(v) for v in samples) / 32768.0
    if rms <= 1e-6:
        return
    gain = min(target_rms / rms, peak_cap / peak)
    if gain <= 1.05:
        return
    out = bytearray(len(pcm))
    for i, v in enumerate(samples):
        struct.pack_into('<h', out, i * 2,
                         max(-32768, min(32767, int(v * gain))))
    with wave.open(path, 'wb') as w:
        w.setnchannels(ch)
        w.setsampwidth(width)
        w.setframerate(sr)
        w.writeframes(bytes(out))


def export_audio(out_dir, data_dir):
    """从 H3 素材里转出引擎能播的 PCM WAV (提不出来的就缺文件, 游戏侧静音)。"""
    audio_dir = os.path.join(out_dir, 'audio')
    os.makedirs(audio_dir, exist_ok=True)
    ffmpeg = find_ffmpeg()
    if not ffmpeg:
        print('audio: 未找到 ffmpeg, 跳过音频导出 (游戏侧静音)')
        return

    got = []
    snd_path = os.path.join(data_dir, SND_FILE)
    if os.path.isfile(snd_path):
        snd = read_h3_snd(snd_path)
        jobs = [(SND_SELECT, 'select.wav')]
        jobs += [(name, 'hit%d.wav' % (i + 1))
                 for i, name in enumerate(SND_HITS)]
        args = ['-f', 'wav', '-i', 'pipe:0', '-ac', '1',
                '-ar', str(AUDIO_SR), '-c:a', 'pcm_s16le']
        for name, target in jobs:
            blob = snd.get(name.upper())
            if blob and ffmpeg_write(ffmpeg, args,
                                     os.path.join(audio_dir, target), blob):
                got.append('%s<-%s' % (target, name))

    mp3_dir = os.path.join(os.path.dirname(data_dir), 'MP3')
    for target, source in (('bgm.wav', MP3_BGM), ('battle.wav', MP3_BATTLE)):
        path = os.path.join(mp3_dir, source)
        if not os.path.isfile(path):
            continue
        start, dur = AUDIO_LOOPS[target]
        args = ['-ss', str(start), '-t', str(dur), '-i', path,
                '-af', 'volume=%.2f' % AUDIO_GAIN[target],
                '-ac', '1', '-ar', str(AUDIO_SR), '-c:a', 'pcm_s16le']
        dst = os.path.join(audio_dir, target)
        if ffmpeg_write(ffmpeg, args, dst):
            fade_loop_wav(dst)
            normalize_wav(dst)
            got.append('%s<-%s' % (target, source))
    print('audio: %d/6 来自 H3 (%s), 缺的静音' %
          (len(got), ', '.join(got) if got else '无'))


def main(argv=None):
    parser = argparse.ArgumentParser(
        description='导出 mini_games/war 的素材 (必须有 H3 数据)')
    parser.add_argument('h3_data', nargs='?',
                        default=os.environ.get('H3_DATA'),
                        help='Heroes3 根目录或 Data 目录 (含 H3sprite.lod); '
                             '默认读环境变量 H3_DATA')
    parser.add_argument('-o', '--out', default=os.environ.get('HEX_ASSETS',
                                                             DEFAULT_OUT),
                        help='输出目录 (默认 mini_games/war/assets)')
    args = parser.parse_args(argv)

    data_dir = resolve_h3_data(args.h3_data)
    if not data_dir:
        parser.error('找不到 H3 数据 (H3sprite.lod): %s\n'
                     '没有 H3 数据就导不出素材, war 启动会直接报错。'
                     % (args.h3_data or '<未指定>'))
    print('H3 数据:', data_dir)

    out_dir = args.out
    os.makedirs(out_dir, exist_ok=True)
    os.makedirs(os.path.join(out_dir, 'castles'), exist_ok=True)
    lod_path = os.path.join(data_dir, 'H3sprite.lod')
    lod = lodfmt.read_lod(lod_path)
    # 兵种素材来源在 units.csv 的 def 列; 素材索引是纯扫描产物, 缺/旧就重扫。
    units = unit_list_from_csv(out_dir, lod)
    ensure_asset_index(out_dir, lod, lod_path)
    export_h3_creatures(out_dir, data_dir)   # 兵种数值表 (H3 原表, 不入库)
    src = collect_from_h3(lod, units)

    src['castle'].save(os.path.join(out_dir, 'castles', 'castle_blue.png'))
    red_castle(src['castle']).save(
        os.path.join(out_dir, 'castles', 'castle_red.png'))
    export_terrain(src, out_dir)
    flags = export_flags(lod, out_dir)
    export_audio(out_dir, data_dir)

    manifest_path = os.path.join(out_dir, 'manifest.json')
    with open(manifest_path, 'w', encoding='utf-8') as f:
        json.dump(build_manifest(src['units'], out_dir, units, flags), f,
                  ensure_ascii=False, indent=2)
        f.write('\n')
    print('manifest ->', manifest_path)
    print('done -> %s' % out_dir)


if __name__ == '__main__':
    main()
