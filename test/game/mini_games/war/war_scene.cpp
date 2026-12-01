#include "war_scene.h"

#include "JZTileAutoTiler.h"
#include "rect_map_gen.h"
#include "terrain_tiles.h"

#include "JZApplication.h"
#include "JZBrush.h"
#include "JZColor.h"
#include "JZFont.h"
#include "JZGameResourceManager.h"
#include "JZImage.h"
#include "JZKeyEvent.h"
#include "JZMouseEvent.h"
#include "JZPainter.h"
#include "JZPainterPath.h"
#include "JZPen.h"
#include "JZSceneMouseEvent.h"
#include "JZSvg.h"
#include "../particle_art.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
const int kTile = 64;          // H3 原砖 32x32, 放大 2 倍
const int kCols = 40;
const int kRows = 26;
// 语义: 0 草 / 1 路 / 2 海; 图集布局与掩码表全部来自 terrain_tiles.h (导出脚本生成)
const int kSemGrass = rectmap::Grass;
const int kSemRoad = rectmap::Road;
const int kSemSea = rectmap::River;
const int kRectNeighbors[8][2] = {
    {1, 0}, {1, -1}, {0, -1}, {-1, -1},
    {-1, 0}, {-1, 1}, {0, 1}, {1, 1}
};
const int kCastleHp = 300;
const int kMaxUnits = 20;
const double kAggro = 5.0 * kTile;     // 警戒半径 (世界像素)
const double kBaseIncome = 4.0;       // 城堡基础收入 /秒
const double kMineIncome = 2.5;       // 每座金矿 /秒
const double kStartGold = 150.0;
const double kRedSpawnInterval = 2.2;

const int kCostSword = 30;
const int kCostArcher = 45;
const int kCostKnight = 70;

// ---- 电脑方 AI 参数 (行为树只在初始化时搭一次, 这里都是"调参") ----
const double kAiInterval = 0.25;      // 决策间隔 (秒)
const double kAiRetreatHp = 0.35;     // 血量比例低于此值开始撤退
const double kAiRearmHp = 0.75;       // 回到这个比例才算养好, 才重新出战
const double kAiMineRange = 12.0;     // 抢矿搜索半径 (格)
const int kAiPushUnits = 4;           // 存活单位到这么多才主动攻城

// 城堡范围内回血 (双方通用); 判定半径直接复用 nearCastle
const double kHealRate = 9.0;         // 每秒回多少血 (剑士 120 血约 13s 满)

// 箭矢: 出弦后按二次贝塞尔弧线飞; 目标在 kArrowHomingRange 内才持续修正瞄准点,
// 离开范围就冻结 p2, 沿当前轨迹飞完; 落点不在目标判定内不结算伤害。
const double kArrowSpeed = 300.0;          // 世界像素/秒
const double kArrowArcHeight = 42.0;        // 弧线最高抬升 (屏幕 y 向上)
const double kArrowHomingRange = kTile * 3.6;
const double kArrowHomingRate = 5.0;        // 每秒向目标修正的比例
const double kArrowHitRadius = 22.0;
const double kArrowMinDuration = 0.25;

// 单位移动: 寻路用 64px 大格, 实际占位只查 12px 小圆; 连续受阻超过阈值就重跑局部规划。
const double kStuckDetourTime = 0.10;
// 分轴滑动里"这个轴到底动没动"的判定阈值 (见 moveTo)
const double kMoveEps = 1e-9;

// ---- 局部寻路 ----
// 算法本体与参数在 test/game/unit_local_path.cpp / unit_local_path.h:
// 细网格 (格子 = 一个身位) + 两遍 A* (偏左/偏右) 加权随机。测试台与这里共用同一份。
// 下面两个只管"什么时候跑":
const double kLocalRepathTime = 0.12;          // 微路径复算间隔 (秒)
const double kLocalNearRadius = kTile * 3.0;   // 附近没单位就不跑局部规划
const double kLocalWaitTime = 0.12;            // 被彻底围住时原地等这么久再重算
// 用共享实现的默认参数 (和 test_game_path_cross 完全一致)
const UnitLocalPath::Params kLocalParams;

double dist2(double ax, double ay, double bx, double by)
{
    const double dx = bx - ax, dy = by - ay;
    return dx * dx + dy * dy;
}

JZColor teamColor(WarScene::Team team)
{
    return team == WarScene::Team::Blue
        ? JZColor(90, 170, 255) : JZColor(255, 110, 110);
}

const char* teamName(WarScene::Team team)
{
    return team == WarScene::Team::Blue ? "BLUE" : "RED";
}

const char* unitName(WarScene::UnitKind kind)
{
    switch (kind) {
    case WarScene::UnitKind::Sword:  return "Sword";
    case WarScene::UnitKind::Archer: return "Archer";
    default:                         return "Knight";
    }
}

const char* unitResName(WarScene::UnitKind kind)
{
    switch (kind) {
    case WarScene::UnitKind::Sword:  return "sword";
    case WarScene::UnitKind::Archer: return "archer";
    default:                         return "knight";
    }
}

const char* orderName(WarScene::Order order)
{
    switch (order) {
    case WarScene::Order::Move:         return "Move";
    case WarScene::Order::AttackUnit:   return "Attack";
    case WarScene::Order::AttackCastle: return "Siege";
    default:                            return "Guard";
    }
}

int unitCost(WarScene::UnitKind kind)
{
    switch (kind) {
    case WarScene::UnitKind::Sword:  return kCostSword;
    case WarScene::UnitKind::Archer: return kCostArcher;
    default:                         return kCostKnight;
    }
}

double unitHp(WarScene::UnitKind kind)
{
    switch (kind) {
    case WarScene::UnitKind::Sword:  return 120;
    case WarScene::UnitKind::Archer: return 80;
    default:                         return 180;
    }
}

double unitDamage(WarScene::UnitKind kind)
{
    switch (kind) {
    case WarScene::UnitKind::Sword:  return 16;
    case WarScene::UnitKind::Archer: return 12;
    default:                         return 22;
    }
}

// 攻击距离: 近战就是"贴上就打", 别用 1.5 格那种隔空射程 —— 隔着 96px 互砍
// 看起来像"根本没打人"。远程才需要真射程。
double unitRange(WarScene::UnitKind kind)
{
    switch (kind) {
    case WarScene::UnitKind::Sword:  return 36.0;            // 2*r + 12, 贴脸
    case WarScene::UnitKind::Archer: return kTile * 3.4;     // 217px, 真远程
    default:                         return 44.0;            // 2*r + 20
    }
}

double unitSpeed(WarScene::UnitKind kind)
{
    switch (kind) {
    case WarScene::UnitKind::Sword:  return 58;
    case WarScene::UnitKind::Archer: return 48;
    default:                         return 74;
    }
}

int unitIndex(WarScene::UnitKind kind)
{
    return (int)kind < 0 || (int)kind >= 3 ? 0 : (int)kind;
}

// ---- 无外部素材时的 SVG 占位美术 ----
// 颜色不写死在 SVG 里, 统一用 var(--team); 同一份图形传蓝/红两种颜色得到两套素材。
JZPixmap renderSvg(const std::string& svg, int w, int h,
                   const JZColor* team = nullptr)
{
    JZSvg s;
    if (!s.loadData(svg.data(), (int)svg.size()))
        return JZPixmap();
    if (team)
        s.setColorOverride("team", *team);
    return s.toPixmap(w, h);
}

// 47 个合法八邻掩码, 与 export_assets.py 的 BLOB_MASKS 同序; tile id = kSeaBase + 下标。
std::vector<int> blob47Masks()
{
    static const int kCorners[4][3] = {
        {1, 0, 2}, {3, 2, 4}, {5, 4, 6}, {7, 6, 0}
    };
    std::vector<int> out;
    for (int m = 0; m < 256; ++m) {
        bool ok = true;
        for (const auto& c : kCorners) {
            if ((m >> c[0] & 1) && !((m >> c[1] & 1) && (m >> c[2] & 1))) {
                ok = false;
                break;
            }
        }
        if (ok) out.push_back(m);
    }
    return out;
}

JZPixmap svgTerrain()
{
    const int cols = warterrain::kCols;
    const int tile = warterrain::kTileSize;
    const int W = cols * tile, H = 3 * tile;
    std::string svg = "<svg xmlns='http://www.w3.org/2000/svg' width='";
    svg += std::to_string(W) + "' height='" + std::to_string(H) + "' viewBox='0 0 ";
    svg += std::to_string(W) + " " + std::to_string(H) + "'>";

    char buf[192];
    auto rect = [&](int x, int y, int w, int h, const char* fill) {
        std::snprintf(buf, sizeof(buf),
                      "<rect x='%d' y='%d' width='%d' height='%d' fill='%s'/>",
                      x, y, w, h, fill);
        svg += buf;
    };
    static const char* kGrass[] = {"#4f8f3a", "#568f3f", "#47863a", "#5c9842"};
    // 行0: 草地变体 (剩余列填同色, 图集尺寸必须与 terrain_tiles.h 一致)
    for (int c = 0; c < cols; ++c)
        rect(c * tile, 0, tile, tile, kGrass[c % 4]);

    // 行1: 4 邻道路, 用 kRoadByMask 反查每个 tile 对应的邻接掩码。
    for (int id = warterrain::kRoadBase; id < warterrain::kRoadBase + 16; ++id) {
        int mask = -1;
        for (int m = 0; m < 16; ++m)
            if (warterrain::kRoadByMask[m] == id) { mask = m; break; }
        const int x = (id - warterrain::kRoadBase) * tile, y = tile;
        rect(x, y, tile, tile, "#a97950");
        if (mask < 0) continue;
        if (mask & 1) rect(x + 24, y, tile - 48, 26, "#c99463");
        if (mask & 2) rect(x + tile - 26, y + 24, 26, tile - 48, "#c99463");
        if (mask & 4) rect(x + 24, y + tile - 26, tile - 48, 26, "#c99463");
        if (mask & 8) rect(x, y + 24, 26, tile - 48, "#c99463");
        rect(x + 24, y + 24, tile - 48, tile - 48, "#c99463");
    }
    for (int c = 16; c < cols; ++c)
        rect(c * tile, tile, tile, tile, "#a97950");

    // 行2: 海面跟草地/道路一样走 autotile: 47 个掩码各生成一张砖。
    // 沙边只画在"陆地边"上, 整条边铺满 (不再按相邻边收口), 这样跨 tile 连续;
    // W 是 bit6(64), 不是 bit3。相邻砖的沙条在边界上首尾相接。
    const std::vector<int> seaMasks = blob47Masks();
    const int band = 6;
    for (size_t i = 0; i < seaMasks.size() && i < (size_t)cols; ++i) {
        const int mask = seaMasks[i];
        const int x = (int)i * tile, y = 2 * tile;
        rect(x, y, tile, tile, "#244878");
        if (!(mask & (1 << 0))) rect(x, y, tile, band, "#c6b078");
        if (!(mask & (1 << 4))) rect(x, y + tile - band, tile, band, "#c6b078");
        if (!(mask & (1 << 6))) rect(x, y, band, tile, "#c6b078");
        if (!(mask & (1 << 2))) rect(x + tile - band, y, band, tile, "#c6b078");
        // 内角: 相邻两条边都是水, 但斜对角是草, 补一个小沙块。
        const bool nSea = (mask & (1 << 0)) != 0;
        const bool eSea = (mask & (1 << 2)) != 0;
        const bool sSea = (mask & (1 << 4)) != 0;
        const bool wSea = (mask & (1 << 6)) != 0;
        if (nSea && wSea && !(mask & (1 << 7)))
            rect(x, y, band, band, "#c6b078");
        if (nSea && eSea && !(mask & (1 << 1)))
            rect(x + tile - band, y, band, band, "#c6b078");
        if (sSea && eSea && !(mask & (1 << 3)))
            rect(x + tile - band, y + tile - band, band, band, "#c6b078");
        if (sSea && wSea && !(mask & (1 << 5)))
            rect(x, y + tile - band, band, band, "#c6b078");
    }
    for (size_t c = seaMasks.size(); c < (size_t)cols; ++c)
        rect((int)c * tile, 2 * tile, tile, tile, "#244878");
    svg += "</svg>";
    return renderSvg(svg, W, H);
}

// 单帧人形 (224x256, 与 H3 素材同尺寸, 显示大小不用改)。
std::string unitBodySvg(WarScene::UnitKind kind, const std::string& action, int frame)
{
    const bool moving = action == "move";
    const bool dying = action == "die";
    const int bob = moving ? (frame % 2 ? 6 : 0) : 0;
    const int leg = moving ? (frame % 2 ? 18 : -18) : 0;
    const int arm = action == "attack" ? (frame == 0 ? -50 : (frame == 1 ? 5 : 45)) : 0;
    std::string s = "<g transform='translate(0," + std::to_string(bob) + ")'>";
    if (dying) s += "<g transform='rotate(78 112 220)'>";
    s += "<ellipse cx='112' cy='238' rx='52' ry='11' fill='#00000055'/>";
    s += "<rect x='92' y='118' width='40' height='88' rx='12' fill='var(--team)'/>";
    s += "<circle cx='112' cy='88' r='28' fill='#f2c48d'/>";
    s += "<path d='M84 84 Q112 48 140 84 L132 72 Q112 54 92 72 Z' fill='#374151'/>";
    s += "<rect x='94' y='198' width='16' height='46' fill='#374151' transform='rotate("
        + std::to_string(leg) + " 102 198)'/>";
    s += "<rect x='114' y='198' width='16' height='46' fill='#374151' transform='rotate("
        + std::to_string(-leg) + " 122 198)'/>";
    if (kind == WarScene::UnitKind::Archer) {
        s += "<path d='M156 96 Q196 150 156 204' fill='none' stroke='#8b5a2b' stroke-width='8'/>";
        s += "<path d='M156 96 L156 204' stroke='#e5e7eb' stroke-width='2'/>";
    } else {
        s += "<g transform='rotate(" + std::to_string(arm) + " 148 150)'>";
        if (kind == WarScene::UnitKind::Knight)
            s += "<rect x='144' y='80' width='8' height='112' fill='#d1d5db'/>";
        else
            s += "<rect x='145' y='98' width='7' height='78' fill='#d1d5db'/>";
        s += "<rect x='136' y='172' width='24' height='8' fill='#6b7280'/></g>";
    }
    if (kind == WarScene::UnitKind::Knight)
        s += "<ellipse cx='78' cy='158' rx='25' ry='32' fill='var(--team)' stroke='#e5e7eb' stroke-width='4'/>";
    if (dying) s += "</g>";
    s += "</g>";
    return s;
}

std::string unitSheetSvg(WarScene::UnitKind kind, const std::string& action, int n)
{
    const int W = 224 * n;
    std::string s = "<svg xmlns='http://www.w3.org/2000/svg' width='" + std::to_string(W)
        + "' height='256' viewBox='0 0 " + std::to_string(W) + " 256'>";
    for (int i = 0; i < n; ++i) {
        s += "<g transform='translate(" + std::to_string(i * 224) + ",0)'>";
        s += unitBodySvg(kind, action, i);
        s += "</g>";
    }
    s += "</svg>";
    return s;
}

std::shared_ptr<const JZSpriteActionSet> svgActions(WarScene::UnitKind kind,
                                                     const JZColor& color)
{
    struct Spec {
        const char* action;
        int frames;
        bool loop;
        double firstDuration;
        double duration;
    };
    static const Spec specs[] = {
        {"idle", 2, true, 0.30, 0.30},
        {"move", 4, true, 0.15, 0.15},
        {"attack", 3, false, 0.45, 0.225},
        {"die", 2, false, 0.20, 0.20}
    };
    auto set = std::make_shared<JZSpriteActionSet>();
    for (const Spec& spec : specs) {
        JZSvg svg;
        const std::string sheet = unitSheetSvg(kind, spec.action, spec.frames);
        if (!svg.loadData(sheet.data(), (int)sheet.size()))
            continue;
        svg.setColorOverride("team", color);
        JZPixmap tex = svg.toPixmap(224 * spec.frames, 256);
        if (tex.isNull()) continue;
        JZAnimClip clip = JZAnimClip::fromGrid(tex, 224, 256, spec.frames, spec.duration,
                                               spec.loop);
        for (int i = 0; i < (int)clip.frames.size(); ++i)
            clip.frames[i].duration = (i == 0 ? spec.firstDuration : spec.duration);
        JZSpriteAction act;
        act.name = spec.action;
        act.clip = std::make_shared<JZAnimClip>(clip);
        act.loop = spec.loop;
        if (std::string(spec.action) == "attack" && spec.frames > 1)
            act.events[1] = "hit";   // 与真素材口径一致: 第一帧出弦/命中
        set->add(act);
    }
    return set;
}

JZPixmap svgCastle(const JZColor& color)
{
    static const char* kSvg =
        "<svg xmlns='http://www.w3.org/2000/svg' width='128' height='128' viewBox='0 0 128 128'>"
        "<rect x='18' y='48' width='92' height='70' fill='#6b7280'/>"
        "<rect x='30' y='26' width='68' height='38' fill='#9ca3af'/>"
        "<rect x='22' y='18' width='16' height='22' fill='#9ca3af'/>"
        "<rect x='90' y='18' width='16' height='22' fill='#9ca3af'/>"
        "<rect x='54' y='82' width='20' height='36' fill='#374151'/>"
        "<rect x='62' y='8' width='4' height='30' fill='#374151'/>"
        "<path d='M64 10 L98 18 L64 27 Z' fill='var(--team)'/>"
        "<path d='M24 26 L64 6 L104 26 Z' fill='var(--team)'/>"
        "</svg>";
    return renderSvg(kSvg, 128, 128, &color);
}

JZPixmap svgIcon(WarScene::UnitKind kind, const JZColor& color)
{
    std::string s =
        "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='64' viewBox='0 0 64 64'>"
        "<circle cx='32' cy='32' r='29' fill='#111827'/>"
        "<circle cx='32' cy='23' r='10' fill='#f2c48d'/>"
        "<path d='M14 54 Q32 30 50 54 Z' fill='var(--team)'/>";
    if (kind == WarScene::UnitKind::Archer)
        s += "<path d='M46 14 Q58 32 46 50' fill='none' stroke='#d1d5db' stroke-width='4'/>";
    else if (kind == WarScene::UnitKind::Knight)
        s += "<rect x='44' y='12' width='4' height='40' fill='#d1d5db'/>";
    else
        s += "<rect x='45' y='14' width='4' height='32' fill='#d1d5db'/>";
    s += "</svg>";
    return renderSvg(s, 64, 64, &color);
}

JZPixmap svgMine()
{
    static const char* kSvg =
        "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='64' viewBox='0 0 64 64'>"
        "<ellipse cx='32' cy='54' rx='24' ry='7' fill='#00000055'/>"
        "<path d='M8 48 L18 20 L34 12 L52 24 L58 48 Z' fill='#8d6e4a'/>"
        "<circle cx='30' cy='34' r='9' fill='#facc15'/>"
        "<circle cx='45' cy='42' r='6' fill='#fde047'/>"
        "</svg>";
    return renderSvg(kSvg, 64, 64);
}
}

WarScene::WarScene()
{
    loadResources();             // 一次性: 素材/图集不随进出页面重来
}

void WarScene::onShow()
{
    // 每次进入都开一局: 随机地图 + 清空单位。循环由框架自动启动, 这里只管状态。
    setFocus();
    resetBattle();               // 内建 buildMap(): 每局重新随机地图
    camera().setWorldBounds(mapExtent());
    camera().setZoom(1.0);
}

JZBody WarScene::mapExtent() const
{
    return JZBody(0, 0, kCols * kTile, kRows * kTile);
}

bool WarScene::inMap(int c, int r) const
{
    return c >= 0 && r >= 0 && c < kCols && r < kRows;
}

std::vector<WarScene::Cell> WarScene::footprint(int anchorC, int anchorR) const
{
    static const int kShape[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    std::vector<Cell> out;
    for (const auto& d : kShape) {
        const int c = anchorC + d[0];
        const int r = anchorR + d[1];
        if (inMap(c, r))
            out.emplace_back(c, r);
    }
    return out;
}

void WarScene::buildMap()
{
    const rectmap::Result gen = rectmap::generate(kCols, kRows, rectmap::randomSeed());
    m_seed = gen.seed;
    m_rngState = m_seed ? m_seed : 1u;   // 同一张地图 -> 同一串局部让路选择 (可复现)
    m_bridgeRows = gen.bridgeRows;
    m_riverCenter = gen.riverCenter;
    m_riverWidth = gen.riverWidth;
    m_blueGuards = gen.blueGuards;
    m_redGuards = gen.redGuards;

    // 语义层: 玩法碰撞只看这张图; 三张渲染层由自动选砖器从语义图生成。
    m_terrain.setTileset(m_tileset);
    m_terrain.setGrid(JZTileMap::Grid::Rect);
    // setTileset 默认把所有 id 标成实心, 草地/道路必须显式解除。
    m_terrain.setSolid(kSemGrass, false);
    m_terrain.setSolid(kSemRoad, false);
    m_terrain.setSolid(kSemSea, true);
    m_terrain.setTiles(kCols, kRows, gen.tiles);

    // 寻路工作缓冲跟着地图走: 地图定了就分配一次, 之后每次重寻路只换 Options。
    m_finder.reset(new JZTilePathFinder(m_terrain));
    m_finder->prepare();

    // 草地只有一种地貌, 16 张是同质贴图 -> 走变体池, 按格子 hash 挑, 不参与掩码。
    std::vector<int> grassPool;
    for (int i = 0; i < warterrain::kGrassCount; ++i)
        grassPool.push_back(warterrain::kGrassBase + i);
    JZTileAutoTiler grass;
    grass.setTerrainId(kSemGrass);
    grass.setNeighbors(JZTileAutoTiler::Neighbors::Four);
    grass.setOtherTile(warterrain::kGrassBase);
    grass.setVariantPool(grassPool);
    grass.setOutOfBounds(JZTileAutoTiler::OutOfBounds::Same);
    // 道路: 4 邻 16 掩码, 朝向已在导出期烘焙好。
    JZTileAutoTiler road;
    road.setTerrainId(kSemRoad);
    road.setNeighbors(JZTileAutoTiler::Neighbors::Four);
    road.setOtherTile(-1);
    road.setTable(std::vector<int>(warterrain::kRoadByMask,
                                   warterrain::kRoadByMask + 16));
    road.setFallback(warterrain::kRoadByMask[0xF]);
    road.setOutOfBounds(JZTileAutoTiler::OutOfBounds::Same);
    // 海面: 八邻 + 角位归并 = blob47; 47 个掩码在导出期按象限合成好了岸线,
    // 台阶海岸也不会再落到"最近砖"上。
    JZTileAutoTiler sea;
    sea.setTerrainId(kSemSea);
    sea.setNeighbors(JZTileAutoTiler::Neighbors::Eight);
    sea.setCornerMerge(true);
    sea.setOtherTile(-1);
    sea.setTable(std::vector<int>(warterrain::kSeaByMask,
                                  warterrain::kSeaByMask + 256));
    sea.setFallback(warterrain::kSeaWater);
    sea.setOutOfBounds(JZTileAutoTiler::OutOfBounds::Same);

    for (JZTileMap* layer : {&m_map, &m_roadMap, &m_seaMap}) {
        layer->setTileset(m_tileset);
        layer->setGrid(JZTileMap::Grid::Rect);
    }
    grass.apply(m_terrain, m_map);
    road.apply(m_terrain, m_roadMap);
    sea.apply(m_terrain, m_seaMap);

    // 城堡位置固定 (各占 2x2 格); 随机生成器已保证城堡及其外圈是草地。
    m_castles.clear();
    Castle blue;
    blue.team = Team::Blue;
    blue.cells = rectmap::castleCells(kCols, kRows, 0);
    Castle red;
    red.team = Team::Red;
    red.cells = rectmap::castleCells(kCols, kRows, 1);
    for (Castle* c : {&blue, &red}) {
        c->art = m_castleArt[(int)c->team];
        m_castles.push_back(*c);
    }

    // 金矿: 中心对称的 4 座, 谁先派兵站到旁边归谁。
    m_mines.clear();
    for (const rectmap::Cell& mc : gen.mines) {
        Mine m;
        m.cell = mc;
        m.owner = -1;
        m.capture = 0;
        m_mines.push_back(m);
    }

    std::printf("[war] map seed %u  bridges %zu (", m_seed, m_bridgeRows.size());
    for (size_t i = 0; i < m_bridgeRows.size(); ++i) {
        // 堤道是 3 格宽 (中心行 ±1), 这里打出来方便核对
        std::printf("%s%d-%d", i ? ", " : "",
                    m_bridgeRows[i] - 1, m_bridgeRows[i] + 1);
    }
    std::printf(")  mines %zu  guards %zu/%zu\n",
                m_mines.size(), m_blueGuards.size(), m_redGuards.size());
    std::fflush(stdout);
}

void WarScene::loadResources()
{
    const MiniParticleArt& art = miniParticleArt();
    m_particles.setTexture(art.atlas, art.frames);
    m_particles.setCapacity(384);

    JZGameResourceManager* res = JZGameResourceManager::instance();
    res->setBaseDir(jzApp->applicationDirPath());
    const bool hasManifest = res->loadManifest("war_assets/manifest.json");
    if (!hasManifest)
        res->clear();   // 无素材时别让上次残留的缓存混进来

    if (!hasManifest || res->pixmap("terrain").isNull() || !res->actions("sword")) {
        loadFallbackSvgResources();
        return;
    }

    m_atlas = res->pixmap("terrain");
    m_tileset = JZTileset(m_atlas, kTile, kTile);
    m_mineArt = res->pixmap("gold_mine");

    // 暂不做阵营染色: 双方共用同一套 H3 素材, 只靠血条/选中框/HUD 区分。
    m_castleArt[0] = res->pixmap("castle_blue");
    m_castleArt[1] = m_castleArt[0];
    for (int i = 0; i < 3; ++i) {
        const char* name = unitResName((UnitKind)i);
        m_unitIcons[i] = res->pixmap(std::string("unit_") + name);
        m_unitActions[0][i] = res->actions(name);
        m_unitActions[1][i] = m_unitActions[0][i];
    }
}

void WarScene::loadFallbackSvgResources()
{
    m_atlas = svgTerrain();
    m_tileset = JZTileset(m_atlas, kTile, kTile);
    m_mineArt = svgMine();

    for (int t = 0; t < 2; ++t) {
        const Team team = (Team)t;
        const JZColor color = teamColor(team);
        m_castleArt[t] = svgCastle(color);
        for (int i = 0; i < 3; ++i)
            m_unitActions[t][i] = svgActions((UnitKind)i, color);
    }
    for (int i = 0; i < 3; ++i)
        m_unitIcons[i] = svgIcon((UnitKind)i, teamColor(Team::Blue));

    std::printf("[war] no external assets: generated SVG fallback art (blue/red tinted)\n");
    std::fflush(stdout);
}

void WarScene::resetBattle()
{
    buildMap();                  // R 键重开 = 换一张随机地图
    m_units.clear();
    m_arrows.clear();
    m_particles.clear();
    m_selectedId = -1;
    m_nextId = 1;
    m_elapsed = 0;
    m_finished = false;
    m_minimapDrag = false;
    for (Castle& c : m_castles) {
        c.hp = c.maxHp = kCastleHp;
        c.gold = kStartGold;
        c.spawnTimer = 0;
    }
    for (Mine& m : m_mines) {
        m.owner = -1;
        m.capture = 0;
    }
    // 开局在桥头放 4 个驻守单位 (免费), 不操作也能看到"自动交战 + 打完回位"
    spawnInitialGuards();

    // 相机先对准地图中部 (两座桥的战场), 蓝方城堡在左下, 可用小地图/方向键过去
    const JZBody ext = mapExtent();
    camera().setPosition(ext.w * 0.5, ext.h * 0.5);
}

bool WarScene::castleOccupies(int col, int row) const
{
    for (const Castle& c : m_castles)
        for (const Cell& cell : c.cells)
            if (cell.first == col && cell.second == row)
                return true;
    return false;
}

bool WarScene::mineOccupies(int col, int row) const
{
    for (const Mine& m : m_mines)
        if (m.cell.first == col && m.cell.second == row)
            return true;
    return false;
}

bool WarScene::walkableAt(int col, int row) const
{
    if (!inMap(col, row))
        return false;
    const int id = m_terrain.tileAt(col, row);
    return (id < 0 || !m_terrain.isSolidId(id)) &&
           !castleOccupies(col, row) && !mineOccupies(col, row);
}

WarScene::Cell WarScene::spawnCell(const Castle& c) const
{
    // 优先找一个"附近没有单位"的空格, 避免一群人叠在同一个出生点
    Cell fallback{-1, -1};
    for (const Cell& base : c.cells) {
        for (const auto& d : kRectNeighbors) {
            const int nc = base.first + d[0], nr = base.second + d[1];
            if (!walkableAt(nc, nr))
                continue;
            if (fallback.first < 0)
                fallback = {nc, nr};
            bool occupied = false;
            m_units.forEach([&](JZSprite& s) {
                const Unit& u = static_cast<const Unit&>(s);
                if (u.cell.first == nc && u.cell.second == nr)
                    occupied = true;
            });
            if (!occupied)
                return {nc, nr};
        }
    }
    if (fallback.first >= 0)
        return fallback;
    return c.cells.front();
}

WarScene::Cell WarScene::castleApproach(const Castle& c, const Unit& u) const
{
    Cell best{-1, -1};
    double bestD = 1e100;
    for (const Cell& base : c.cells) {
        for (const auto& d : kRectNeighbors) {
            const int nc = base.first + d[0], nr = base.second + d[1];
            if (!walkableAt(nc, nr))
                continue;
            double x = 0, y = 0;
            m_map.tileCenter(nc, nr, x, y);
            const double d = (x - u.x) * (x - u.x) + (y - u.y) * (y - u.y);
            if (d < bestD) { bestD = d; best = {nc, nr}; }
        }
    }
    if (best.first < 0)
        return u.cell;
    return best;
}

WarScene::Unit* WarScene::findUnit(int id)
{
    Unit* found = nullptr;
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.id == id)
            found = &u;
    });
    return found;
}

WarScene::Unit* WarScene::unitAt(double x, double y, int team)
{
    Unit* best = nullptr;
    double bestD = 28.0 * 28.0;
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead)
            return;
        if (team >= 0 && (int)u.team != team)
            return;
        const double dx = u.x - x, dy = u.y - y;
        const double d = dx * dx + dy * dy;
        if (d < bestD) { bestD = d; best = &u; }
    });
    return best;
}

WarScene::Unit* WarScene::nearestEnemy(const Unit& u, double maxDist)
{
    Unit* best = nullptr;
    double bestD = maxDist;
    m_units.forEach([&](JZSprite& s) {
        Unit& o = static_cast<Unit&>(s);
        if (&o == &u || o.team == u.team || o.dead || o.hp <= 0)
            return;
        const double dx = o.x - u.x, dy = o.y - u.y;
        const double d = std::sqrt(dx * dx + dy * dy);
        if (d < bestD) { bestD = d; best = &o; }
    });
    return best;
}

int WarScene::unitCount(Team team) const
{
    int n = 0;
    m_units.forEach([&](const JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.team == team && !u.dead)
            ++n;
    });
    return n;
}

int WarScene::mineOwnerAt(int c, int r) const
{
    for (const Mine& m : m_mines)
        if (m.cell.first == c && m.cell.second == r)
            return m.owner;
    return -1;
}

void WarScene::castleCenter(const Castle& c, double& x, double& y) const
{
    x = y = 0;
    if (c.cells.empty())
        return;
    for (const Cell& cell : c.cells) {
        double cx = 0, cy = 0;
        m_map.tileCenter(cell.first, cell.second, cx, cy);
        x += cx;
        y += cy;
    }
    x /= (double)c.cells.size();
    y /= (double)c.cells.size();
}

void WarScene::setAction(Unit& u, const std::string& name)
{
    if (u.action == name)
        return;
    if (u.playAction(name))
        u.action = name;
}

void WarScene::repathTo(Unit& u, Cell goal)
{
    JZTilePathFinder::Options opt;
    opt.rectDiagonal = true;        // H3 大地图是方格 8 向移动
    opt.walkable = [this](int c, int r, int) { return walkableAt(c, r); };
    if (!m_finder)
        return;
    m_finder->setOptions(std::move(opt));
    std::vector<Cell> path;
    u.pathGoal = goal;
    u.repathCd = 0.7;
    if (!m_finder->find(u.cell.first, u.cell.second, goal.first, goal.second, path)) {
        u.path.clear();
        u.pathIndex = 0;
        u.repathCd = 0.9;      // 失败也别每帧重算
        return;
    }
    u.path = std::move(path);
    u.pathIndex = u.path.size() > 1 ? 1 : 0;
}

void WarScene::faceTo(Unit& u, double tx)
{
    if (std::abs(tx - u.x) > 1.0)
        u.faceLeft = tx < u.x;
    u.flipX = u.faceLeft;
}

bool WarScene::moveTo(Unit& u, Cell goal, double dt)
{
    // 脚下格每帧同步: 走在两格之间时 u.cell 是"身后"那格, 拿它当起点/圆心会倒退。
    int cc = 0, cr = 0;
    if (m_map.cellAtWorld(u.x, u.y, cc, cr))
        u.cell = Cell(cc, cr);

    if (u.cell == goal) {
        u.localPath.clear();
        u.localIndex = 0;
        return true;
    }

    const bool goalChanged = u.pathGoal != goal;
    // 局部微路径不挡全局重算: 它只改"怎么走", 不改"去哪"。
    if (goalChanged || u.path.empty() || u.pathIndex >= u.path.size() ||
        u.repathCd <= 0) {
        if (goalChanged) {
            u.localPath.clear();
            u.localIndex = 0;
        }
        repathTo(u, goal);
        if (u.path.empty() || u.pathIndex >= u.path.size()) {
            setAction(u, "idle");
            return false;
        }
    }

    setAction(u, "move");

    // 被彻底围住: 原地等 (别朝正前方硬顶, 顶只会把僵局顶得更死)
    if (u.localWait > 0) {
        u.localWait -= dt;
        u.blocked = true;
        return false;
    }

    // 局部规划: 附近有人才跑 (空地上跟以前完全一致, 不多花销), 每 kLocalRepathTime 一次。
    if (u.localRepathCd > 0)
        u.localRepathCd -= dt;
    if (u.localIndex >= u.localPath.size() && u.localRepathCd <= 0 &&
        anyUnitNear(u, kLocalNearRadius)) {
        u.localRepathCd = kLocalRepathTime;
        if (!planLocal(u)) {
            u.localPath.clear();
            u.localIndex = 0;
        }
    }

    const bool usingLocal = u.localIndex < u.localPath.size();
    double tx = 0, ty = 0;
    if (usingLocal) {
        tx = u.localPath[u.localIndex].first;
        ty = u.localPath[u.localIndex].second;
    } else {
        m_map.tileCenter(u.path[u.pathIndex].first, u.path[u.pathIndex].second, tx, ty);
    }

    const double dx = tx - u.x, dy = ty - u.y;
    faceTo(u, tx);
    const double d = std::sqrt(dx * dx + dy * dy);
    const double step = unitSpeed(u.kind) * dt;
    // 微路径的点是连续坐标, 到点判定收紧 (否则会在点附近抖)
    const double snap = usingLocal ? 3.0 : step + 2.0;

    bool moved = false;
    if (d <= step + snap) {
        if (canStand(u, tx, ty)) {
            u.x = tx;
            u.y = ty;
            moved = true;
            if (usingLocal) {
                ++u.localIndex;
                if (u.localIndex >= u.localPath.size()) {
                    // 微路径走完: 人已经偏离原线, 剩下的全局路点作废 -> 立刻重算一次
                    u.localPath.clear();
                    u.localIndex = 0;
                    u.repathCd = 0;
                }
            } else {
                ++u.pathIndex;
                if (u.pathIndex >= u.path.size())
                    return true;
            }
        }
    } else {
        const double nx = u.x + dx / d * step;
        const double ny = u.y + dy / d * step;
        if (canStand(u, nx, ny)) {
            u.x = nx;
            u.y = ny;
            moved = true;
        } else {
            // 分轴滑动: 大格路径不丢, 只绕过障碍边缘。
            // ⚠ 只有**真的产生位移**才算 moved: 目标同一行/列时 dy (或 dx) 恰好是 0,
            //   canStand(u, u.x, ny) 测的就是自己当前位置、恒真 → 每帧报"动了"却一步没走,
            //   blocked/stuckTimer 永远不涨 ⇒ 相向而行的两个单位永久卡死。
            if (std::abs(nx - u.x) > kMoveEps && canStand(u, nx, u.y)) {
                u.x = nx;
                moved = true;
            }
            if (std::abs(ny - u.y) > kMoveEps && canStand(u, u.x, ny)) {
                u.y = ny;
                moved = true;
            }
        }
    }

    if (moved) {
        u.blocked = false;
        u.stuckTimer = 0;
    } else {
        u.blocked = true;
        u.stuckTimer += dt;
        if (u.stuckTimer >= kStuckDetourTime) {
            // 顶住了: 先随机挪一步 (对称僵局靠"再规划一次"是出不来的), 挪不了再等。
            u.stuckTimer = 0;
            u.localPath.clear();
            u.localIndex = 0;
            u.localRepathCd = 0;
            randomWalk(u);
        }
    }
    return false;
}

bool WarScene::inAttackRange(const Unit& u, const Unit& v) const
{
    const double dx = v.x - u.x, dy = v.y - u.y;
    return dx * dx + dy * dy <= unitRange(u.kind) * unitRange(u.kind);
}

// 直接朝一个点走 (贴身追击用): 与 moveTo 同一套碰撞/滑动/卡住处理, 但不走格子路径。
void WarScene::stepToward(Unit& u, double tx, double ty, double dt)
{
    setAction(u, "move");
    faceTo(u, tx);
    const double dx = tx - u.x, dy = ty - u.y;
    const double d = std::sqrt(dx * dx + dy * dy);
    const double step = unitSpeed(u.kind) * dt;

    bool moved = false;
    if (d > 1e-6) {
        const double nx = u.x + dx / d * step;
        const double ny = u.y + dy / d * step;
        if (canStand(u, nx, ny)) {
            u.x = nx;
            u.y = ny;
            moved = true;
        } else {
            // 分轴滑动: 贴着对方圆边时只走能走的那一轴
            if (std::abs(nx - u.x) > kMoveEps && canStand(u, nx, u.y)) {
                u.x = nx;
                moved = true;
            }
            if (std::abs(ny - u.y) > kMoveEps && canStand(u, u.x, ny)) {
                u.y = ny;
                moved = true;
            }
        }
    }

    u.blocked = !moved;
    if (moved) {
        u.stuckTimer = 0;
    } else {
        u.stuckTimer += dt;
        if (u.stuckTimer >= kStuckDetourTime) {
            // 追不到 (被人挤住): 先随机挪一步, 别原地干瞪眼
            u.stuckTimer = 0;
            u.localPath.clear();
            u.localIndex = 0;
            u.localRepathCd = 0;
            randomWalk(u);
        }
    }
}

bool WarScene::canStandTerrain(const Unit& u, double x, double y) const
{
    const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const JZBody area = JZBody::fromCenter(x, y, r * 2.0, r * 2.0);
    const JZShape2D self = JZShape2D::circle(x, y, r);

    // 只查候选点附近: JZTileMap 已经把 area 覆盖的格子范围算好了。
    bool blocked = false;
    m_terrain.forEachSolid(area, [&](const JZBody& b, int) {
        if (JZShape2D::rect(b).intersects(self))
            blocked = true;
    });
    if (blocked)
        return false;

    const int c0 = std::max(0, std::min(kCols - 1, (int)std::floor(area.x / kTile)));
    const int c1 = std::max(0, std::min(kCols - 1,
                   (int)std::floor((area.x + area.w) / kTile)));
    const int r0 = std::max(0, std::min(kRows - 1, (int)std::floor(area.y / kTile)));
    const int r1 = std::max(0, std::min(kRows - 1,
                   (int)std::floor((area.y + area.h) / kTile)));
    for (int row = r0; row <= r1; ++row) {
        for (int col = c0; col <= c1; ++col) {
            if (!castleOccupies(col, row) && !mineOccupies(col, row))
                continue;
            if (JZShape2D::rect(m_map.tileBody(col, row)).intersects(self))
                return false;
        }
    }
    return true;
}

bool WarScene::canStand(const Unit& u, double x, double y) const
{
    if (!canStandTerrain(u, x, y))
        return false;

    const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const JZShape2D self = JZShape2D::circle(x, y, r);

    bool hitOther = false;
    m_units.forEach([&](const JZSprite& sprite) {
        if (hitOther)
            return;
        const Unit& other = static_cast<const Unit&>(sprite);
        if (other.id == u.id || other.dead)
            return;
        const double orad = other.hitRadius > 0 ? other.hitRadius : 12.0;
        if (JZShape2D::circle(other.x, other.y, orad).intersects(self))
            hitOther = true;
    });
    return !hitOther;
}

bool WarScene::anyUnitNear(const Unit& u, double radius) const
{
    // 只做"附近有没有人"的查询, 不涉及算法, 所以就在场景里直接数 (不分配)
    bool near = false;
    m_units.forEach([&](const JZSprite& sprite) {
        if (near)
            return;
        const Unit& other = static_cast<const Unit&>(sprite);
        if (other.id == u.id || other.dead || other.hp <= 0)
            return;
        if (dist2(u.x, u.y, other.x, other.y) < radius * radius)
            near = true;
    });
    return near;
}

void WarScene::collectBlockers(const Unit& u,
                               std::vector<UnitLocalPath::Blocker>& out) const
{
    out.clear();
    m_units.forEach([&](const JZSprite& sprite) {
        const Unit& other = static_cast<const Unit&>(sprite);
        if (other.id == u.id || other.dead || other.hp <= 0)
            return;
        UnitLocalPath::Blocker b;
        b.x = other.x;
        b.y = other.y;
        b.r = other.hitRadius > 0 ? other.hitRadius : 12.0;
        out.push_back(b);
    });
}

// 局部寻路: 算法在 test/game/unit_local_path.cpp (与 test_game_path_cross 共用同一份)。
// 细网格 (格子 = 一个身位) + 两遍 A* (偏左/偏右) 加权随机, 幅度是"一个身位"级别。
void WarScene::makeLocalInput(const Unit& u, UnitLocalPath::Input& in)
{
    collectBlockers(u, m_localBlockers);

    in.map = &m_map;
    in.x = u.x;
    in.y = u.y;
    in.radius = u.hitRadius > 0 ? u.hitRadius : 12.0;
    in.goalCell = u.pathGoal;
    in.path = &u.path;
    in.pathIndex = u.pathIndex;
    in.blockers = &m_localBlockers;
    in.rng = &m_rngState;
    in.preferSide = u.localSide;
    in.terrainOk = [this, &u](double x, double y) { return canStandTerrain(u, x, y); };
}

bool WarScene::planLocal(Unit& u)
{
    UnitLocalPath::Input in;
    makeLocalInput(u, in);

    UnitLocalPath::Result res;
    if (!UnitLocalPath::plan(in, kLocalParams, res)) {
        // 彻底没路: 原地等一小会儿再试 (以前是继续朝正前方硬顶)
        if (res.outcome == UnitLocalPath::Result::NoRoute)
            u.localWait = kLocalWaitTime;
        return false;
    }

    u.localPath = res.path;
    u.localIndex = 0;
    u.localSide = res.picked == 0 ? 1 : -1;
    return !u.localPath.empty();
}

// 随机游走: 顶死了就随机挪一步 (打散对称僵局)
bool WarScene::randomWalk(Unit& u)
{
    UnitLocalPath::Input in;
    makeLocalInput(u, in);

    UnitLocalPath::Result res;
    if (!UnitLocalPath::randomStep(in, kLocalParams, res)) {
        u.localWait = kLocalWaitTime;
        return false;
    }
    u.localPath = res.path;
    u.localIndex = 0;
    return true;
}

WarScene::Cell WarScene::approachCellFor(const Unit& u, const Unit& target) const
{
    const double range = unitRange(u.kind);
    Cell best{-1, -1};
    double bestScore = 1e100;
    // 优先找“能站、且在攻击射程内”的邻格; 没有就退回任意可站邻格。
    for (int pass = 0; pass < 2 && best.first < 0; ++pass) {
        for (const auto& d : kRectNeighbors) {
            const int c = target.cell.first + d[0], r = target.cell.second + d[1];
            if (!walkableAt(c, r))
                continue;
            double cx = 0, cy = 0;
            m_map.tileCenter(c, r, cx, cy);
            if (!canStand(u, cx, cy))
                continue;
            const double dTarget = std::sqrt(dist2(cx, cy, target.x, target.y));
            if (pass == 0 && dTarget > range)
                continue;
            const double score = dist2(cx, cy, u.x, u.y) + dTarget * dTarget;
            if (score < bestScore) {
                bestScore = score;
                best = {c, r};
            }
        }
    }
    return best.first >= 0 ? best : target.cell;
}

void WarScene::attackUnit(Unit& u, Unit& v)
{
    u.blocked = false;
    u.stuckTimer = 0;
    u.localPath.clear();
    u.localIndex = 0;
    if (u.atkCd <= 0) {
        ++m_swings;
        if (getenv("WAR_TRACE") && m_swings % 10 == 1)
            std::printf("[war] swing#%d %s#%d(%s) -> #%d(%s) dist=%.0f\n",
                        m_swings, teamName(u.team), u.id, unitName(u.kind),
                        v.id, unitName(v.kind),
                        std::sqrt(dist2(u.x, u.y, v.x, v.y)));
        u.targetId = v.id;
        u.targetCastle = -1;
        u.action.clear();          // 允许同一动作重播
        setAction(u, "attack");
        u.atkCd = 0.9;
    } else if (u.action != "attack" || !u.isAnimPlaying()) {
        setAction(u, "idle");
    }
}

bool WarScene::nearCastle(const Unit& u, const Castle& c) const
{
    for (const Cell& cell : c.cells) {
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        const double dx = x - u.x, dy = y - u.y;
        if (dx * dx + dy * dy < (kTile * 1.7) * (kTile * 1.7))
            return true;
    }
    return false;
}

void WarScene::attackCastle(Unit& u, int castleIndex)
{
    u.blocked = false;
    u.stuckTimer = 0;
    u.localPath.clear();
    u.localIndex = 0;
    Castle& c = m_castles[castleIndex];
    double ex = 0, ey = 0, n = 0;
    for (const Cell& cell : c.cells) {
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        ex += x; ey += y; ++n;
    }
    if (n > 0)
        faceTo(u, ex / n);
    if (u.atkCd <= 0) {
        u.targetCastle = castleIndex;
        u.targetId = -1;
        u.action.clear();
        setAction(u, "attack");
        u.atkCd = 1.1;
    } else if (u.action != "attack" || !u.isAnimPlaying()) {
        setAction(u, "idle");
    }
}

void WarScene::orderMove(Unit& u, Cell goal)
{
    u.hold = false;          // 主动指令 = 解除站桩
    u.order = Order::Move;
    u.moveTarget = goal;
    u.chaseId = -1;
    u.targetCastle = -1;
    u.path.clear();
    u.pathIndex = 0;
    u.pathGoal = Cell(-1, -1);
    u.repathCd = 0;
}

void WarScene::orderAttackUnit(Unit& u, int targetId)
{
    u.hold = false;          // 主动指令 = 解除站桩
    u.order = Order::AttackUnit;
    u.chaseId = targetId;
    u.targetCastle = -1;
    u.path.clear();
    u.pathIndex = 0;
    u.pathGoal = Cell(-1, -1);
    u.repathCd = 0;
}

void WarScene::orderAttackCastle(Unit& u, int castleIndex)
{
    u.hold = false;          // 主动指令 = 解除站桩
    u.order = Order::AttackCastle;
    u.targetCastle = castleIndex;
    u.chaseId = -1;
    u.path.clear();
    u.pathIndex = 0;
    u.pathGoal = Cell(-1, -1);
    u.repathCd = 0;
}

// ============================================================================
// 电脑方 AI: 每个红方单位一棵行为树 (JZBehaviorTree)。
// 节点里带 Running 位置记忆, 所以**不能跨单位共享同一个实例**; 结构统一由
// attachAi 搭, 差异靠参数/黑板。树只负责"现在该干什么"(下发 order),
// 怎么走/怎么打仍由 updateUnits 执行 —— 决策与执行分离。
// ============================================================================
bool WarScene::aiIsHurt(const Unit& u) const
{
    return u.maxHp > 0 && u.hp / u.maxHp < kAiRetreatHp;
}

const WarScene::Mine* WarScene::aiNearestFreeMine(const Unit& u,
                                                  double maxDist) const
{
    const Mine* best = nullptr;
    double bestD = maxDist * maxDist;
    for (const Mine& m : m_mines) {
        if (m.owner == (int)u.team)
            continue;                       // 已经是自己的
        double x = 0, y = 0;
        m_map.tileCenter(m.cell.first, m.cell.second, x, y);
        const double dx = x - u.x, dy = y - u.y;
        const double d = dx * dx + dy * dy;
        if (d < bestD) {
            bestD = d;
            best = &m;
        }
    }
    return best;
}

WarScene::Cell WarScene::aiMineApproach(const Mine& m, const Unit& u) const
{
    // 占矿判定是"相邻 8 格", 找一个离自己最近的可走相邻格
    Cell best{-1, -1};
    double bestD = 1e100;
    for (const auto& d : kRectNeighbors) {
        const int nc = m.cell.first + d[0], nr = m.cell.second + d[1];
        if (!walkableAt(nc, nr))
            continue;
        double x = 0, y = 0;
        m_map.tileCenter(nc, nr, x, y);
        const double dx = x - u.x, dy = y - u.y;
        const double dd = dx * dx + dy * dy;
        if (dd < bestD) {
            bestD = dd;
            best = {nc, nr};
        }
    }
    return best;
}

void WarScene::attachAi(Unit& u)
{
    // 每个单位一棵树: 节点带 Running 记忆, 所以不能跨单位共享同一个实例。
    // "怎么搭树" 只有这一个函数, 兵种/性格差异放参数里, 不放结构里。
    const int uid = u.id;
    JZBehaviorTree* tree = new JZBehaviorTree();
    tree->setThinkInterval(kAiInterval);      // 有动作 Running 时仍每帧推进

    const auto selfOf = [this, uid]() -> Unit* {
        Unit* self = findUnit(uid);
        return (self && !self->dead) ? self : nullptr;
    };

    JZBehaviorSelector* root = new JZBehaviorSelector("电脑方决策");

    // 注: 小范围绕路不再挂在这里 —— 它已经是移动层自己每帧做的事 (planLocal:
    //     窗口内按拥挤度做小 A* + 贴边松弛), 树只管发 order, 不插手"怎么走"。

    // 1) 撤退疗伤: 血量低于阈值就回城堡待着, 养到 kAiRearmHp 才重新出战。
    //    滞回靠黑板里的一位置位: 否则会卡在 35% 边缘来回撤/回。
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("撤退疗伤");
        seq->add(new JZBehaviorCondition([this, selfOf](JZBehaviorTree& tree) {
            Unit* u2 = selfOf();
            if (!u2)
                return false;
            const bool waiting = tree.blackboard().boolValue("retreating", false);
            if (waiting && u2->hp >= u2->maxHp * kAiRearmHp) {
                tree.blackboard().setBool("retreating", false);
                return false;              // 养好了, 让下面的分支接手
            }
            return waiting || aiIsHurt(*u2);
        }, "血量低 / 疗伤中"));
        seq->add(new JZBehaviorAction([this, selfOf](JZBehaviorTree& tree, double) {
            Unit* u2 = selfOf();
            if (!u2)
                return JZBehaviorStatus::Failure;
            tree.blackboard().setBool("retreating", true);
            const Castle& own = m_castles[(int)u2->team];
            if (nearCastle(*u2, own)) {
                // 到家了: 原地站桩, 锁血别乱跑 (hold 会屏蔽自动警戒)
                u2->hold = true;
                if (u2->order != Order::Guard) {
                    u2->order = Order::Guard;
                    u2->path.clear();
                    u2->pathIndex = 0;
                    u2->pathGoal = Cell(-1, -1);
                    u2->repathCd = 0;
                }
                return JZBehaviorStatus::Success;
            }
            const Cell goal = castleApproach(own, *u2);
            if (u2->order != Order::Move || u2->moveTarget != goal)
                orderMove(*u2, goal);      // orderMove 会顺手清掉 hold
            return JZBehaviorStatus::Success;
        }, "回城堡疗伤"));
        root->add(seq);
    }

    // 2) 交战: 警戒范围内有敌人就点名追
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("交战");
        seq->add(new JZBehaviorCondition([this, selfOf](JZBehaviorTree&) {
            Unit* u2 = selfOf();
            return u2 && nearestEnemy(*u2, kAggro) != nullptr;
        }, "警戒范围内有敌人"));
        seq->add(new JZBehaviorAction([this, selfOf](JZBehaviorTree&, double) {
            Unit* u2 = selfOf();
            if (!u2)
                return JZBehaviorStatus::Failure;
            Unit* e = nearestEnemy(*u2, kAggro);
            if (!e)
                return JZBehaviorStatus::Failure;
            if (u2->order != Order::AttackUnit || u2->chaseId != e->id)
                orderAttackUnit(*u2, e->id);
            return JZBehaviorStatus::Success;
        }, "追最近的敌人"));
        root->add(seq);
    }

    // 3) 抢矿: 附近还有中立/敌方矿就去占 (占矿靠站在相邻格)
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("抢矿");
        seq->add(new JZBehaviorCondition([this, selfOf](JZBehaviorTree&) {
            Unit* u2 = selfOf();
            return u2 && aiNearestFreeMine(*u2, kAiMineRange * kTile) != nullptr;
        }, "附近有可占的矿"));
        seq->add(new JZBehaviorAction([this, selfOf](JZBehaviorTree&, double) {
            Unit* u2 = selfOf();
            if (!u2)
                return JZBehaviorStatus::Failure;
            const Mine* m = aiNearestFreeMine(*u2, kAiMineRange * kTile);
            if (!m)
                return JZBehaviorStatus::Failure;
            const Cell goal = aiMineApproach(*m, *u2);
            if (goal.first < 0)
                return JZBehaviorStatus::Failure;
            if (u2->order != Order::Move || u2->moveTarget != goal)
                orderMove(*u2, goal);
            return JZBehaviorStatus::Success;
        }, "去占金矿"));
        root->add(seq);
    }

    // 4) 推进: 人够了去打敌方城堡
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("推进");
        seq->add(new JZBehaviorCondition([this, selfOf](JZBehaviorTree&) {
            Unit* u2 = selfOf();
            return u2 && unitCount(u2->team) >= kAiPushUnits;
        }, "人数够推进"));
        seq->add(new JZBehaviorAction([this, selfOf](JZBehaviorTree&, double) {
            Unit* u2 = selfOf();
            if (!u2)
                return JZBehaviorStatus::Failure;
            const int enemyCastle = (u2->team == Team::Blue) ? 1 : 0;
            if (u2->order != Order::AttackCastle || u2->targetCastle != enemyCastle)
                orderAttackCastle(*u2, enemyCastle);
            return JZBehaviorStatus::Success;
        }, "推敌方城堡"));
        root->add(seq);
    }

    // 5) 兜底: 回守卫点, 到位后转回 Guard 等自动警戒
    root->add(new JZBehaviorAction([this, selfOf](JZBehaviorTree&, double) {
        Unit* u2 = selfOf();
        if (!u2)
            return JZBehaviorStatus::Failure;
        u2->hold = false;
        if (u2->cell == u2->guardCell) {
            if (u2->order != Order::Guard) {
                u2->order = Order::Guard;
                u2->path.clear();
                u2->pathIndex = 0;
                u2->pathGoal = Cell(-1, -1);
                u2->repathCd = 0;
            }
            return JZBehaviorStatus::Success;
        }
        if (u2->order != Order::Move || u2->moveTarget != u2->guardCell)
            orderMove(*u2, u2->guardCell);
        return JZBehaviorStatus::Success;
    }, "回守卫点"));

    tree->setRoot(root);
    u.ai.reset(tree);
}

void WarScene::onUnitEvent(int id, const std::string& event)
{
    if (event != "hit")
        return;
    Unit* attacker = findUnit(id);
    if (!attacker)
        return;

    // 统计: 近战伤害只在动画的 hit 帧结算, 而结算要求 targetId 还挂着 ——
    // 这条日志用来确认"hit 帧到了但目标已经丢了"是不是"不会打人"的原因。
    ++m_hitTotal;
    if (attacker->kind != UnitKind::Archer)
        ++m_meleeHits;
    if (attacker->kind != UnitKind::Archer && attacker->targetId < 0) {
        ++m_hitOrphan;
        if (m_hitOrphan <= 5)
            std::printf("[war] !!! hit 帧到了但 targetId 已失效 (%s#%d)\n",
                        teamName(attacker->team), attacker->id);
    }
    if (getenv("WAR_TRACE") && m_hitTotal % 40 == 0) {
        std::printf("[war] hit 累计 %d (近战 %d, 目标已失效 %d)\n",
                    m_hitTotal, m_meleeHits, m_hitOrphan);
        std::fflush(stdout);
    }

    if (attacker->kind == UnitKind::Archer) {
        // 弓箭不在 hit 帧直接扣血: 发射箭矢, 由飞行结果决定是否结算。
        spawnArrow(*attacker);
    } else if (attacker->targetId >= 0) {
        Unit* victim = findUnit(attacker->targetId);
        if (victim && !victim->dead)
            victim->hp -= unitDamage(attacker->kind);
    } else if (attacker->targetCastle >= 0 &&
               attacker->targetCastle < (int)m_castles.size()) {
        damageCastle(attacker->targetCastle, unitDamage(attacker->kind), attacker->team);
    }
    attacker->targetId = -1;
    attacker->targetCastle = -1;
}

void WarScene::damageCastle(int index, double amount, Team byTeam)
{
    if (index < 0 || index >= (int)m_castles.size())
        return;
    Castle& c = m_castles[index];
    if (c.team == byTeam)
        return;
    double cx = 0, cy = 0;
    castleCenter(c, cx, cy);
    burstAt(cx, cy, 5, miniParticleArt().gray, 5, -15);
    c.hp -= (int)amount;
    if (c.hp <= 0) {
        c.hp = 0;
        burstAt(cx, cy, 18, miniParticleArt().orange, 7, -20);
        m_finished = true;
        m_winner = byTeam;
        std::printf("[war] VICTORY %s\n", teamName(byTeam));
        std::fflush(stdout);
    }
}

void WarScene::spawnArrow(Unit& u)
{
    double tx = 0, ty = 0;
    if (u.targetId >= 0) {
        Unit* v = findUnit(u.targetId);
        if (!v || v->dead || v->team == u.team)
            return;
        tx = v->x;
        ty = v->y;
    } else if (u.targetCastle >= 0 && u.targetCastle < (int)m_castles.size()) {
        const Castle& c = m_castles[u.targetCastle];
        if (c.team == u.team)
            return;
        castleCenter(c, tx, ty);
    } else {
        return;
    }

    Arrow& a = m_arrows.create<Arrow>();
    a.team = u.team;
    a.damage = unitDamage(u.kind);
    a.targetId = u.targetId;
    a.targetCastle = u.targetCastle;
    a.p0x = u.x;
    a.p0y = u.y - 12;
    a.p2x = tx;
    a.p2y = ty;
    a.p1x = (a.p0x + a.p2x) * 0.5;
    a.p1y = (a.p0y + a.p2y) * 0.5 - kArrowArcHeight;
    a.arcHeight = kArrowArcHeight;
    a.duration = std::max(kArrowMinDuration,
                          std::sqrt(dist2(a.p0x, a.p0y, a.p2x, a.p2y)) / kArrowSpeed);
    a.progress = 0;
    a.width = 20;
    a.height = 8;
    a.hitRadius = kArrowHitRadius;
    a.z = 3;
    a.x = a.p0x;
    a.y = a.p0y;
    a.rotation = std::atan2(a.p2y - a.p0y, a.p2x - a.p0x) * 180.0 / 3.14159265358979323846;
}

void WarScene::updateArrows(double dt)
{
    m_arrows.forEach([&](JZSprite& sprite) {
        Arrow& a = static_cast<Arrow&>(sprite);
        if (a.dead)
            return;

        // 只在目标仍处于追踪范围内时修正瞄准点; 超出后 p2 冻结, 沿当前轨迹飞完。
        if (a.targetId >= 0 && a.progress < 1.0) {
            Unit* v = findUnit(a.targetId);
            if (v && !v->dead && v->team != a.team &&
                dist2(a.x, a.y, v->x, v->y) <= kArrowHomingRange * kArrowHomingRange) {
                const double k = std::min(1.0, dt * kArrowHomingRate);
                a.p2x += (v->x - a.p2x) * k;
                a.p2y += (v->y - a.p2y) * k;
                a.p1x = (a.p0x + a.p2x) * 0.5;
                a.p1y = (a.p0y + a.p2y) * 0.5 - a.arcHeight;
            }
        }

        a.progress += dt / a.duration;
        const double t = std::min(1.0, a.progress);
        const double mt = 1.0 - t;
        a.x = mt * mt * a.p0x + 2.0 * mt * t * a.p1x + t * t * a.p2x;
        a.y = mt * mt * a.p0y + 2.0 * mt * t * a.p1y + t * t * a.p2y;

        const double dx = 2.0 * mt * (a.p1x - a.p0x) + 2.0 * t * (a.p2x - a.p1x);
        const double dy = 2.0 * mt * (a.p1y - a.p0y) + 2.0 * t * (a.p2y - a.p1y);
        if (dist2(0, 0, dx, dy) > 1.0)
            a.rotation = std::atan2(dy, dx) * 180.0 / 3.14159265358979323846;

        if (a.progress >= 1.0) {
            resolveArrowHit(a);
            a.dead = true;
        }
    });
    m_arrows.removeIf([](JZSprite& s) { return static_cast<Arrow&>(s).dead; });
}

void WarScene::burstAt(double x, double y, int count, int frame,
                       double size, double gravity)
{
    JZParticleDesc d;
    d.frame = frame;
    d.lifeMin = 0.28;
    d.lifeMax = 0.62;
    d.speedMin = 35;
    d.speedMax = 125;
    d.spread = 360;
    d.gravity = gravity;
    d.drag = 1.8;
    d.size0 = size;
    d.size1 = 0;
    d.alpha0 = 235;
    d.alpha1 = 0;
    m_particles.burst(count, x, y, d);
}

void WarScene::resolveArrowHit(Arrow& a)
{
    if (a.targetId >= 0) {
        Unit* v = findUnit(a.targetId);
        if (!v || v->dead || v->team == a.team)
            return;
        if (dist2(a.x, a.y, v->x, v->y) <= kArrowHitRadius * kArrowHitRadius) {
            burstAt(a.x, a.y, 6, miniParticleArt().gray, 4, 30);
            v->hp -= a.damage;
        }
        return;
    }
    if (a.targetCastle < 0 || a.targetCastle >= (int)m_castles.size())
        return;
    double cx = 0, cy = 0;
    castleCenter(m_castles[a.targetCastle], cx, cy);
    const double r = kArrowHitRadius + kTile * 0.5;
    if (dist2(a.x, a.y, cx, cy) <= r * r) {
        burstAt(a.x, a.y, 8, miniParticleArt().orange, 5, 20);
        damageCastle(a.targetCastle, a.damage, a.team);
    }
}

void WarScene::Arrow::onDraw(JZPainter* p) const
{
    p->setPen(JZPen(teamColor(team), 2));
    p->drawLine(-8, 0, 8, 0);
    p->drawLine(8, 0, 2, -4);
    p->drawLine(8, 0, 2, 4);
}

void WarScene::onUnitFinished(int id, const std::string& action)
{
    if (action != "die")
        return;
    Unit* u = findUnit(id);
    if (!u)
        return;
    burstAt(u->x, u->y, 12, u->team == Team::Blue
            ? miniParticleArt().cyan : miniParticleArt().red, 6, 10);
    u->remove = true;      // 下一帧 removeIf 会真的把精灵删掉
    std::printf("[war] unit %d removed\n", id);
    std::fflush(stdout);
}

WarScene::Unit* WarScene::spawnUnitAt(Team team, UnitKind kind, Cell cell)
{
    Unit& u = m_units.create<Unit>();
    u.id = m_nextId++;
    u.team = team;
    u.kind = kind;
    u.cell = cell;
    u.guardCell = cell;
    u.order = Order::Guard;
    m_map.tileCenter(cell.first, cell.second, u.x, u.y);
    u.hp = u.maxHp = unitHp(kind);
    // 帧画布 224x256 (比例 0.875), 显示尺寸保持同比例, 避免拉伸
    u.width = 56;
    u.height = 64;
    u.faceLeft = (team == Team::Red);   // 红方在右上, 初始朝左
    u.flipX = u.faceLeft;
    u.z = 1;
    u.setActionSet(m_unitActions[(int)team][unitIndex(kind)].get());
    const int id = u.id;
    u.setActionEventCallback([this, id](const std::string& ev, int) {
        onUnitEvent(id, ev);
    });
    u.setActionFinishedCallback([this, id](const std::string& action) {
        onUnitFinished(id, action);
    });
    if (team == Team::Red || m_autoPilot)
        attachAi(u);          // 电脑方 / 托管中的蓝方: 各挂一棵行为树
    setAction(u, "idle");
    return &u;
}

void WarScene::setAutoPilot(bool on)
{
    if (m_autoPilot == on)
        return;
    m_autoPilot = on;
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.team != Team::Blue || u.dead)
            return;
        if (on) {
            attachAi(u);                    // 交给行为树
            return;
        }
        // 交还控制: 撤掉树, 清掉 AI 留下的站桩/指令, 回到守卫
        u.ai.reset();
        u.hold = false;
        u.order = Order::Guard;
        u.chaseId = -1;
        u.targetCastle = -1;
        u.path.clear();
        u.pathIndex = 0;
        u.pathGoal = Cell(-1, -1);
        u.repathCd = 0;
    });
    if (on)
        m_selectedId = -1;
    std::printf("[war] autopilot %s\n", on ? "on" : "off");
    std::fflush(stdout);
}

bool WarScene::recruit(Team team, UnitKind kind, bool free)
{
    if (m_finished)
        return false;
    Castle& c = m_castles[(int)team];
    if (!free) {
        const double cost = (double)unitCost(kind);
        if (c.gold < cost)
            return false;
        if (unitCount(team) >= kMaxUnits)
            return false;
        c.gold -= cost;
    }

    spawnUnitAt(team, kind, spawnCell(c));
    std::printf("[war] recruit %s %s  gold=%.0f  units=%d\n",
                teamName(team), unitName(kind), c.gold, unitCount(team));
    std::fflush(stdout);
    return true;
}

void WarScene::spawnInitialGuards()
{
    // 每局随桥头生成守卫: 不操作也能看到
    // "原地驻守 -> 自动发现敌人 -> 追过去打 -> 打回守卫点" 的完整流程。
    for (const Cell& c : m_blueGuards) {
        if (walkableAt(c.first, c.second))
            spawnUnitAt(Team::Blue, UnitKind::Sword, c);
    }
    // 红方用弓手: 和蓝方剑士对打时蓝方能活下来 → 打完走回守卫点, 演示"返回"
    for (const Cell& c : m_redGuards) {
        if (walkableAt(c.first, c.second))
            spawnUnitAt(Team::Red, UnitKind::Archer, c);
    }
}

void WarScene::updateEconomy(double dt)
{
    for (Castle& c : m_castles)
        c.gold += kBaseIncome * dt;

    for (Mine& m : m_mines) {
        // 谁有单位站在相邻格 (方格八邻), 就算谁在占领
        int t = -1;
        m_units.forEach([&](JZSprite& s) {
            const Unit& u = static_cast<const Unit&>(s);
            if (t >= 0 || u.dead)
                return;
            const int dc = std::abs(m.cell.first - u.cell.first);
            const int dr = std::abs(m.cell.second - u.cell.second);
            if (std::max(dc, dr) <= 1)
                t = (int)u.team;
        });

        if (t >= 0 && m.owner != t) {
            m.capture += dt;
            if (m.capture >= 1.0) {
                m.owner = t;
                m.capture = 0;
                std::printf("[war] mine (%d,%d) -> %s\n",
                            m.cell.first, m.cell.second, teamName((Team)t));
                std::fflush(stdout);
            }
        } else {
            m.capture = 0;
        }
        if (m.owner >= 0)
            m_castles[m.owner].gold += kMineIncome * dt;
    }
}

void WarScene::updateSpawning(double dt)
{
    if (m_finished)
        return;

    // 托管时蓝方也自动造兵, 否则只有小兵在动、家里不产兵, 托了个寂寞。
    const int teams = m_autoPilot ? 2 : 1;
    for (int t = 0; t < teams; ++t) {
        const Team team = (t == 0) ? Team::Red : Team::Blue;
        Castle& c = m_castles[(int)team];
        c.spawnTimer += dt;
        if (c.spawnTimer < kRedSpawnInterval)
            continue;
        if (unitCount(team) >= 12)
            continue;
        c.spawnTimer = 0;

        // 兵种轮换: 以前只要 gold 够就永远造弓箭手, 场上全是远程, 近战几乎不出现 ——
        // 看起来就像"小兵不打人"。现在按 近战/远程/近战/骑士 的固定顺序轮, 钱不够
        // 就顺延到下一档 (永远造得起最便宜的那个)。
        ++c.spawnCount;
        static const UnitKind kPlan[4] = {
            UnitKind::Sword, UnitKind::Archer, UnitKind::Sword, UnitKind::Knight
        };
        UnitKind kind = UnitKind::Sword;
        for (int i = 0; i < 4; ++i) {
            const UnitKind k = kPlan[(c.spawnCount + (size_t)i) % 4];
            if (c.gold >= (double)unitCost(k)) {
                kind = k;
                break;
            }
        }
        recruit(team, kind);
    }
}

void WarScene::updateHealing(double dt)
{
    // 站在自家城堡范围内慢慢回血: 给"撤退"一个真正的意义
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead || u.hp >= u.maxHp)
            return;
        if (!nearCastle(u, m_castles[(int)u.team]))
            return;
        u.hp = std::min(u.maxHp, u.hp + kHealRate * dt);
    });
}

void WarScene::updateUnits(double dt)
{
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead) {
            setAction(u, "die");
            return;
        }
        u.atkCd -= dt;
        u.repathCd -= dt;

        // 0) 电脑方: 每单位推进自己的行为树 (思考节流在树里), 只下发 order
        if (u.ai)
            u.ai->tick(dt);

        // 1) 目标: 显式攻击目标优先; 驻守/移动时自动锁定警戒范围内的敌人
        Unit* target = nullptr;
        if (u.order == Order::AttackUnit) {
            target = findUnit(u.chaseId);
            if (!target || target->dead || target->hp <= 0 || target->team == u.team) {
                target = nullptr;
                u.chaseId = -1;
                u.order = Order::Guard;      // 目标没了 → 回守卫点
                u.path.clear();
                u.repathCd = 0;
            }
        } else if (!u.hold && u.order != Order::AttackCastle) {
            target = nearestEnemy(u, kAggro);   // hold = 站桩疗伤, 不回击
        }

        // 2) 目标在射程内 → 站定攻击
        if (target && inAttackRange(u, *target)) {
            faceTo(u, target->x);
            attackUnit(u, *target);
            return;
        }
        // 3) 有目标但不在射程 → 追过去
        if (target) {
            // 贴身追击: 大格 A* 只适合远距离, "走到对方邻格格心"会让近战永远停在
            // 64px 外, 而贴脸射程只有 36px —— 于是两人隔着一段距离互相干瞪眼。
            const double chase2 = kTile * 2.5;
            if (dist2(u.x, u.y, target->x, target->y) <= chase2 * chase2)
                stepToward(u, target->x, target->y, dt);
            else
                moveTo(u, approachCellFor(u, *target), dt);
            return;
        }
        // 4) 攻城
        if (u.order == Order::AttackCastle) {
            const int idx = (u.team == Team::Blue) ? 1 : 0;
            const Castle& c = m_castles[idx];
            if (nearCastle(u, c)) {
                attackCastle(u, idx);
                return;
            }
            moveTo(u, castleApproach(c, u), dt);
            return;
        }
        // 5) 回守卫点 / 走到移动目标
        const Cell goal = (u.order == Order::Move) ? u.moveTarget : u.guardCell;
        if (u.cell == goal) {
            if (u.order == Order::Move) {
                u.guardCell = goal;
                u.order = Order::Guard;
            }
            u.path.clear();
            setAction(u, "idle");
            return;
        }
        if (moveTo(u, goal, dt)) {
            if (u.order == Order::Move) {
                u.guardCell = goal;
                u.order = Order::Guard;
            }
            setAction(u, "idle");
        }
    });

    // 死亡在 JZSprite::advance 播完 die 后由完成回调标记 remove。
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (!u.dead && u.hp <= 0) {
            u.dead = true;
            u.path.clear();
            u.action.clear();
            setAction(u, "die");
            std::printf("[war] unit %d (%s %s) down\n",
                        u.id, teamName(u.team), unitName(u.kind));
            std::fflush(stdout);
        }
    });
    m_units.removeIf([](JZSprite& s) { return static_cast<Unit&>(s).remove; });

    if (m_selectedId >= 0 && !findUnit(m_selectedId))
        m_selectedId = -1;
}

void WarScene::updateCameraControl(double dt)
{
    const double s = 760.0 * dt;
    double dx = 0, dy = 0;
    if (isKeyDown(JZKey::Key_A) || isKeyDown(JZKey::Key_Left)) dx -= s;
    if (isKeyDown(JZKey::Key_D) || isKeyDown(JZKey::Key_Right)) dx += s;
    if (isKeyDown(JZKey::Key_W) || isKeyDown(JZKey::Key_Up)) dy -= s;
    if (isKeyDown(JZKey::Key_S) || isKeyDown(JZKey::Key_Down)) dy += s;
    if (dx != 0.0 || dy != 0.0)
        camera().move(dx, dy);
}

void WarScene::update(double dt)
{
    JZGameScene::update(dt);
    if (justPressed(JZKey::Key_R))
        resetBattle();
    if (justPressed(JZKey::Key_1)) recruit(Team::Blue, UnitKind::Sword);
    if (justPressed(JZKey::Key_2)) recruit(Team::Blue, UnitKind::Archer);
    if (justPressed(JZKey::Key_3)) recruit(Team::Blue, UnitKind::Knight);
    if (justPressed(JZKey::Key_T)) setAutoPilot(!m_autoPilot);

    m_elapsed += dt;
    m_units.advanceAnimations(dt);   // hit 帧事件在这里触发弓箭手发射
    updateArrows(dt);
    updateCameraControl(dt);

    if (!m_finished) {
        updateEconomy(dt);
        updateSpawning(dt);
        updateHealing(dt);
        updateUnits(dt);
    }
    m_particles.update(dt);

    if (!m_shotPath.empty() && !m_shotDone && m_elapsed >= 2.0) {
        JZImage img = grab();
        const bool ok = !img.isNull() && img.save(m_shotPath);
        std::printf("[war] shot %s -> %s (%dx%d)\n", ok ? "ok" : "FAIL",
                    m_shotPath.c_str(), img.width(), img.height());
        std::fflush(stdout);
        m_shotDone = true;
    }
}

void WarScene::renderBackground(JZPainter* p)
{
    p->fillRect(0, 0, width(), height(), JZColor(11, 15, 26));
    for (int y = 0; y < height(); y += 6) {
        const int a = (int)(16 * (1.0 - (double)y / height()));
        p->fillRect(0, y, width(), 2, JZColor(40, 70, 120, (uint8_t)a));
    }
}

void WarScene::outline(JZPainter* p, int col, int row,
                       const JZColor& color, int width) const
{
    const JZBody b = m_map.tileBody(col, row);
    p->setPen(JZPen(color, width));
    p->drawRect((int)b.x, (int)b.y, (int)b.w, (int)b.h);
}

void WarScene::drawCastle(JZPainter* p, const Castle& c) const
{
    const JZColor tint = teamColor(c.team);
    double cx = 0, cy = 0;
    for (const Cell& cell : c.cells) {
        outline(p, cell.first, cell.second, tint, 2);
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        cx += x; cy += y;
    }
    cx /= (double)c.cells.size();
    cy /= (double)c.cells.size();
    if (!c.art.isNull())
        p->drawPixmap(c.art, (int)(cx - 48), (int)(cy - 58), 96, 75);

    const int bw = 96;
    p->fillRect((int)(cx - bw / 2), (int)(cy - 58), bw, 6, JZColor(18, 24, 36));
    p->fillRect((int)(cx - bw / 2), (int)(cy - 58),
                (int)(bw * std::max(0, c.hp) / c.maxHp), 6, tint);
    JZFont f(13);
    p->setFont(f);
    p->setPen(JZPen(JZColor::White));
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %d  %dg", teamName(c.team),
                  std::max(0, c.hp), (int)c.gold);
    p->drawText((int)(cx - bw / 2), (int)(cy - 76), buf);
}

void WarScene::drawMine(JZPainter* p, const Mine& m) const
{
    double cx = 0, cy = 0;
    m_map.tileCenter(m.cell.first, m.cell.second, cx, cy);
    outline(p, m.cell.first, m.cell.second,
            m.owner >= 0 ? teamColor((Team)m.owner) : JZColor(150, 150, 160), 1);

    if (!m_mineArt.isNull())
        p->drawPixmap(m_mineArt, (int)(cx - 24), (int)(cy - 30), 48, 38);
    if (m.owner >= 0) {
        p->setPen(JZPen(teamColor((Team)m.owner), 2));
        p->drawRect((int)(cx - 26), (int)(cy - 30), 52, 40);
    }
    if (m.capture > 0.01) {
        p->fillRect((int)(cx - 16), (int)(cy + 16), 32, 3, JZColor(20, 26, 36));
        p->fillRect((int)(cx - 16), (int)(cy + 16),
                    (int)(32 * std::min(1.0, m.capture)), 3, JZColor(240, 220, 120));
    }
}

void WarScene::renderWorld(JZPainter* p)
{
    const JZBody view = visibleWorld();
    m_map.draw(p, view);
    m_roadMap.draw(p, view);
    m_seaMap.draw(p, view);
    for (const Mine& m : m_mines)
        drawMine(p, m);
    for (const Castle& c : m_castles)
        drawCastle(p, c);

    m_units.draw(p);
    m_units.forEach([&](JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.dead)
            return;
        if (!isWorldVisible(u.body(), 40))
            return;
        // 血条
        p->fillRect((int)(u.x - 18), (int)(u.y - 26), 36, 4, JZColor(16, 20, 30));
        p->fillRect((int)(u.x - 18), (int)(u.y - 26),
                    (int)(36 * std::max(0.0, u.hp) / u.maxHp), 4, teamColor(u.team));

        // 回血中: 头顶一个绿色小十字 (在自家城堡范围内且没满血)
        if (u.hp < u.maxHp && nearCastle(u, m_castles[(int)u.team])) {
            p->fillRect((int)u.x - 1, (int)u.y - 47, 3, 11, JZColor(90, 220, 120));
            p->fillRect((int)u.x - 5, (int)u.y - 43, 11, 3, JZColor(90, 220, 120));
        }

        if (u.id == m_selectedId) {
            p->setPen(JZPen(JZColor(255, 225, 120), 2));
            p->drawEllipse((int)(u.x - 22), (int)(u.y - 22), 44, 44);
            // 指令线: 让"下发指令"立刻看得见
            if (u.order != Order::Guard && u.pathGoal.first >= 0) {
                double gx = 0, gy = 0;
                m_map.tileCenter(u.pathGoal.first, u.pathGoal.second, gx, gy);
                p->setPen(JZPen(JZColor(255, 225, 120, 140), 1));
                p->drawLine((int)u.x, (int)u.y, (int)gx, (int)gy);
            }
        }
    });
    m_arrows.draw(p);   // 箭矢画在单位之上, 弧线飞行可见
    m_particles.draw(p, view);
}

JZRect WarScene::unitButtonRect(int index) const
{
    return JZRect(24 + index * 212, height() - 84, 200, 68);
}

JZRect WarScene::autopilotRect() const
{
    // 贴在底部招募栏右侧, 和三个招募按钮同一高度
    return JZRect(width() - 236, height() - 84, 212, 68);
}

JZRect WarScene::minimapRect() const
{
    return JZRect(width() - 236, 10, 226, 128);
}

JZPoint WarScene::minimapToWorld(const JZPoint& screen) const
{
    const JZRect r = minimapRect();
    const JZBody ext = mapExtent();
    const int pad = 5;
    const double iw = std::max(1, r.width() - pad * 2);
    const double ih = std::max(1, r.height() - pad * 2);
    const double nx = (screen.x() - (r.x() + pad)) / iw;
    const double ny = (screen.y() - (r.y() + pad)) / ih;
    return JZPoint((int)(nx * ext.w), (int)(ny * ext.h));
}

void WarScene::drawMinimap(JZPainter* p)
{
    const JZRect r = minimapRect();
    const JZBody ext = mapExtent();
    const int pad = 5;
    const int ix = r.x() + pad;
    const int iy = r.y() + pad;
    const int iw = r.width() - pad * 2;
    const int ih = r.height() - pad * 2;

    p->fillRoundRect(r.x(), r.y(), r.width(), r.height(), 8, JZColor(10, 15, 24, 225));
    p->setPen(JZPen(JZColor(70, 100, 150), 1));
    p->drawRoundRect(r.x(), r.y(), r.width(), r.height(), 8);
    p->fillRect(ix, iy, iw, ih, JZColor(28, 50, 36));

    const auto toM = [&](double wx, double wy, double& mx, double& my) {
        mx = ix + wx / ext.w * iw;
        my = iy + wy / ext.h * ih;
    };

    // 道路与河流: 逐格读语义层。格子尺寸必须按**小地图**尺寸算,
    // 不是世界砖尺寸 (否则每格画 64px, 整块面板糊成一团色块)。
    const double cellW = (double)iw / kCols;
    const double cellH = (double)ih / kRows;
    for (int r = 0; r < kRows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            const int id = m_terrain.tileAt(c, r);
            if (id != kSemRoad && id != kSemSea)
                continue;
            double wx = 0, wy = 0, mx = 0, my = 0;
            m_map.tileCenter(c, r, wx, wy);
            toM(wx, wy, mx, my);
            // 必须铺满整格并和邻格重叠 1px; 留 80% 会露出深绿背景, 就是绿色横竖线。
            int x0 = (int)std::floor(mx - cellW * 0.5);
            int y0 = (int)std::floor(my - cellH * 0.5);
            int x1 = (int)std::ceil(mx + cellW * 0.5) + 1;
            int y1 = (int)std::ceil(my + cellH * 0.5) + 1;
            x0 = std::max(x0, ix);
            y0 = std::max(y0, iy);
            x1 = std::min(x1, ix + iw);
            y1 = std::min(y1, iy + ih);
            if (x1 > x0 && y1 > y0)
                p->fillRect(x0, y0, x1 - x0, y1 - y0,
                            id == kSemSea ? JZColor(44, 90, 140) : JZColor(150, 120, 70));
        }
    }
    // 金矿
    for (const Mine& m : m_mines) {
        double cx = 0, cy = 0;
        m_map.tileCenter(m.cell.first, m.cell.second, cx, cy);
        double mx = 0, my = 0;
        toM(cx, cy, mx, my);
        p->fillRect((int)mx - 2, (int)my - 2, 5, 5,
                    m.owner >= 0 ? teamColor((Team)m.owner) : JZColor(235, 200, 90));
    }
    // 城堡
    for (const Castle& c : m_castles) {
        double cx = 0, cy = 0;
        for (const Cell& cell : c.cells) {
            double x = 0, y = 0;
            m_map.tileCenter(cell.first, cell.second, x, y);
            cx += x; cy += y;
        }
        cx /= (double)c.cells.size();
        cy /= (double)c.cells.size();
        double mx = 0, my = 0;
        toM(cx, cy, mx, my);
        p->fillRect((int)mx - 4, (int)my - 4, 9, 8, teamColor(c.team));
    }
    // 部队
    m_units.forEach([&](JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.dead)
            return;
        double mx = 0, my = 0;
        toM(u.x, u.y, mx, my);
        const bool sel = (u.id == m_selectedId);
        p->fillRect((int)mx - 1, (int)my - 1, sel ? 4 : 3, sel ? 4 : 3,
                    sel ? JZColor(255, 225, 120) : teamColor(u.team));
    });
    // 视口框
    const JZBody v = camera().visibleRect();
    double mx0 = 0, my0 = 0, mx1 = 0, my1 = 0;
    toM(v.x, v.y, mx0, my0);
    toM(v.x + v.w, v.y + v.h, mx1, my1);
    p->setPen(JZPen(JZColor(255, 255, 255, 190), 1));
    p->drawRect((int)mx0, (int)my0, (int)(mx1 - mx0), (int)(my1 - my0));

    JZFont f(11);
    p->setFont(f);
    p->setPen(JZPen(JZColor(150, 180, 220)));
    p->drawText(r.x() + 8, r.y() + 13, "MAP");
}

void WarScene::renderHud(JZPainter* p)
{
    JZFont small(14);
    JZFont title(18);

    // ---- 顶部信息面板 ----
    p->fillRoundRect(12, 10, 372, 84, 8, JZColor(12, 18, 30, 218));
    p->setPen(JZPen(JZColor(64, 86, 120), 1));
    p->drawRoundRect(12, 10, 372, 84, 8);

    p->setFont(title);
    p->setPen(JZPen(JZColor(232, 240, 255)));
    char titleBuf[96];
    std::snprintf(titleBuf, sizeof(titleBuf), "Tile War - random map  seed %u", m_seed);
    p->drawText(26, 18, titleBuf);

    p->setFont(small);
    char buf[160];
    const size_t blue = (size_t)unitCount(Team::Blue);
    const size_t red = (size_t)unitCount(Team::Red);
    std::snprintf(buf, sizeof(buf), "BLUE  gold %4d  units %2zu", (int)m_castles[0].gold, blue);
    p->setPen(JZPen(teamColor(Team::Blue)));
    p->drawText(26, 44, buf);
    std::snprintf(buf, sizeof(buf), "RED   gold %4d  units %2zu", (int)m_castles[1].gold, red);
    p->setPen(JZPen(teamColor(Team::Red)));
    p->drawText(26, 64, buf);

    // ---- 选中信息 ----
    if (Unit* sel = findUnit(m_selectedId)) {
        std::snprintf(buf, sizeof(buf), "%s  HP %d/%d  order %s",
                      unitName(sel->kind), (int)std::max(0.0, sel->hp),
                      (int)sel->maxHp, orderName(sel->order));
        p->setPen(JZPen(JZColor(255, 225, 120)));
        p->drawText(26, 84, buf);
    } else {
        p->setPen(JZPen(JZColor(150, 170, 200)));
        p->drawText(26, 84, "no unit selected");
    }

    // ---- 操作提示 ----
    p->setPen(JZPen(JZColor(150, 175, 210)));
    p->drawText(12, height() - 106,
                "R new map   1/2/3 recruit   T autopilot   click own unit = select   "
                "click ground = move   click enemy = attack   right click = cancel   "
                "WASD/arrows = pan");

    // ---- 底部招募栏 ----
    p->fillRoundRect(16, height() - 94, width() - 32, 88, 10, JZColor(18, 24, 38));
    for (int i = 0; i < 3; ++i) {
        const JZRect r = unitButtonRect(i);
        const int cost = unitCost((UnitKind)i);
        const bool afford = m_castles[0].gold >= cost;
        p->fillRect(r.x(), r.y(), r.width(), r.height(),
                    afford ? JZColor(30, 44, 68) : JZColor(26, 30, 40));
        p->setPen(JZPen(afford ? JZColor(96, 140, 200) : JZColor(60, 66, 80), 1));
        p->drawRect(r.x(), r.y(), r.width(), r.height());
        if (!m_unitIcons[i].isNull())
            p->drawPixmap(m_unitIcons[i], r.x() + 4, r.y() + 6, 54, 54);
        p->setFont(small);
        p->setPen(JZPen(afford ? JZColor::White : JZColor(120, 128, 145)));
        p->drawText(r.x() + 64, r.y() + 14, unitName((UnitKind)i));
        char tip[64];
        std::snprintf(tip, sizeof(tip), "%d gold   key %d", cost, i + 1);
        p->setPen(JZPen(afford ? JZColor(235, 205, 120) : JZColor(110, 110, 120)));
        p->drawText(r.x() + 64, r.y() + 40, tip);
    }

    // ---- 托管开关 (蓝方交给 AI, 和红方同一套行为树) ----
    {
        const JZRect r = autopilotRect();
        p->fillRect(r.x(), r.y(), r.width(), r.height(),
                    m_autoPilot ? JZColor(30, 84, 56) : JZColor(30, 38, 52));
        p->setPen(JZPen(m_autoPilot ? JZColor(96, 220, 140) : JZColor(90, 100, 120), 1));
        p->drawRect(r.x(), r.y(), r.width(), r.height());
        p->setFont(small);
        p->setPen(JZPen(m_autoPilot ? JZColor(150, 240, 180) : JZColor::White));
        p->drawText(r.x() + 16, r.y() + 16, m_autoPilot ? "AUTOPILOT ON" : "AUTOPILOT OFF");
        p->setPen(JZPen(JZColor(150, 170, 200)));
        p->drawText(r.x() + 16, r.y() + 42, "delegate blue to AI   key T");
    }

    drawMinimap(p);

    if (m_finished) {
        p->fillRect(width() / 2 - 180, height() / 2 - 46, 360, 92,
                    JZColor(8, 12, 22, 220));
        p->setPen(JZPen(teamColor(m_winner), 2));
        p->drawRect(width() / 2 - 180, height() / 2 - 46, 360, 92);
        JZFont big(28);
        p->setFont(big);
        p->setPen(JZPen(JZColor::White));
        char win[64];
        std::snprintf(win, sizeof(win), "%s VICTORY", teamName(m_winner));
        p->drawText(width() / 2 - 120, height() / 2 - 22, win);
        p->setFont(small);
        p->drawText(width() / 2 - 120, height() / 2 + 14, "Press R to restart");
    }
}

void WarScene::sceneMousePressEvent(JZSceneMouseEvent* event)
{
    if (!event)
        return;

    if (event->button == JZMouseEvent::RightButton) {
        m_selectedId = -1;
        return;
    }
    if (event->button != JZMouseEvent::LeftButton)
        return;

    const JZPoint sp = event->screenPos;
    const JZPoint wp = event->scenePos;

    // 1) 底部招募按钮
    for (int i = 0; i < 3; ++i) {
        const JZRect r = unitButtonRect(i);
        if (sp.x() >= r.x() && sp.x() < r.x() + r.width() &&
            sp.y() >= r.y() && sp.y() < r.y() + r.height()) {
            recruit(Team::Blue, (UnitKind)i);
            return;
        }
    }

    // 1.5) 托管开关
    {
        const JZRect r = autopilotRect();
        if (sp.x() >= r.x() && sp.x() < r.x() + r.width() &&
            sp.y() >= r.y() && sp.y() < r.y() + r.height()) {
            setAutoPilot(!m_autoPilot);
            return;
        }
    }

    // 2) 小地图: 点击/拖动跳转
    const JZRect mm = minimapRect();
    if (sp.x() >= mm.x() && sp.x() < mm.x() + mm.width() &&
        sp.y() >= mm.y() && sp.y() < mm.y() + mm.height()) {
        const JZPoint w = minimapToWorld(sp);
        camera().setPosition(w.x(), w.y());
        m_minimapDrag = true;
        return;
    }

    // 3) 点自己的部队 → 选中
    if (Unit* own = unitAt(wp.x(), wp.y(), (int)Team::Blue)) {
        m_selectedId = own->id;
        return;
    }
    if (m_selectedId < 0)
        return;
    Unit* sel = findUnit(m_selectedId);
    if (!sel || sel->dead) {
        m_selectedId = -1;
        return;
    }

    // 托管中: 蓝方的行动由行为树全权决定, 手动指令一律忽略 (仍可选中查看)
    if (m_autoPilot && sel->team == Team::Blue)
        return;

    // 4) 点敌人 → 攻击
    if (Unit* enemy = unitAt(wp.x(), wp.y(), (int)Team::Red)) {
        orderAttackUnit(*sel, enemy->id);
        return;
    }

    // 5) 点敌城 → 攻城; 点地面 → 移动
    int col = 0, row = 0;
    if (!m_map.cellAtWorld(wp.x(), wp.y(), col, row))
        return;
    for (int i = 0; i < (int)m_castles.size(); ++i) {
        if (m_castles[i].team != Team::Red)
            continue;
        for (const Cell& c : m_castles[i].cells) {
            if (c.first == col && c.second == row) {
                orderAttackCastle(*sel, i);
                return;
            }
        }
    }
    if (walkableAt(col, row))
        orderMove(*sel, {col, row});
}

void WarScene::sceneMouseMoveEvent(JZSceneMouseEvent* event)
{
    if (!event || !m_minimapDrag)
        return;
    const uint32_t leftMask = (uint32_t)1u << (int)JZMouseEvent::LeftButton;
    if ((event->buttons & leftMask) == 0) {
        m_minimapDrag = false;
        return;
    }
    const JZPoint w = minimapToWorld(event->screenPos);
    camera().setPosition(w.x(), w.y());
}

std::string WarScene::debugText() const
{
    int owned[2] = {0, 0};
    for (const Mine& m : m_mines)
        if (m.owner >= 0 && m.owner < 2)
            ++owned[m.owner];
    char buf[224];
    std::snprintf(buf, sizeof(buf),
                  "\nSeed %u  bridges %zu  Units %zu  Castle %d/%d  Mine %d/%d  Cam %.0f,%.0f",
                  m_seed, m_bridgeRows.size(), m_units.size(),
                  std::max(0, m_castles[1].hp), std::max(0, m_castles[0].hp),
                  owned[0], owned[1], camera().x(), camera().y());
    return JZGameScene::debugText() + buf;
}
