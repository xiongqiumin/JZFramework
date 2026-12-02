"""生成 war 场景的占位图片 + manifest.json。

data/*.csv 是仓库内维护的数据表, 本脚本不再生成, 只读 units.csv 决定兵种外形。
图片是占位素材 (无 Heroes3 数据时用), 与 export_assets.py (真 H3 素材) 二选一:
两者都写 war_assets/manifest.json。

用法:
    python gen_placeholder_assets.py [-o 输出目录]
默认输出 war/assets/ (脚本上一级)。依赖 PIL。

图集布局必须与 terrain_tiles.h 一致: 48 列 x 3 行, 每砖 64px,
行0 草地变体 / 行1 道路 4 邻 / 行2 海面 8 邻 (blob47 与 kSeaByMask 对应)。
"""
import argparse
import json
import os
import sys

from PIL import Image, ImageDraw

BASE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, BASE)
import deffmt  # noqa: F401  (与 export_assets.py 同目录, 保持工具链一致)

DEFAULT_OUT = os.path.join(os.path.dirname(BASE), 'assets')

TILE = 64
TERRAIN_COLS = 48
GRASS_BASE, ROAD_BASE, SEA_BASE = 0, 48, 96
GRASS_COLORS = ['#4f8f3a', '#568f3f', '#47863a', '#5c9842']

# 与 terrain_tiles.h 的 kRoadByMask 完全一致 (int 掩码 -> tile id)
ROAD_BY_MASK = [
    63, 51, 48, 57, 49, 52, 54, 58,
    50, 56, 53, 61, 55, 60, 59, 62,
]
SEA_WATER = 142
SEA_SAND = '#c6b078'
SEA_WATER_COLOR = '#244878'
SEA_BAND = 6

UNIT_W, UNIT_H = 224, 256
TEAM_COLORS = {'blue': '#5aaaff', 'red': '#ff6e6e'}

# 动作帧规格与 units.csv/animations.csv 对齐; 帧数从 animations.csv 读, 这里只给动作名。
ACTIONS = ['idle', 'move', 'attack', 'die']
# 帧时长 (首帧/后续), 循环, 是否有 hit; 命中帧统一取最后一帧。
ANIM = {
    'idle':   (2, 0.30, 0.30, True,  False),
    'move':   (4, 0.15, 0.15, True,  False),
    'attack': (3, 0.45, 0.225, False, True),
    'die':    (2, 0.20, 0.20, False, False),
}


# data/*.csv 是仓库内维护的数据表, 本脚本不再生成; 只按文件名把它们写进 manifest。
DATA_FILES = ('units.csv', 'skill_effects.csv', 'skills.csv', 'buffs.csv',
              'stars.csv', 'animations.csv', 'effects.csv')


def blob47_masks():
    """与 war_scene.cpp 的 blob47Masks() 同序 (256 掩码里合法的 47 个)。"""
    corners = [(1, 0, 2), (3, 2, 4), (5, 4, 6), (7, 6, 0)]
    out = []
    for m in range(256):
        ok = True
        for a, b, c in corners:
            if (m >> a & 1) and not ((m >> b & 1) and (m >> c & 1)):
                ok = False
                break
        if ok:
            out.append(m)
    return out


def rect(d, x, y, w, h, fill):
    d.rectangle([x, y, x + w - 1, y + h - 1], fill=fill)


def gen_terrain(path):
    img = Image.new('RGBA', (TERRAIN_COLS * TILE, 3 * TILE), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)

    # 行0: 草地变体, 同 SVG (16 色循环, 剩余同色)
    for c in range(TERRAIN_COLS):
        rect(d, c * TILE, 0, TILE, TILE, GRASS_COLORS[c % 4])

    # 行1: 道路 16 掩码 (Tileset id = ROAD_BASE + index; 反查每个 tile id 对应的掩码)
    for mid in range(16):
        tid = ROAD_BY_MASK[mid]
        x, y = (tid - ROAD_BASE) * TILE, TILE
        rect(d, x, y, TILE, TILE, '#a97950')
        if mid & 1:
            rect(d, x + 24, y, TILE - 48, 26, '#c99463')
        if mid & 2:
            rect(d, x + TILE - 26, y + 24, 26, TILE - 48, '#c99463')
        if mid & 4:
            rect(d, x + 24, y + TILE - 26, TILE - 48, 26, '#c99463')
        if mid & 8:
            rect(d, x, y + 24, 26, TILE - 48, '#c99463')
        rect(d, x + 24, y + 24, TILE - 48, TILE - 48, '#c99463')
    for c in range(16, TERRAIN_COLS):
        rect(d, c * TILE, TILE, TILE, TILE, '#a97950')

    # 行2: 海面 blob47 (与 kSeaByMask 同序)。沙边画在"陆地边"(该方向没有水)。
    masks = blob47_masks()
    for i, m in enumerate(masks):
        if i >= TERRAIN_COLS:
            break
        x, y = i * TILE, 2 * TILE
        rect(d, x, y, TILE, TILE, SEA_WATER_COLOR)
        if not (m & (1 << 0)):
            rect(d, x, y, TILE, SEA_BAND, SEA_SAND)
        if not (m & (1 << 4)):
            rect(d, x, y + TILE - SEA_BAND, TILE, SEA_BAND, SEA_SAND)
        if not (m & (1 << 6)):
            rect(d, x, y, SEA_BAND, TILE, SEA_SAND)
        if not (m & (1 << 2)):
            rect(d, x + TILE - SEA_BAND, y, SEA_BAND, TILE, SEA_SAND)
        n, e, s, w = [(m & (1 << b)) != 0 for b in (0, 2, 4, 6)]
        if n and w and not (m & (1 << 7)):
            rect(d, x, y, SEA_BAND, SEA_BAND, SEA_SAND)
        if n and e and not (m & (1 << 1)):
            rect(d, x + TILE - SEA_BAND, y, SEA_BAND, SEA_BAND, SEA_SAND)
        if s and e and not (m & (1 << 3)):
            rect(d, x + TILE - SEA_BAND, y + TILE - SEA_BAND, SEA_BAND, SEA_BAND, SEA_SAND)
        if s and w and not (m & (1 << 5)):
            rect(d, x, y + TILE - SEA_BAND, SEA_BAND, SEA_BAND, SEA_SAND)
    for c in range(len(masks), TERRAIN_COLS):
        rect(d, c * TILE, 2 * TILE, TILE, TILE, SEA_WATER_COLOR)
    img.save(path)


def unit_frame_img(weapon, team_color, action, frame):
    """画一帧人形 (224x256), 与 svg 几何一致 (PIL 版, 路径简化)。"""
    img = Image.new('RGBA', (UNIT_W, UNIT_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    moving = action == 'move'
    dying = action == 'die'
    bob = 6 if (moving and frame % 2) else 0
    leg = 18 if (moving and frame % 2) else -18
    # 攻击三帧: 0 前摇 / 1 抬起 / 2 命中(挥到位)。
    # hit 统一落在攻击 clip 的最后一帧, 伤害要和挥击同时可见。
    arm = (-55, -10, 50)[frame] if action == 'attack' and frame < 3 else 0

    # 阴影
    d.ellipse([112 - 52, 238 - 11 + bob, 112 + 52, 238 + 11 + bob], fill=(0, 0, 0, 0x55))
    # 身体 / 头 / 头发
    d.rounded_rectangle([92, 118 + bob, 132, 206 + bob], radius=12, fill=team_color)
    d.ellipse([84, 60 + bob, 140, 116 + bob], fill='#f2c48d')
    d.polygon([(84, 84 + bob), (112, 48 + bob), (140, 84 + bob), (132, 72 + bob), (92, 72 + bob)], fill='#374151')
    # 腿 (用线近似旋转矩形)
    d.line([(102, 198 + bob), (102 + leg * 0.6, 244 + bob)], fill='#374151', width=14)
    d.line([(122, 198 + bob), (122 - leg * 0.6, 244 + bob)], fill='#374151', width=14)

    import math
    ax, ay = 148, 150
    def rotate_point(px, py):
        a = math.radians(arm)
        dx, dy = px - ax, py - ay
        return (ax + dx * math.cos(a) - dy * math.sin(a),
                ay + dx * math.sin(a) + dy * math.cos(a))

    if weapon == 'bow':
        # 弓: 椭圆弧近似 (PIL arc)
        d.arc([156, 96 + bob, 196, 204 + bob], start=270, end=90, fill='#8b5a2b', width=8)
        # 命中帧放弦, 让"箭离弦"和 hit 事件对上。
        draw_x = 186 if (action == 'attack' and frame == 2) else 156
        d.line([(draw_x, 96 + bob), (draw_x, 204 + bob)], fill='#e5e7eb', width=2)
    elif weapon == 'staff':
        p1 = rotate_point(146, 70 + bob); p2 = rotate_point(151, 190 + bob)
        d.line([p1, p2], fill='#8b5a2b', width=5)
        c = rotate_point(148, 64 + bob)
        d.ellipse([c[0] - 12, c[1] - 12, c[0] + 12, c[1] + 12], fill='#67e8f9')
    elif weapon == 'cross':
        p1 = rotate_point(146, 80 + bob); p2 = rotate_point(151, 172 + bob)
        d.line([p1, p2], fill='#facc15', width=5)
        p3 = rotate_point(128, 112 + bob); p4 = rotate_point(164, 112 + bob)
        d.line([p3, p4], fill='#facc15', width=5)
    elif weapon == 'lance':
        p1 = rotate_point(144, 80 + bob); p2 = rotate_point(152, 192 + bob)
        d.line([p1, p2], fill='#d1d5db', width=8)
        d.ellipse([78 - 25, 158 + bob - 32, 78 + 25, 158 + bob + 32],
                  fill=team_color, outline='#e5e7eb', width=4)
    else:  # sword
        p1 = rotate_point(145, 98 + bob); p2 = rotate_point(152, 176 + bob)
        d.line([p1, p2], fill='#d1d5db', width=7)
        d.line([rotate_point(136, 172 + bob), rotate_point(160, 180 + bob)],
               fill='#6b7280', width=8)
    return img


def gen_unit_sheets(out_dir, units):
    # 资源按用途分组: data/ terrain/ castles/ units/。manifest 的 file 必须带
    # war_assets/ 前缀: JZGameResourceManager::readFile 在 baseDir(exe目录) 下解析。
    for sub in ('terrain', 'castles', 'units'):
        os.makedirs(os.path.join(out_dir, sub), exist_ok=True)
    manifest = {
        'data': dict((name[:-4], {'file': 'war_assets/data/' + name})
                     for name in DATA_FILES),
        'textures': {'terrain': {'file': 'war_assets/terrain/terrain.png'},
                     'gold_mine': {'file': 'war_assets/terrain/gold_mine.png'},
                     'castle_blue': {'file': 'war_assets/castles/castle_blue.png'}},
        'clips': {},
        'actionSets': {},
    }
    # 城堡 (阵营染色: 蓝红各一份)
    castle = Image.new('RGBA', (128, 128), (0, 0, 0, 0))
    dc = ImageDraw.Draw(castle)
    rect(dc, 18, 48, 92, 70, '#6b7280')
    rect(dc, 30, 26, 68, 38, '#9ca3af')
    rect(dc, 22, 18, 16, 22, '#9ca3af')
    rect(dc, 90, 18, 16, 22, '#9ca3af')
    rect(dc, 54, 82, 20, 36, '#374151')
    rect(dc, 62, 8, 4, 30, '#374151')
    castle.save(os.path.join(out_dir, 'castles', 'castle_blue.png'))
    # 红城堡: 把旗子部分 (var(--team)) 换成红色 —— 简化: 另画一份
    castle_red = castle.copy()
    dr = ImageDraw.Draw(castle_red)
    dr.polygon([(64, 10), (98, 18), (64, 27)], fill='#ff6e6e')
    dr.polygon([(24, 26), (64, 6), (104, 26)], fill='#ff6e6e')
    castle_red.save(os.path.join(out_dir, 'castles', 'castle_red.png'))
    manifest['textures']['castle_red'] = {'file': 'war_assets/castles/castle_red.png'}

    # 金矿
    mine = Image.new('RGBA', (64, 64), (0, 0, 0, 0))
    dm = ImageDraw.Draw(mine)
    dm.ellipse([8, 47, 56, 61], fill=(0, 0, 0, 0x55))
    dm.polygon([(8, 48), (18, 20), (34, 12), (52, 24), (58, 48)], fill='#8d6e4a')
    dm.ellipse([21, 25, 39, 43], fill='#facc15')
    dm.ellipse([39, 36, 51, 48], fill='#fde047')
    mine.save(os.path.join(out_dir, 'terrain', 'gold_mine.png'))

    for u in units:
        key = u['kind'].lower()
        weapon = u.get('weapon', 'sword')
        icon_color = TEAM_COLORS['blue']
        # 图标
        icon = Image.new('RGBA', (64, 64), (0, 0, 0, 0))
        di = ImageDraw.Draw(icon)
        di.ellipse([3, 3, 61, 61], fill='#111827')
        di.ellipse([22, 13, 42, 33], fill='#f2c48d')
        di.polygon([(14, 54), (32, 30), (50, 54)], fill=icon_color)
        if weapon == 'bow':
            di.arc([46, 14, 58, 50], start=270, end=90, fill='#d1d5db', width=4)
        elif weapon == 'lance':
            di.line([(44, 12), (48, 52)], fill='#d1d5db', width=4)
        elif weapon == 'staff':
            di.line([(46, 14), (50, 46)], fill='#8b5a2b', width=4)
            di.ellipse([41, 5, 55, 19], fill='#67e8f9')
        elif weapon == 'cross':
            di.line([(46, 12), (50, 44)], fill='#facc15', width=4)
            di.line([(38, 24), (58, 28)], fill='#facc15', width=4)
        else:
            di.line([(45, 14), (49, 46)], fill='#d1d5db', width=4)
        icon.save(os.path.join(out_dir, 'units', 'unit_' + key + '.png'))
        manifest['textures']['unit_' + key] = {'file': 'war_assets/units/unit_' + key + '.png'}

        for team_key, team_color in TEAM_COLORS.items():
            set_name = key + '_' + team_key
            actions = {}
            for action in ACTIONS:
                frames, first_dur, dur, loop, hit = ANIM[action]
                sheet = Image.new('RGBA', (UNIT_W * frames, UNIT_H), (0, 0, 0, 0))
                for f in range(frames):
                    frame = unit_frame_img(weapon, team_color, action, f)
                    sheet.paste(frame, (f * UNIT_W, 0))
                tex_key = set_name + '_' + action
                file_name = tex_key + '.png'
                sheet.save(os.path.join(out_dir, 'units', file_name))
                manifest['textures'][tex_key] = {'file': 'war_assets/units/' + file_name}
                # grid 分支只能均分时长: 取平均值, 保证动作总时长与
                # animations.csv 的 firstDuration + (frames-1)*duration 一致
                # (attack = 0.45 + 2*0.225 = 0.9s, 与攻击冷却一致)。
                seconds = (first_dur + (frames - 1) * dur) / frames
                manifest['clips'][tex_key] = {
                    'texture': tex_key,
                    'grid': [UNIT_W, UNIT_H, frames, seconds],
                    'loop': loop,
                }
                act = {'clip': tex_key, 'loop': loop}
                # hit 只配"有没有", 命中帧统一取最后一帧。
                if hit:
                    act['events'] = {str(frames - 1): 'hit'}
                actions[action] = act
            manifest['actionSets'][set_name] = actions
    return manifest


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('-o', '--out', default=DEFAULT_OUT)
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)

    # 按 units.csv 的 weapon 字段生成占位图片 (数据表由仓库维护)
    units_path = os.path.join(args.out, 'data', 'units.csv')
    units = []
    if os.path.exists(units_path):
        import csv
        with open(units_path, newline='', encoding='utf-8') as f:
            for row in csv.DictReader((l for l in f if not l.startswith('#'))):
                units.append({'kind': row['kind'], 'weapon': row.get('weapon', 'sword')})
    if not units:
        units = [{'kind': k, 'weapon': w} for k, w in
                 [('Sword', 'sword'), ('Archer', 'bow'), ('Knight', 'lance'),
                  ('Mage', 'staff'), ('Priest', 'cross')]]

    os.makedirs(os.path.join(args.out, 'terrain'), exist_ok=True)
    gen_terrain(os.path.join(args.out, 'terrain', 'terrain.png'))
    manifest = gen_unit_sheets(args.out, units)
    with open(os.path.join(args.out, 'manifest.json'), 'w', encoding='utf-8') as f:
        json.dump(manifest, f, indent=2, ensure_ascii=False)
    print('generated %d textures, %d clips, %d action sets in %s' % (
        len(manifest['textures']), len(manifest['clips']),
        len(manifest['actionSets']), args.out))


if __name__ == '__main__':
    main()
