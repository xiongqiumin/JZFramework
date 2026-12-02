"""生成 war 场景的全部资源: data/*.csv 玩法表 + 占位图片 + manifest.json。

数据表 (7 张 CSV) 的权威定义在本文件的 DATA_TABLES, 不单独入库。
改参数: 改 DATA_TABLES 后跑本脚本; 已存在的 CSV 默认不覆盖, --force-data 强制覆盖。
图片是占位素材 (无 Heroes3 数据时用), 与 export_assets.py (真 H3 素材) 二选一:
两者都写 war_assets/manifest.json。

用法:
    python gen_placeholder_assets.py [-o 输出目录] [--force-data]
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
# 帧时长 (首帧/后续), attack 的 hit 帧下标。与 animations.csv 保持一致。
ANIM = {
    'idle':   (2, 0.30, 0.30, True,  -1),
    'move':   (4, 0.15, 0.15, True,  -1),
    'attack': (3, 0.45, 0.225, False, 1),
    'die':    (2, 0.20, 0.20, False, -1),
}


# 玩法数据表 (data/*.csv) 的权威定义在下面, 不单独入库。改参数请改这里,
# 再跑本脚本重新生成; 已存在的 CSV 默认不覆盖 (保护本地调参), --force-data 才覆盖。
DATA_TABLES = {
'units.csv': """# 兵种基础表. 字段: kind,name,icon,cost,hp,damage,range,speed,weapon,gem,skills
# weapon: sword/bow/lance/staff/cross —— 决定外形与图标
# gem: 颜色标记 (var(--team) 仍决定阵营色)
# skills: 基础技能 ID 列表, 分号分隔, 引用 skills.csv —— 一个兵种挂多个拼成组合
#   顺序有意义: 修饰类(crit_mod)排在伤害类(base_melee/base_arrow)前面才生效
kind,name,icon,cost,hp,damage,range,speed,weapon,gem,skills
Sword,Sword,unit_sword,30,120,16,36,58,sword,silver,crit_mod;base_melee
Archer,Archer,unit_archer,45,80,12,217,48,bow,brown,crit_mod;base_arrow
Knight,Knight,unit_knight,70,180,22,44,74,lance,silver,charge_mod;base_melee;splash_mod
Mage,Mage,unit_mage,85,70,18,180,44,staff,cyan,base_melee;splash_mod;burn_mod
Priest,Priest,unit_priest,60,90,6,150,50,cross,gold,heal_mod;regen_mod
""",
'skill_effects.csv': """# 可复用效果表. 字段: id,type,p1,p2,p3,s1
#   rollMul         p1=触发概率 p2=伤害倍数            —— 暴击
#   dealDamage      p1>0 时用 p1 覆盖 ctx.value; 否则用 ctx.value
#   areaDamage      p1=半径 p2=伤害倍数                —— AOE 溅射
#   heal            p1=治疗量                          —— 单体治疗 / HoT 每跳
#   areaHeal        p1=半径 p2=每跳治疗量              —— 群体治疗
#   applyBuff       s1=buff id                         —— 挂 Buff
#   spawnProjectile p1=箭数 p2=散布(度) p3=伤害比例    —— 连射
#   vfx             s1=effects.csv 的 key              —— 粒子表现
id,type,p1,p2,p3,s1
crit_roll,rollMul,0.20,2.0,,
deal_damage,dealDamage,,,,
dot_burn,dealDamage,6,,,
hot_regen,heal,8,,,
aoe_splash,areaDamage,80,0.8,,
heal_pulse,areaHeal,120,18,,
charge_buff,applyBuff,,,,charge
burn_buff,applyBuff,,,,burn
regen_buff,applyBuff,,,,regen
multi_arrow,spawnProjectile,2,14,1.0,
vfx_critical,vfx,,,,critical
vfx_multishot,vfx,,,,multishot
vfx_aoe,vfx,,,,aoe
vfx_heal,vfx,,,,heal
""",
'skills.csv': """# 基础技能库. 字段: id,trigger,interval,effects
# 每个基础技能只负责一件事; 兵种在 units.csv 里挂多个, 拼成自己的组合。
# 同一触发器的技能共享 ctx.value —— 修饰类(暴击)排在伤害类前面才能生效。
#   trigger: onAttack / onHit / onTick
#   interval: onTick 专用间隔(秒)
#   effects: 效果 ID 列表, 分号分隔, 引用 skill_effects.csv
id,trigger,interval,effects

# --- 伤害类 (消费 ctx.value) ---
base_melee,onHit,0,deal_damage
base_arrow,onHit,0,multi_arrow;vfx_multishot

# --- 修饰类 (改 ctx.value, 要排在伤害类前面) ---
crit_mod,onHit,0,crit_roll;vfx_critical
splash_mod,onHit,0,aoe_splash;vfx_aoe

# --- 其它触发时机 ---
charge_mod,onAttack,0,charge_buff
heal_mod,onTick,1.5,heal_pulse;vfx_heal
burn_mod,onHit,0,burn_buff;vfx_aoe
regen_mod,onAttack,0,regen_buff;vfx_heal
""",
'buffs.csv': """# Buff 定义表. 字段: id,duration,damageAdd,damageMul,speedAdd,speedMul,consumeOnHit,tickInterval,onApply,onTick,vfx
#   duration      持续时间(秒)
#   damageAdd / speedAdd   属性加减 (flat, 先算)
#   damageMul / speedMul   属性倍率 (后算) —— 最终值 = (基础 + 加减) * 倍率
#   consumeOnHit  命中后立刻移除 (1/0) —— 冲锋的一次性增伤
#   tickInterval  周期触发间隔(秒), 0 = 不周期触发
#   onApply / onTick  效果 ID 列表(分号分隔), 引用 skill_effects.csv —— DOT/HoT 放 onTick
#   vfx           挂上时播放的特效 key (可空)
id,duration,damageAdd,damageMul,speedAdd,speedMul,consumeOnHit,tickInterval,onApply,onTick,vfx
charge,0.6,0,1.8,0,1.4,1,0,,,charge
burn,3.0,0,1,0,1,0,0.5,,dot_burn,critical
regen,6.0,0,1,0,1,0,1.0,,hot_regen,heal
""",
'stars.csv': """# 升星表. 字段: star,xpRequired,hpBonus,damageBonus
# star=1/2/3 星, xpRequired 为累计经验阈值, 后两列为该星属性加成比例。
star,xpRequired,hpBonus,damageBonus
1,40,0.20,0.15
2,100,0.40,0.30
3,180,0.60,0.45
""",
'animations.csv': """# 动画表 (表现层): 帧数/首帧时长/后续帧时长/循环/hit帧下标。
# hit 帧 -1 = 该动作无命中事件。与技能规则表 skills.csv 分离。
action,frames,firstDuration,duration,loop,hitFrame
idle,2,0.30,0.30,1,-1
move,4,0.15,0.15,1,-1
attack,3,0.45,0.225,0,1
die,2,0.20,0.20,0,-1
""",
'effects.csv': """# 特效表 (表现层): 技能触发时生成的粒子外观, 与技能规则表分离。
# key 由技能效果引用: critical/multishot/charge/aoe/heal, 另有 starup。
# frame 对应 particle_art.h 的帧名: white/yellow/orange/red/cyan/magenta/green/gray
key,frame,count,size,gravity
critical,orange,6,4,-20
multishot,gray,3,3,20
charge,yellow,8,5,-15
aoe,cyan,14,6,-20
heal,green,6,4,-20
starup,yellow,10,5,-30
""",
}

DATA_FILES = list(DATA_TABLES.keys())


def gen_data_tables(out_dir, force=False):
    """生成 data/*.csv。默认不覆盖已存在文件, 保护本地调参。"""
    data_dir = os.path.join(out_dir, 'data')
    os.makedirs(data_dir, exist_ok=True)
    written = 0
    for name, text in DATA_TABLES.items():
        path = os.path.join(data_dir, name)
        if os.path.exists(path) and not force:
            continue
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(text)
        written += 1
    return written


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
    arm = -50 if (action == 'attack' and frame == 0) else (5 if (action == 'attack' and frame == 1) else (45 if action == 'attack' else 0))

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
        d.line([(156, 96 + bob), (156, 204 + bob)], fill='#e5e7eb', width=2)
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
                manifest['clips'][tex_key] = {
                    'texture': tex_key,
                    'grid': [UNIT_W, UNIT_H, frames, dur],
                    'loop': loop,
                }
                # 注: manifest 的 grid 分支按均分时长, frames 逐帧数组只对 atlas 生效
                # (见 JZGameResourceManager::clip), 所以这里用 grid 的均匀 duration。
                # attack 首帧 0.45 / 后续 0.225 的差异由动作 speed 无法精确表达, 接受均分。
                act = {'clip': tex_key, 'loop': loop}
                if hit >= 0:
                    act['events'] = {str(hit): 'hit'}
                actions[action] = act
            manifest['actionSets'][set_name] = actions
    return manifest


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('-o', '--out', default=DEFAULT_OUT)
    ap.add_argument('--force-data', action='store_true',
                    help='overwrite existing data/*.csv (default: keep local edits)')
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)

    # 先生成数据表, 再按 units.csv 的 weapon 字段生成图片
    written = gen_data_tables(args.out, args.force_data)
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
    print('generated %d data tables, %d textures, %d clips, %d action sets in %s' % (
        written, len(manifest['textures']), len(manifest['clips']),
        len(manifest['actionSets']), args.out))


if __name__ == '__main__':
    main()
