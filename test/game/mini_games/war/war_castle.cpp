#include "war_castle.h"

#include "JZColor.h"
#include "JZFont.h"
#include "JZPainter.h"
#include "JZPen.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
const int kCastleHp = 300;
const int kStartGold = 150;
const int kMaxUnits = 20;
const double kBaseIncome = 4.0;
const double kMineIncome = 2.5;
const double kSpawnInterval = 2.2;
const double kHealRate = 9.0;
const double kTile = 64.0;

JZColor teamColor(WarTeam team)
{
    return team == WarTeam::Blue
        ? JZColor(90, 170, 255) : JZColor(255, 110, 110);
}
} // namespace

WarCastle& WarCastleState::add(WarTeam team, std::vector<WarCell> cells)
{
    m_castles.push_back(WarCastle());
    WarCastle& c = m_castles.back();
    c.team = team;
    c.cells = std::move(cells);
    return c;
}

int WarCastleState::indexAt(WarCell cell) const
{
    for (size_t i = 0; i < m_castles.size(); ++i)
        for (const WarCell& own : m_castles[i].cells)
            if (own == cell)
                return (int)i;
    return -1;
}

const WarCastle* WarCastleState::at(WarCell cell) const
{
    const int idx = indexAt(cell);
    return idx >= 0 ? &m_castles[idx] : nullptr;
}

int WarCastleRules::maxHp() { return kCastleHp; }
int WarCastleRules::startGold() { return kStartGold; }
int WarCastleRules::maxUnits() { return kMaxUnits; }
double WarCastleRules::baseIncomePerSecond() { return kBaseIncome; }
double WarCastleRules::mineIncomePerSecond() { return kMineIncome; }
double WarCastleRules::spawnInterval() { return kSpawnInterval; }
double WarCastleRules::healRate() { return kHealRate; }
double WarCastleRules::tileSize() { return kTile; }

void WarCastleRules::reset(WarCastle& c, WarTeam team, std::vector<WarCell> cells)
{
    c.team = team;
    c.cells = std::move(cells);
    c.hp = c.maxHp = kCastleHp;
    c.gold = kStartGold;
    c.spawnTimer = 0;
    c.spawnCount = 0;
    c.strategyChoice.clear();
    c.strategyScore = 0;
}

bool WarCastleRules::canRecruit(const WarCastle& c, WarUnitKind kind,
                                int unitCount, bool free)
{
    if (free)
        return true;
    return c.gold >= WarUnitType::cost(kind) && unitCount < kMaxUnits;
}

void WarCastleRules::payRecruit(WarCastle& c, WarUnitKind kind, bool free)
{
    if (free)
        return;
    c.gold -= WarUnitType::cost(kind);
}

WarUnitKind WarCastleRules::nextSpawnKind(const WarCastle& c)
{
    static const WarUnitKind kPlan[4] = {
        WarUnitKind::Sword, WarUnitKind::Archer,
        WarUnitKind::Sword, WarUnitKind::Knight
    };
    for (int i = 0; i < 4; ++i) {
        const WarUnitKind kind = kPlan[(c.spawnCount + (size_t)i) % 4];
        if (c.gold >= WarUnitType::cost(kind))
            return kind;
    }
    return WarUnitKind::Sword;
}

void WarCastleRules::addBaseIncome(WarCastle& c, double dt)
{
    c.gold += kBaseIncome * dt;
}

void WarCastleRules::addMineIncome(WarCastle& c, double dt)
{
    c.gold += kMineIncome * dt;
}

WarCastleRules::DamageResult WarCastleRules::applyDamage(
    WarCastle& c, double amount, WarTeam byTeam)
{
    DamageResult result;
    if (c.team == byTeam || amount <= 0)
        return result;
    result.dealt = std::min((int)amount, c.hp);
    c.hp -= (int)amount;
    if (c.hp <= 0) {
        c.hp = 0;
        result.destroyed = true;
        result.winner = byTeam;
    }
    return result;
}

void WarCastleRules::center(const WarCastle& c, const JZTileMap& map,
                            double& x, double& y)
{
    x = y = 0;
    if (c.cells.empty())
        return;
    for (const WarCell& cell : c.cells) {
        double cx = 0, cy = 0;
        map.tileCenter(cell.first, cell.second, cx, cy);
        x += cx;
        y += cy;
    }
    x /= (double)c.cells.size();
    y /= (double)c.cells.size();
}

bool WarCastleRules::near(const WarCastle& c, double x, double y)
{
    const double radius = kTile * 1.7;
    for (const WarCell& cell : c.cells) {
        double cx = 0, cy = 0;
        // 这里只需要与格心的距离, 调用方传入的 map 版本更精确; 本重载按格坐标近似。
        cx = (cell.first + 0.5) * kTile;
        cy = (cell.second + 0.5) * kTile;
        const double dx = x - cx, dy = y - cy;
        if (dx * dx + dy * dy < radius * radius)
            return true;
    }
    return false;
}

JZRectF WarCastleRules::body(const WarCastle& c, const JZTileMap& map)
{
    bool first = true;
    JZRectF out;
    for (const WarCell& cell : c.cells) {
        const JZRectF tile = map.tileBody(cell.first, cell.second);
        if (first) {
            out = tile;
            first = false;
        } else {
            out = out.united(tile);
        }
    }
    return out;
}

void WarCastleRenderer::draw(JZPainter* p, const WarCastle& c,
                             const JZTileMap& map) const
{
    if (!p || c.cells.empty())
        return;

    const JZColor tint = teamColor(c.team);
    double cx = 0, cy = 0;
    for (const WarCell& cell : c.cells) {
        const JZRectF b = map.tileBody(cell.first, cell.second);
        p->setPen(JZPen(tint, 2));
        p->drawRect((int)b.x(), (int)b.y(), (int)b.width(), (int)b.height());

        double x = 0, y = 0;
        map.tileCenter(cell.first, cell.second, x, y);
        cx += x;
        cy += y;
    }
    cx /= (double)c.cells.size();
    cy /= (double)c.cells.size();

    const JZPixmap art = m_art[(int)c.team];
    if (!art.isNull())
        p->drawPixmap(art, (int)(cx - 48), (int)(cy - 58), 96, 75);

    const int bw = 96;
    p->fillRect((int)(cx - bw / 2), (int)(cy - 58), bw, 6, JZColor(18, 24, 36));
    p->fillRect((int)(cx - bw / 2), (int)(cy - 58),
                (int)(bw * std::max(0, c.hp) / c.maxHp), 6, tint);
    JZFont f(13);
    p->setFont(f);
    p->setPen(JZPen(JZColor::White));
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %d  %dg",
                  WarUnitType::teamName(c.team), std::max(0, c.hp), (int)c.gold);
    p->drawText((int)(cx - bw / 2), (int)(cy - 76), buf);
}
