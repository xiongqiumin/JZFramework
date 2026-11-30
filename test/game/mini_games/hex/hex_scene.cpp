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
const int kCols = 18;
const int kRows = 12;
const int kCastleHp = 300;
const int kMaxUnits = 12;
const double kSpawnBlue = 2.0;
const double kSpawnRed = 2.3;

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
    // 相机常驻: 不定位就是恒等变换 (世界==屏幕), 所以这里什么都不用关。
    buildAtlas();
    buildMap();
    loadResources();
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

std::vector<HexScene::Cell> HexScene::footprint(int anchorC, int anchorR) const
{
    static const int kShape[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    std::vector<Cell> out;
    for (const auto& d : kShape) {
        const int c = anchorC + d[0];
        const int r = anchorR + d[1];
        if (c >= 0 && c < kCols && r >= 0 && r < kRows)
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
        if (c >= 0 && c < kCols && r >= 0 && r < kRows)
            tiles[(size_t)r * kCols + c] = id;
    };
    for (int r = 0; r < kRows; ++r) {
        if (r == 5 || r == 6)
            continue;
        put(8, r, 1);
        put(9, r, 1);
    }
    for (int c = 4; c <= 6; ++c) put(c, 4, 1);
    for (int c = 11; c <= 13; ++c) put(c, 7, 1);

    m_castles.clear();
    Castle blue;
    blue.team = Team::Blue;
    blue.cells = footprint(1, kRows - 3);
    Castle red;
    red.team = Team::Red;
    red.cells = footprint(kCols - 3, 1);
    for (const Castle& c : {blue, red})
        for (const Cell& cell : c.cells)
            put(cell.first, cell.second, 0);
    m_castles.push_back(blue);
    m_castles.push_back(red);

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
    m_nextId = 1;
    m_elapsed = 0;
    m_finished = false;
    m_winner = Team::Blue;
    for (Castle& c : m_castles) {
        c.hp = c.maxHp = kCastleHp;
        c.spawnTimer = 0.5;
    }
}

bool HexScene::castleOccupies(int col, int row) const
{
    for (const Castle& c : m_castles)
        for (const Cell& cell : c.cells)
            if (cell.first == col && cell.second == row)
                return true;
    return false;
}

bool HexScene::walkableAt(int col, int row) const
{
    if (col < 0 || row < 0 || col >= kCols || row >= kRows)
        return false;
    const int id = m_map.tileAt(col, row);
    return (id < 0 || !m_map.isSolidId(id)) && !castleOccupies(col, row);
}

HexScene::Cell HexScene::spawnCell(const Castle& c) const
{
    for (const Cell& base : c.cells) {
        for (int dir = 0; dir < 6; ++dir) {
            int nc = 0, nr = 0;
            m_map.hexNeighbor(base.first, base.second, dir, nc, nr);
            if (walkableAt(nc, nr))
                return {nc, nr};
        }
    }
    return c.cells.front();
}

HexScene::Cell HexScene::targetCell(const Castle& enemy) const
{
    const Castle& own = m_castles[0].team == enemy.team ? m_castles[1] : m_castles[0];
    double ox = 0, oy = 0;
    for (const Cell& cell : own.cells) {
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        ox += x; oy += y;
    }
    ox /= (double)own.cells.size();
    oy /= (double)own.cells.size();

    Cell best = enemy.cells.front();
    double bestD = 1e100;
    for (const Cell& base : enemy.cells) {
        for (int dir = 0; dir < 6; ++dir) {
            int nc = 0, nr = 0;
            m_map.hexNeighbor(base.first, base.second, dir, nc, nr);
            if (!walkableAt(nc, nr))
                continue;
            double x = 0, y = 0;
            m_map.tileCenter(nc, nr, x, y);
            const double d = (x - ox) * (x - ox) + (y - oy) * (y - oy);
            if (d < bestD) { bestD = d; best = {nc, nr}; }
        }
    }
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

void HexScene::setAction(Unit& u, const std::string& name)
{
    if (u.action == name)
        return;
    if (u.playAction(name))
        u.action = name;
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
        if (victim && !victim->dead) {
            victim->hp -= unitDamage(victim->kind);
        }
    } else if (attacker->targetCastle >= 0 &&
               attacker->targetCastle < (int)m_castles.size()) {
        Castle& c = m_castles[attacker->targetCastle];
        c.hp -= (int)unitDamage(attacker->kind);
        if (c.hp <= 0) {
            c.hp = 0;
            m_finished = true;
            m_winner = attacker->team;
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

void HexScene::spawnUnit(Team team, UnitKind kind)
{
    const int ci = team == Team::Blue ? 0 : 1;
    const Cell cell = spawnCell(m_castles[ci]);
    Unit& u = m_units.create<Unit>();
    u.id = m_nextId++;
    u.team = team;
    u.kind = kind;
    u.cell = cell;
    m_map.tileCenter(cell.first, cell.second, u.x, u.y);
    u.hp = u.maxHp = unitHp(kind);
    // 帧画布 224x256 (比例 0.875), 显示尺寸保持同比例, 避免拉伸
    u.width = 56;
    u.height = 64;
    u.faceLeft = (team == Team::Red);  // 红方从右上往左下, 初始朝左
    u.flipX = u.faceLeft;
    u.z = 1;
    u.setActionSet(m_unitActions[team == Team::Blue ? 0 : 1][unitIndex(kind)]);
    const int id = u.id;
    u.setActionEventCallback([this, id](const std::string& ev, int) {
        onUnitEvent(id, ev);
    });
    u.setActionFinishedCallback([this, id](const std::string& action) {
        onUnitFinished(id, action);
    });
    setAction(u, "idle");
}

void HexScene::repath(Unit& u)
{
    const int enemyIndex = u.team == Team::Blue ? 1 : 0;
    const Cell goal = targetCell(m_castles[enemyIndex]);
    JZTilePathFinder::Options opt;
    opt.walkable = [this](int c, int r, int) { return walkableAt(c, r); };
    JZTilePathFinder finder(m_map, opt);
    std::vector<Cell> path;
    if (!finder.find(u.cell.first, u.cell.second, goal.first, goal.second, path)) {
        u.path.clear();
        u.pathIndex = 0;
        return;
    }
    u.path = std::move(path);
    u.pathIndex = u.path.size() > 1 ? 1 : 0;
    u.repathCd = 1.5;
}

void HexScene::updateSpawning(double dt)
{
    if (m_finished)
        return;
    for (size_t i = 0; i < m_castles.size(); ++i) {
        Castle& c = m_castles[i];
        int own = 0;
        m_units.forEach([&](JZSprite& s) {
            if (static_cast<Unit&>(s).team == c.team) ++own;
        });
        if (own >= kMaxUnits)
            continue;
        c.spawnTimer += dt;
        const double interval = c.team == Team::Blue ? kSpawnBlue : kSpawnRed;
        if (c.spawnTimer < interval)
            continue;
        c.spawnTimer = 0;
        const UnitKind kind = c.team == Team::Blue
            ? m_selected
            : (UnitKind)((int)(m_elapsed * 1.7 + i) % 3);
        spawnUnit(c.team, kind);
    }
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

        Unit* victim = nullptr;
        double bestD = unitRange(u.kind);
        m_units.forEach([&](JZSprite& other) {
            Unit& o = static_cast<Unit&>(other);
            if (&o == &u || o.team == u.team || o.dead || o.hp <= 0)
                return;
            const double dx = o.x - u.x, dy = o.y - u.y;
            const double d = std::sqrt(dx * dx + dy * dy);
            if (d < bestD) { bestD = d; victim = &o; }
        });

        // 射程内有目标时原地站定: 攻击动画比冷却短, 冷却期间不能切回移动往前走。
        if (victim) {
            if (std::abs(victim->x - u.x) > 0.5)
                u.faceLeft = victim->x < u.x;
            u.flipX = u.faceLeft;
            if (u.atkCd <= 0) {
                u.targetId = victim->id;
                u.targetCastle = -1;
                u.action.clear();
                setAction(u, "attack");
                u.atkCd = 0.9;
            } else if (u.action != "attack" || !u.isAnimPlaying()) {
                setAction(u, "idle");
            }
            return;
        }

        const int enemyIndex = u.team == Team::Blue ? 1 : 0;
        Castle& enemy = m_castles[enemyIndex];
        bool atCastle = false;
        for (const Cell& cell : enemy.cells) {
            double x = 0, y = 0;
            m_map.tileCenter(cell.first, cell.second, x, y);
            const double dx = x - u.x, dy = y - u.y;
            if (dx * dx + dy * dy < (kTw * 1.6) * (kTw * 1.6)) {
                atCastle = true;
                break;
            }
        }
        if (atCastle) {
            // 面向城堡中心
            double ex = 0, ey = 0, n = 0;
            for (const Cell& cell : enemy.cells) {
                double x = 0, y = 0;
                m_map.tileCenter(cell.first, cell.second, x, y);
                ex += x; ey += y; ++n;
            }
            if (n > 0 && std::abs(ex / n - u.x) > 0.5)
                u.faceLeft = (ex / n) < u.x;
            u.flipX = u.faceLeft;
            if (u.atkCd <= 0) {
                u.targetCastle = enemyIndex;
                u.targetId = -1;
                u.action.clear();
                setAction(u, "attack");
                u.atkCd = 1.1;
            } else if (u.action != "attack" || !u.isAnimPlaying()) {
                setAction(u, "idle");
            }
            return;
        }

        setAction(u, "move");
        if (u.path.empty() || u.repathCd <= 0 || u.pathIndex >= u.path.size())
            repath(u);
        if (u.path.empty() || u.pathIndex >= u.path.size())
            return;
        const Cell next = u.path[u.pathIndex];
        double tx = 0, ty = 0;
        m_map.tileCenter(next.first, next.second, tx, ty);
        const double dx = tx - u.x, dy = ty - u.y;
        // 移动方向决定朝向 (水平分量足够大才切, 避免抖动)
        if (std::abs(dx) > 1.0)
            u.faceLeft = dx < 0;
        u.flipX = u.faceLeft;
        const double d = std::sqrt(dx * dx + dy * dy);
        const double step = unitSpeed(u.kind) * dt;
        if (d <= step + 2) {
            u.x = tx; u.y = ty;
            u.cell = next;
            ++u.pathIndex;
        } else {
            u.x += dx / d * step;
            u.y += dy / d * step;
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
        }
    });
    m_units.removeIf([](JZSprite& s) { return static_cast<Unit&>(s).remove; });
}

void HexScene::update(double dt)
{
    JZGameScene::update(dt);
    if (justPressed(JZKey::Key_R))
        resetBattle();
    if (justPressed(JZKey::Key_1)) m_selected = UnitKind::Sword;
    if (justPressed(JZKey::Key_2)) m_selected = UnitKind::Archer;
    if (justPressed(JZKey::Key_3)) m_selected = UnitKind::Knight;

    m_elapsed += dt;
    m_units.advanceAnimations(dt);
    if (!m_finished) {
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
    std::snprintf(buf, sizeof(buf), "%s %d", teamName(c.team), std::max(0, c.hp));
    p->drawText((int)(cx - bw / 2), (int)(cy - 76), buf);
}

void HexScene::renderWorld(JZPainter* p)
{
    const JZBody ext = mapExtent();
    m_originX = std::max(18, (width() - (int)ext.w) / 2);
    m_originY = std::max(72, (height() - 130 - (int)ext.h) / 2);

    p->save();
    p->translate(m_originX, m_originY);
    m_map.draw(p, JZBody(-m_originX, -m_originY, width(), height()));
    for (const Castle& c : m_castles)
        drawCastle(p, c);

    m_units.draw(p);
    m_units.forEach([&](JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.dead)
            return;
        p->setPen(JZPen(teamColor(u.team), 2));
        p->drawEllipse((int)(u.x - 18), (int)(u.y - 18), 36, 36);
        p->fillRect((int)(u.x - 18), (int)(u.y - 24), 36, 4, JZColor(16, 20, 30));
        p->fillRect((int)(u.x - 18), (int)(u.y - 24),
                    (int)(36 * std::max(0.0, u.hp) / u.maxHp), 4,
                    JZColor(110, 235, 130));
    });
    p->restore();
}

JZRect HexScene::unitButtonRect(int index) const
{
    return JZRect(28 + index * 152, height() - 76, 142, 64);
}

void HexScene::renderHud(JZPainter* p)
{
    JZFont title(18);
    p->setFont(title);
    p->setPen(JZPen(JZColor(232, 240, 255)));
    p->drawText(28, 20, "Hex War - sprite actions (move/attack/die)   1/2/3 pick unit, R restart");

    JZFont small(14);
    p->setFont(small);
    p->setPen(JZPen(JZColor(165, 190, 220)));
    char buf[160];
    size_t blue = 0, red = 0;
    m_units.forEach([&](JZSprite& s) {
        if (static_cast<Unit&>(s).team == Team::Blue) ++blue; else ++red;
    });
    std::snprintf(buf, sizeof(buf), "time %.0fs   blue %zu   red %zu", m_elapsed, blue, red);
    p->drawText(28, 44, buf);

    p->fillRoundRect(18, height() - 88, width() - 36, 80, 10, JZColor(18, 24, 38));
    for (int i = 0; i < 3; ++i) {
        const JZRect r = unitButtonRect(i);
        const bool selected = m_selected == (UnitKind)i;
        p->fillRect(r.x(), r.y(), r.width(), r.height(),
                    selected ? JZColor(46, 78, 126) : JZColor(30, 38, 56));
        p->setPen(JZPen(selected ? JZColor(120, 205, 255) : JZColor(64, 76, 100),
                         selected ? 2 : 1));
        p->drawRect(r.x(), r.y(), r.width(), r.height());
        if (!m_unitIcons[i].isNull())
            p->drawPixmap(m_unitIcons[i], r.x() + 4, r.y() + 4, 54, 54);
        p->setFont(small);
        p->setPen(JZPen(JZColor::White));
        p->drawText(r.x() + 62, r.y() + 16, unitName((UnitKind)i));
        char tip[64];
        std::snprintf(tip, sizeof(tip), "key %d", i + 1);
        p->setPen(JZPen(JZColor(170, 190, 220)));
        p->drawText(r.x() + 62, r.y() + 38, tip);
    }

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

void HexScene::mousePressEvent(JZMouseEvent* event)
{
    if (event && event->button() == JZMouseEvent::LeftButton) {
        const JZPoint pos = event->localPos();
        for (int i = 0; i < 3; ++i) {
            const JZRect r = unitButtonRect(i);
            if (pos.x() >= r.x() && pos.x() < r.x() + r.width() &&
                pos.y() >= r.y() && pos.y() < r.y() + r.height()) {
                m_selected = (UnitKind)i;
                event->accept();
                return;
            }
        }
    }
    JZGameScene::mousePressEvent(event);
}

std::string HexScene::debugText() const
{
    char buf[192];
    std::snprintf(buf, sizeof(buf),
                  "\nUnits %zu  Castle %d/%d  Selected %s",
                  m_units.size(), std::max(0, m_castles[1].hp),
                  std::max(0, m_castles[0].hp), unitName(m_selected));
    return JZGameScene::debugText() + buf;
}
