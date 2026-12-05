#ifndef WAR_CASTLE_H_
#define WAR_CASTLE_H_
#pragma once

#include "JZPixmap.h"
#include "JZRectF.h"
#include "JZTileMap.h"
#include "JZUtilityAI.h"
#include "war_unit_types.h"

#include <memory>
#include <string>
#include <vector>

class JZPainter;

// 城堡状态: 只保存数据, 不依赖 WarScene/JZSprite。
struct WarCastle
{
    WarTeam team = WarTeam::Blue;
    std::vector<WarCell> cells;
    int hp = 300;
    int maxHp = 300;
    double gold = 0;
    double spawnTimer = 0;
    int spawnCount = 0;         // 已造兵数 (兵种轮换用)
    std::unique_ptr<JZUtilityAI> strategy;
    std::string strategyChoice;
    double strategyScore = 0;
};

// 城堡集合: 替代 std::vector<WarCastle>, 集中占格查询。
class WarCastleState
{
public:
    size_t size() const { return m_castles.size(); }
    bool empty() const { return m_castles.empty(); }
    WarCastle& operator[](size_t i) { return m_castles[i]; }
    const WarCastle& operator[](size_t i) const { return m_castles[i]; }
    std::vector<WarCastle>::iterator begin() { return m_castles.begin(); }
    std::vector<WarCastle>::iterator end() { return m_castles.end(); }
    std::vector<WarCastle>::const_iterator begin() const { return m_castles.begin(); }
    std::vector<WarCastle>::const_iterator end() const { return m_castles.end(); }

    void clear() { m_castles.clear(); }
    WarCastle& add(WarTeam team, std::vector<WarCell> cells);
    int indexAt(WarCell cell) const;
    const WarCastle* at(WarCell cell) const;
    bool occupies(int col, int row) const { return at(WarCell(col, row)) != nullptr; }

private:
    std::vector<WarCastle> m_castles;
};

// 城堡数值/几何规则: 纯逻辑, 通过参数拿到地图与场景查询函数。
class WarCastleRules
{
public:
    static int maxHp();
    static int startGold();
    static int maxUnits();
    static double baseIncomePerSecond();
    static double mineIncomePerSecond();
    static double spawnInterval();
    static double healRate();
    static double tileSize();

    static void reset(WarCastle& c, WarTeam team, std::vector<WarCell> cells);
    static bool canRecruit(const WarCastle& c, WarUnitKind kind,
                           int unitCount, bool free);
    static void payRecruit(WarCastle& c, WarUnitKind kind, bool free);
    static WarUnitKind nextSpawnKind(const WarCastle& c);

    static void addBaseIncome(WarCastle& c, double dt);
    static void addMineIncome(WarCastle& c, double dt);

    struct DamageResult {
        int dealt = 0;
        bool destroyed = false;
        WarTeam winner = WarTeam::Blue;
    };
    static DamageResult applyDamage(WarCastle& c, double amount, WarTeam byTeam);

    static void center(const WarCastle& c, const JZTileMap& map,
                       double& x, double& y);
    static bool near(const WarCastle& c, double x, double y);
    static JZRectF body(const WarCastle& c, const JZTileMap& map);

    template<class Walkable>
    static WarCell approach(const WarCastle& c, double x, double y,
                            const JZTileMap& map, Walkable walkable)
    {
        const int dirs[8][2] = {
            {1, 0}, {1, -1}, {0, -1}, {-1, -1},
            {-1, 0}, {-1, 1}, {0, 1}, {1, 1}
        };
        WarCell best(-1, -1);
        double bestD = 1e100;
        for (const WarCell& base : c.cells) {
            for (const auto& d : dirs) {
                const int nc = base.first + d[0], nr = base.second + d[1];
                if (!walkable(nc, nr))
                    continue;
                double cx = 0, cy = 0;
                map.tileCenter(nc, nr, cx, cy);
                const double dd = (cx - x) * (cx - x) + (cy - y) * (cy - y);
                if (dd < bestD) {
                    bestD = dd;
                    best = WarCell(nc, nr);
                }
            }
        }
        return best;
    }

    template<class Walkable, class Occupied>
    static WarCell spawnCell(const WarCastle& c, const JZTileMap& map,
                             Walkable walkable, Occupied occupied)
    {
        WarCell fallback(-1, -1);
        const int dirs[8][2] = {
            {1, 0}, {1, -1}, {0, -1}, {-1, -1},
            {-1, 0}, {-1, 1}, {0, 1}, {1, 1}
        };
        for (const WarCell& base : c.cells) {
            for (const auto& d : dirs) {
                const int nc = base.first + d[0], nr = base.second + d[1];
                if (!walkable(nc, nr))
                    continue;
                if (fallback.first < 0)
                    fallback = WarCell(nc, nr);
                if (!occupied(nc, nr))
                    return WarCell(nc, nr);
            }
        }
        return fallback;
    }
};

// 城堡渲染: art 与绘制都属于表现层, 不放进状态。
class WarCastleRenderer
{
public:
    void setArt(WarTeam team, const JZPixmap& pixmap)
    {
        m_art[(int)team] = pixmap;
    }
    void draw(JZPainter* p, const WarCastle& c, const JZTileMap& map) const;

private:
    JZPixmap m_art[2];
};

#endif // WAR_CASTLE_H_
