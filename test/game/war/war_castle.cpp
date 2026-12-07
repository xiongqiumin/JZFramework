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
double WarCastleRules::baseIncomePerDay() { return kBaseIncome; }
double WarCastleRules::mineIncomePerDay() { return kMineIncome; }
double WarCastleRules::spawnInterval() { return kSpawnInterval; }
double WarCastleRules::healRate() { return kHealRate; }
double WarCastleRules::tileSize() { return kTile; }
int WarCastleRules::footprint() { return 2; }

void WarCastleRules::reset(WarCastle& c, WarTeam team, std::vector<WarCell> cells)
{
    c.team = team;
    c.cells = std::move(cells);
    c.hp = c.maxHp = kCastleHp;
    c.weekStock.fill(0);
    c.unitBuildings.fill(false);
    // 默认开放 1/2 级兵: Sword / Archer。
    c.unitBuildings[(int)WarUnitKind::Sword] = true;
    c.unitBuildings[(int)WarUnitKind::Archer] = true;
}

bool WarCastleRules::hasUnitBuilding(const WarCastle& c, WarUnitKind kind)
{
    const int i = (int)kind;
    return i >= 0 && i < (int)WarUnitKind::Count && c.unitBuildings[i];
}

double WarCastleRules::unitBuildingCost(WarUnitKind kind)
{
    // 先按兵种单价 × 周产量定价; 以后可挪到 buildings.csv。
    return 4.0 * WarUnitType::cost(kind) * std::max(1, WarUnitType::growth(kind));
}

bool WarCastleRules::buildUnitBuilding(WarCastle& c, WarUnitKind kind, double& gold)
{
    if (!hasUnitBuilding(c, kind) && kind != WarUnitKind::Hero) {
        const double cost = unitBuildingCost(kind);
        if (gold < cost)
            return false;
        gold -= cost;
    }
    c.unitBuildings[(int)kind] = true;
    return true;
}

void WarCastleRules::refreshWeekStock(WarCastle& c)
{
    // 每周把该兵种的周产量累加进库存; 没点的周会留到以后, 不会清零。
    for (int i = 0; i < (int)WarUnitKind::Count; ++i)
        c.weekStock[i] += WarUnitType::growth((WarUnitKind)i);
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
    std::snprintf(buf, sizeof(buf), "%s %d",
                  WarUnitType::teamName(c.team), std::max(0, c.hp));
    p->drawText((int)(cx - bw / 2), (int)(cy - 76), buf);
}
