#include "hex_scene.h"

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

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace {
// 把一套动作集里的 clip 纹理换成染色版 (动画帧矩形不变, 只是图集换了)。
std::shared_ptr<const JZSpriteActionSet> tintActions(
    const std::shared_ptr<const JZSpriteActionSet>& src, const JZPixmap& tex)
{
    if (!src || tex.isNull())
        return src;
    JZSpriteActionSet out;
    for (const std::string& name : src->names()) {
        const JZSpriteAction* a = src->find(name);
        if (!a)
            continue;
        JZSpriteAction copy = *a;
        if (copy.clip) {
            JZAnimClip c = *copy.clip;
            c.texture = tex;
            copy.clip.reset(new JZAnimClip(c));
        }
        out.add(copy);
    }
    return std::shared_ptr<const JZSpriteActionSet>(new JZSpriteActionSet(out));
}

const int kTw = 38;
const int kTh = 44;
const int kCols = 40;          // 18 -> 40: 大地图 (需要相机滚动)
const int kRows = 26;          // 12 -> 26
const int kCastleHp = 300;
const int kMaxUnits = 20;
const double kAggro = 5.0 * kTw;      // 警戒半径 (世界像素)
const double kBaseIncome = 4.0;       // 城堡基础收入 /秒
const double kMineIncome = 2.5;       // 每座金矿 /秒
const double kStartGold = 150.0;
const double kRedSpawnInterval = 2.2;

const int kCostSword = 30;
const int kCostArcher = 45;
const int kCostKnight = 70;

JZColor teamColor(HexScene::Team team)
{
    return team == HexScene::Team::Blue
        ? JZColor(90, 170, 255) : JZColor(255, 110, 110);
}

const char* teamName(HexScene::Team team)
{
    return team == HexScene::Team::Blue ? "BLUE" : "RED";
}

const char* unitName(HexScene::UnitKind kind)
{
    switch (kind) {
    case HexScene::UnitKind::Sword:  return "Sword";
    case HexScene::UnitKind::Archer: return "Archer";
    default:                         return "Knight";
    }
}

const char* unitResName(HexScene::UnitKind kind)
{
    switch (kind) {
    case HexScene::UnitKind::Sword:  return "sword";
    case HexScene::UnitKind::Archer: return "archer";
    default:                         return "knight";
    }
}

const char* orderName(HexScene::Order order)
{
    switch (order) {
    case HexScene::Order::Move:         return "Move";
    case HexScene::Order::AttackUnit:   return "Attack";
    case HexScene::Order::AttackCastle: return "Siege";
    default:                            return "Guard";
    }
}

int unitCost(HexScene::UnitKind kind)
{
    switch (kind) {
    case HexScene::UnitKind::Sword:  return kCostSword;
    case HexScene::UnitKind::Archer: return kCostArcher;
    default:                         return kCostKnight;
    }
}

double unitHp(HexScene::UnitKind kind)
{
    switch (kind) {
    case HexScene::UnitKind::Sword:  return 120;
    case HexScene::UnitKind::Archer: return 80;
    default:                         return 180;
    }
}

double unitDamage(HexScene::UnitKind kind)
{
    switch (kind) {
    case HexScene::UnitKind::Sword:  return 16;
    case HexScene::UnitKind::Archer: return 12;
    default:                         return 22;
    }
}

double unitRange(HexScene::UnitKind kind)
{
    switch (kind) {
    case HexScene::UnitKind::Sword:  return kTw * 1.5;
    case HexScene::UnitKind::Archer: return kTw * 3.4;
    default:                         return kTw * 1.7;
    }
}

double unitSpeed(HexScene::UnitKind kind)
{
    switch (kind) {
    case HexScene::UnitKind::Sword:  return 58;
    case HexScene::UnitKind::Archer: return 48;
    default:                         return 74;
    }
}

int unitIndex(HexScene::UnitKind kind)
{
    return (int)kind < 0 || (int)kind >= 3 ? 0 : (int)kind;
}
}

void HexScene::enter(JZGameView* view)
{
    JZGameScene::enter(view);
    setFocus();
    buildAtlas();
    buildMap();
    loadResources();
    camera().setWorldBounds(mapExtent());
    camera().setZoom(1.0);
    resetBattle();
    startLoop();
}

void HexScene::buildAtlas()
{
    JZImage img = JZImage::create(kTw * 4, kTh);
    {
    JZPainter p(img);
    p.fillRect(0, 0, kTw * 4, kTh, JZColor(0, 0, 0, 0));
    for (int i = 0; i < 4; ++i) {
        const bool pointy = i < 2;
        const JZColor fill = (i % 2 == 0) ? JZColor(70, 152, 88) : JZColor(48, 110, 186);
        const double ox = i * kTw + kTw * 0.5;
        const double cy = kTh * 0.5;
        const double hw = kTw * 0.5;
        const double hh = kTh * 0.5;
        JZPainterPath path;
        if (pointy) {
            path.moveTo(ox, cy - hh);
            path.lineTo(ox + hw, cy - hh * 0.5);
            path.lineTo(ox + hw, cy + hh * 0.5);
            path.lineTo(ox, cy + hh);
            path.lineTo(ox - hw, cy + hh * 0.5);
            path.lineTo(ox - hw, cy - hh * 0.5);
        } else {
            path.moveTo(ox - hw, cy);
            path.lineTo(ox - hw * 0.5, cy - hh);
            path.lineTo(ox + hw * 0.5, cy - hh);
            path.lineTo(ox + hw, cy);
            path.lineTo(ox + hw * 0.5, cy + hh);
            path.lineTo(ox - hw * 0.5, cy + hh);
        }
        path.closeSubpath();
        p.setBrush(JZBrush(fill));
        p.fillPath(path);
        p.setPen(JZPen(JZColor(18, 36, 28), 1));
        p.drawPath(path);
    }
    }
    m_atlas = JZPixmap::fromImage(img);
    m_tileset = JZTileset(m_atlas, kTw, kTh);
}

JZBody HexScene::mapExtent() const
{
    return JZBody(0, 0, kCols * kTw + kTw * 0.5,
                  (kRows - 1) * 0.75 * kTh + kTh);
}

bool HexScene::inMap(int c, int r) const
{
    return c >= 0 && r >= 0 && c < kCols && r < kRows;
}

std::vector<HexScene::Cell> HexScene::footprint(int anchorC, int anchorR) const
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

void HexScene::buildMap()
{
    m_map.setTileset(m_tileset);
    m_map.setGrid(JZTileMap::Grid::HexPointy, JZTileMap::HexOffset::Odd);

    std::vector<int> tiles((size_t)kCols * kRows, 0);
    const auto put = [&](int c, int r, int id) {
        if (inMap(c, r))
            tiles[(size_t)r * kCols + c] = id;
    };

    // 纵贯地图的河 (两列), 四座桥
    for (int r = 0; r < kRows; ++r) {
        put(19, r, 1);
        put(20, r, 1);
    }
    for (int r : {7, 8, 17, 18}) {
        put(19, r, 0);
        put(20, r, 0);
    }
    // 零散的水塘 (不可走的障碍)
    for (const auto& c : {std::make_pair(6, 11), std::make_pair(7, 11),
                          std::make_pair(6, 12), std::make_pair(33, 14),
                          std::make_pair(34, 14), std::make_pair(34, 13)})
        put(c.first, c.second, 1);

    // 城堡 (各占 2x2 格)
    m_castles.clear();
    Castle blue;
    blue.team = Team::Blue;
    blue.cells = footprint(2, kRows - 4);
    Castle red;
    red.team = Team::Red;
    red.cells = footprint(kCols - 4, 2);
    for (const Castle* c : {&blue, &red})
        for (const Cell& cell : c->cells)
            put(cell.first, cell.second, 0);
    m_castles.push_back(blue);
    m_castles.push_back(red);

    // 金矿 (资源建筑): 四方各一座, 谁先派兵站到旁边归谁
    m_mines.clear();
    for (const auto& mc : {std::make_pair(10, 6), std::make_pair(29, 19),
                           std::make_pair(10, 19), std::make_pair(29, 6)}) {
        Mine m;
        m.cell = mc;
        m.owner = -1;
        m.capture = 0;
        put(mc.first, mc.second, 0);
        m_mines.push_back(m);
    }

    m_map.setTiles(kCols, kRows, std::move(tiles));
    m_map.setSolid(0, false);
}

void HexScene::loadResources()
{
    JZGameResourceManager* res = JZGameResourceManager::instance();
    res->setBaseDir(jzApp->applicationDirPath());
    res->loadManifest("hex_assets/manifest.json");

    // 蓝色一套素材, 红队由色相旋转染色得到 (约 140°: 蓝 -> 红)
    const double kRedHue = 140.0;
    m_castleArt[0] = res->pixmap("castle_blue");
    m_castleArt[1] = res->pixmapTinted("castle_blue", kRedHue);
    for (int i = 0; i < 3; ++i) {
        const char* name = unitResName((UnitKind)i);
        m_unitIcons[i] = res->pixmap(std::string("unit_") + name);
        auto blueActions = res->actions(name);
        m_unitActions[0][i] = blueActions;
        m_unitActions[1][i] = tintActions(
            blueActions, res->pixmapTinted(std::string(name) + "_sheet", kRedHue));
    }
    for (int i = 0; i < 2; ++i)
        m_castles[i].art = m_castleArt[i];
}

void HexScene::resetBattle()
{
    m_units.clear();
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

bool HexScene::castleOccupies(int col, int row) const
{
    for (const Castle& c : m_castles)
        for (const Cell& cell : c.cells)
            if (cell.first == col && cell.second == row)
                return true;
    return false;
}

bool HexScene::mineOccupies(int col, int row) const
{
    for (const Mine& m : m_mines)
        if (m.cell.first == col && m.cell.second == row)
            return true;
    return false;
}

bool HexScene::walkableAt(int col, int row) const
{
    if (!inMap(col, row))
        return false;
    const int id = m_map.tileAt(col, row);
    return (id < 0 || !m_map.isSolidId(id)) &&
           !castleOccupies(col, row) && !mineOccupies(col, row);
}

HexScene::Cell HexScene::spawnCell(const Castle& c) const
{
    // 优先找一个"附近没有单位"的空格, 避免一群人叠在同一个出生点
    Cell fallback{-1, -1};
    for (const Cell& base : c.cells) {
        for (int dir = 0; dir < 6; ++dir) {
            int nc = 0, nr = 0;
            m_map.hexNeighbor(base.first, base.second, dir, nc, nr);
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

HexScene::Cell HexScene::castleApproach(const Castle& c, const Unit& u) const
{
    Cell best{-1, -1};
    double bestD = 1e100;
    for (const Cell& base : c.cells) {
        for (int dir = 0; dir < 6; ++dir) {
            int nc = 0, nr = 0;
            m_map.hexNeighbor(base.first, base.second, dir, nc, nr);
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

HexScene::Unit* HexScene::findUnit(int id)
{
    Unit* found = nullptr;
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.id == id)
            found = &u;
    });
    return found;
}

HexScene::Unit* HexScene::unitAt(double x, double y, int team)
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

HexScene::Unit* HexScene::nearestEnemy(const Unit& u, double maxDist)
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

int HexScene::unitCount(Team team) const
{
    int n = 0;
    m_units.forEach([&](const JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.team == team && !u.dead)
            ++n;
    });
    return n;
}

int HexScene::mineOwnerAt(int c, int r) const
{
    for (const Mine& m : m_mines)
        if (m.cell.first == c && m.cell.second == r)
            return m.owner;
    return -1;
}

void HexScene::setAction(Unit& u, const std::string& name)
{
    if (u.action == name)
        return;
    if (u.playAction(name))
        u.action = name;
}

void HexScene::repathTo(Unit& u, Cell goal)
{
    JZTilePathFinder::Options opt;
    opt.walkable = [this](int c, int r, int) { return walkableAt(c, r); };
    JZTilePathFinder finder(m_map, opt);
    std::vector<Cell> path;
    u.pathGoal = goal;
    u.repathCd = 0.7;
    if (!finder.find(u.cell.first, u.cell.second, goal.first, goal.second, path)) {
        u.path.clear();
        u.pathIndex = 0;
        u.repathCd = 0.9;      // 失败也别每帧重算
        return;
    }
    u.path = std::move(path);
    u.pathIndex = u.path.size() > 1 ? 1 : 0;
}

void HexScene::faceTo(Unit& u, double tx)
{
    if (std::abs(tx - u.x) > 1.0)
        u.faceLeft = tx < u.x;
    u.flipX = u.faceLeft;
}

bool HexScene::moveTo(Unit& u, Cell goal, double dt)
{
    if (u.cell == goal)
        return true;
    if (u.repathCd <= 0 || u.path.empty() || u.pathGoal != goal ||
        u.pathIndex >= u.path.size()) {
        repathTo(u, goal);
        if (u.path.empty() || u.pathIndex >= u.path.size()) {
            setAction(u, "idle");
            return false;
        }
    }

    setAction(u, "move");
    const Cell next = u.path[u.pathIndex];
    double tx = 0, ty = 0;
    m_map.tileCenter(next.first, next.second, tx, ty);
    const double dx = tx - u.x, dy = ty - u.y;
    faceTo(u, tx);
    const double d = std::sqrt(dx * dx + dy * dy);
    const double step = unitSpeed(u.kind) * dt;
    if (d <= step + 2.0) {
        u.x = tx;
        u.y = ty;
        u.cell = next;
        ++u.pathIndex;
        if (u.pathIndex >= u.path.size())
            return true;
    } else {
        u.x += dx / d * step;
        u.y += dy / d * step;
    }
    return false;
}

bool HexScene::inAttackRange(const Unit& u, const Unit& v) const
{
    const double dx = v.x - u.x, dy = v.y - u.y;
    return dx * dx + dy * dy <= unitRange(u.kind) * unitRange(u.kind);
}

void HexScene::attackUnit(Unit& u, Unit& v)
{
    if (u.atkCd <= 0) {
        u.targetId = v.id;
        u.targetCastle = -1;
        u.action.clear();          // 允许同一动作重播
        setAction(u, "attack");
        u.atkCd = 0.9;
    } else if (u.action != "attack" || !u.isAnimPlaying()) {
        setAction(u, "idle");
    }
}

bool HexScene::nearCastle(const Unit& u, const Castle& c) const
{
    for (const Cell& cell : c.cells) {
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        const double dx = x - u.x, dy = y - u.y;
        if (dx * dx + dy * dy < (kTw * 1.7) * (kTw * 1.7))
            return true;
    }
    return false;
}

void HexScene::attackCastle(Unit& u, int castleIndex)
{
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

void HexScene::orderMove(Unit& u, Cell goal)
{
    u.order = Order::Move;
    u.moveTarget = goal;
    u.chaseId = -1;
    u.targetCastle = -1;
    u.path.clear();
    u.pathIndex = 0;
    u.pathGoal = Cell(-1, -1);
    u.repathCd = 0;
}

void HexScene::orderAttackUnit(Unit& u, int targetId)
{
    u.order = Order::AttackUnit;
    u.chaseId = targetId;
    u.targetCastle = -1;
    u.path.clear();
    u.pathIndex = 0;
    u.pathGoal = Cell(-1, -1);
    u.repathCd = 0;
}

void HexScene::orderAttackCastle(Unit& u, int castleIndex)
{
    u.order = Order::AttackCastle;
    u.targetCastle = castleIndex;
    u.chaseId = -1;
    u.path.clear();
    u.pathIndex = 0;
    u.pathGoal = Cell(-1, -1);
    u.repathCd = 0;
}

void HexScene::onUnitEvent(int id, const std::string& event)
{
    if (event != "hit")
        return;
    Unit* attacker = findUnit(id);
    if (!attacker)
        return;
    if (attacker->targetId >= 0) {
        Unit* victim = findUnit(attacker->targetId);
        if (victim && !victim->dead)
            victim->hp -= unitDamage(attacker->kind);
    } else if (attacker->targetCastle >= 0 &&
               attacker->targetCastle < (int)m_castles.size()) {
        Castle& c = m_castles[attacker->targetCastle];
        c.hp -= (int)unitDamage(attacker->kind);
        if (c.hp <= 0) {
            c.hp = 0;
            m_finished = true;
            m_winner = attacker->team;
            std::printf("[hex] VICTORY %s\n", teamName(m_winner));
            std::fflush(stdout);
        }
    }
    attacker->targetId = -1;
    attacker->targetCastle = -1;
}

void HexScene::onUnitFinished(int id, const std::string& action)
{
    if (action != "die")
        return;
    Unit* u = findUnit(id);
    if (u)
        u->remove = true;
}

HexScene::Unit* HexScene::spawnUnitAt(Team team, UnitKind kind, Cell cell)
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
    setAction(u, "idle");
    return &u;
}

bool HexScene::recruit(Team team, UnitKind kind, bool free)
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
    std::printf("[hex] recruit %s %s  gold=%.0f  units=%d\n",
                teamName(team), unitName(kind), c.gold, unitCount(team));
    std::fflush(stdout);
    return true;
}

void HexScene::spawnInitialGuards()
{
    // 中线两座桥头各放 2 个驻守单位 (免费): 不操作也能看到
    // "原地驻守 -> 自动发现敌人 -> 追过去打 -> 打回守卫点" 的完整流程。
    static const Cell kBlueGuards[2] = {{18, 8}, {18, 17}};
    static const Cell kRedGuards[2] = {{21, 8}, {21, 17}};
    for (const Cell& c : kBlueGuards) {
        if (walkableAt(c.first, c.second))
            spawnUnitAt(Team::Blue, UnitKind::Sword, c);
    }
    // 红方用弓手: 和蓝方剑士对打时蓝方能活下来 → 打完走回守卫点, 演示"返回"
    for (const Cell& c : kRedGuards) {
        if (walkableAt(c.first, c.second))
            spawnUnitAt(Team::Red, UnitKind::Archer, c);
    }
}

void HexScene::updateEconomy(double dt)
{
    for (Castle& c : m_castles)
        c.gold += kBaseIncome * dt;

    for (Mine& m : m_mines) {
        // 谁有单位站在相邻格 (六边形距离 <= 1), 就算谁在占领
        int t = -1;
        m_units.forEach([&](JZSprite& s) {
            const Unit& u = static_cast<const Unit&>(s);
            if (t >= 0 || u.dead)
                return;
            int q1 = 0, r1 = 0, q2 = 0, r2 = 0;
            m_map.hexToAxial(m.cell.first, m.cell.second, q1, r1);
            m_map.hexToAxial(u.cell.first, u.cell.second, q2, r2);
            const int dq = q1 - q2, dr = r1 - r2;
            const int dist = (std::abs(dq) + std::abs(dr) + std::abs(dq + dr)) / 2;
            if (dist <= 1)
                t = (int)u.team;
        });

        if (t >= 0 && m.owner != t) {
            m.capture += dt;
            if (m.capture >= 1.0) {
                m.owner = t;
                m.capture = 0;
                std::printf("[hex] mine (%d,%d) -> %s\n",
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

void HexScene::updateSpawning(double dt)
{
    if (m_finished)
        return;
    Castle& red = m_castles[(int)Team::Red];
    red.spawnTimer += dt;
    if (red.spawnTimer < kRedSpawnInterval)
        return;
    if (unitCount(Team::Red) >= 12)
        return;
    red.spawnTimer = 0;

    UnitKind kind = UnitKind::Sword;
    if (red.gold >= kCostKnight && ((int)(m_elapsed * 2.0) % 3 == 0))
        kind = UnitKind::Knight;
    else if (red.gold >= kCostArcher)
        kind = UnitKind::Archer;
    recruit(Team::Red, kind);
}

void HexScene::updateUnits(double dt)
{
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead) {
            setAction(u, "die");
            return;
        }
        u.atkCd -= dt;
        u.repathCd -= dt;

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
        } else if (u.order != Order::AttackCastle) {
            target = nearestEnemy(u, kAggro);
        }

        // 2) 目标在射程内 → 站定攻击
        if (target && inAttackRange(u, *target)) {
            faceTo(u, target->x);
            attackUnit(u, *target);
            return;
        }
        // 3) 有目标但不在射程 → 追过去
        if (target) {
            moveTo(u, target->cell, dt);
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
            std::printf("[hex] unit %d (%s %s) down\n",
                        u.id, teamName(u.team), unitName(u.kind));
            std::fflush(stdout);
        }
    });
    m_units.removeIf([](JZSprite& s) { return static_cast<Unit&>(s).remove; });

    if (m_selectedId >= 0 && !findUnit(m_selectedId))
        m_selectedId = -1;
}

void HexScene::updateCameraControl(double dt)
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

void HexScene::update(double dt)
{
    JZGameScene::update(dt);
    if (justPressed(JZKey::Key_R))
        resetBattle();
    if (justPressed(JZKey::Key_1)) recruit(Team::Blue, UnitKind::Sword);
    if (justPressed(JZKey::Key_2)) recruit(Team::Blue, UnitKind::Archer);
    if (justPressed(JZKey::Key_3)) recruit(Team::Blue, UnitKind::Knight);

    m_elapsed += dt;
    m_units.advanceAnimations(dt);
    updateCameraControl(dt);

    if (!m_finished) {
        updateEconomy(dt);
        updateSpawning(dt);
        updateUnits(dt);
    }
}

void HexScene::renderBackground(JZPainter* p)
{
    p->fillRect(0, 0, width(), height(), JZColor(11, 15, 26));
    for (int y = 0; y < height(); y += 6) {
        const int a = (int)(16 * (1.0 - (double)y / height()));
        p->fillRect(0, y, width(), 2, JZColor(40, 70, 120, (uint8_t)a));
    }
}

void HexScene::outline(JZPainter* p, int col, int row,
                       const JZColor& color, int width) const
{
    double v[6][2];
    m_map.hexVertices(col, row, v);
    JZPainterPath path;
    path.moveTo(v[0][0], v[0][1]);
    for (int i = 1; i < 6; ++i)
        path.lineTo(v[i][0], v[i][1]);
    path.closeSubpath();
    p->setPen(JZPen(color, width));
    p->drawPath(path);
}

void HexScene::drawCastle(JZPainter* p, const Castle& c) const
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
        p->drawPixmap(c.art, (int)(cx - 44), (int)(cy - 50), 88, 88);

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

void HexScene::drawMine(JZPainter* p, const Mine& m) const
{
    double cx = 0, cy = 0;
    m_map.tileCenter(m.cell.first, m.cell.second, cx, cy);
    outline(p, m.cell.first, m.cell.second,
            m.owner >= 0 ? teamColor((Team)m.owner) : JZColor(150, 150, 160), 1);

    p->fillEllipse((int)(cx - 14), (int)(cy - 14), 28, 28, JZColor(120, 92, 40));
    p->setPen(JZPen(JZColor(235, 200, 90), 2));
    p->drawEllipse((int)(cx - 14), (int)(cy - 14), 28, 28);
    JZFont f(13);
    p->setFont(f);
    p->setPen(JZPen(JZColor(255, 235, 150)));
    p->drawText((int)(cx - 5), (int)(cy - 8), "G");
    if (m.owner >= 0) {
        p->setPen(JZPen(teamColor((Team)m.owner), 2));
        p->drawEllipse((int)(cx - 19), (int)(cy - 19), 38, 38);
    }
    if (m.capture > 0.01) {
        p->fillRect((int)(cx - 16), (int)(cy + 16), 32, 3, JZColor(20, 26, 36));
        p->fillRect((int)(cx - 16), (int)(cy + 16),
                    (int)(32 * std::min(1.0, m.capture)), 3, JZColor(240, 220, 120));
    }
}

void HexScene::renderWorld(JZPainter* p)
{
    const JZBody view = visibleWorld();
    m_map.draw(p, view);
    for (const Mine& m : m_mines)
        drawMine(p, m);
    for (const Castle& c : m_castles)
        drawCastle(p, c);

    m_units.draw(p);
    m_units.forEach([&](JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.dead)
            return;
        if (!isVisible(u.body(), 40))
            return;
        // 血条
        p->fillRect((int)(u.x - 18), (int)(u.y - 26), 36, 4, JZColor(16, 20, 30));
        p->fillRect((int)(u.x - 18), (int)(u.y - 26),
                    (int)(36 * std::max(0.0, u.hp) / u.maxHp), 4, teamColor(u.team));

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
}

JZRect HexScene::unitButtonRect(int index) const
{
    return JZRect(24 + index * 212, height() - 84, 200, 68);
}

JZRect HexScene::minimapRect() const
{
    return JZRect(width() - 236, 10, 226, 128);
}

JZPoint HexScene::minimapToWorld(const JZPoint& screen) const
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

void HexScene::drawMinimap(JZPainter* p)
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

    // 河
    {
        double x0 = 19 * kTw, x1 = 21 * kTw;
        double mx0 = 0, my0 = 0, mx1 = 0, my1 = 0;
        toM(x0, 0, mx0, my0);
        toM(x1, ext.h, mx1, my1);
        p->fillRect((int)mx0, (int)my0, (int)(mx1 - mx0), (int)(my1 - my0),
                    JZColor(44, 90, 140));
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

void HexScene::renderHud(JZPainter* p)
{
    JZFont small(14);
    JZFont title(18);

    // ---- 顶部信息面板 ----
    p->fillRoundRect(12, 10, 372, 84, 8, JZColor(12, 18, 30, 218));
    p->setPen(JZPen(JZColor(64, 86, 120), 1));
    p->drawRoundRect(12, 10, 372, 84, 8);

    p->setFont(title);
    p->setPen(JZPen(JZColor(232, 240, 255)));
    p->drawText(26, 18, "Hex War - 率土-like sandbox");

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
                "1/2/3 recruit   click own unit = select   click ground = move   "
                "click enemy = attack   right click = cancel   WASD/arrows = pan");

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

void HexScene::sceneMousePressEvent(JZSceneMouseEvent* event)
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

void HexScene::sceneMouseMoveEvent(JZSceneMouseEvent* event)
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

std::string HexScene::debugText() const
{
    char buf[192];
    std::snprintf(buf, sizeof(buf),
                  "\nUnits %zu  Castle %d/%d  Mine %d/%d  Cam %.0f,%.0f",
                  m_units.size(), std::max(0, m_castles[1].hp),
                  std::max(0, m_castles[0].hp),
                  mineOwnerAt(10, 6) >= 0 ? 1 : 0,
                  mineOwnerAt(29, 19) >= 0 ? 1 : 0,
                  camera().x(), camera().y());
    return JZGameScene::debugText() + buf;
}
