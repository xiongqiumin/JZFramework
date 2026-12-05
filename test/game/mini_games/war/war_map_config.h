#ifndef WAR_MAP_CONFIG_H_
#define WAR_MAP_CONFIG_H_

#include "war_unit_types.h"

#include <string>
#include <utility>
#include <vector>

// 固定地图配置: 坐标口径与 path_cross_demo.cpp 一致——单位为格, 可带小数。
// 世界坐标 = 格坐标 * 64 (由 WarScene 转换)。
struct WarMapUnitCommand
{
    enum class Type {
        None,
        Guard,
        Hold,
        Move,
        AttackMove,
        Patrol,
        AttackUnit,
        Follow,
        Gather,
        AttackCastle
    };

    Type type = Type::None;
    WarWorldPoint goal{0.0, 0.0};             // move / attack_move
    std::vector<WarWorldPoint> points;         // patrol
    int target = -1;                           // attack_unit / follow: units 数组下标
    int mine = -1;                             // gather
    int castle = -1;                           // attack_castle: castles 数组下标
};

struct WarMapUnitConfig
{
    WarTeam team = WarTeam::Blue;
    WarUnitKind kind = WarUnitKind::Sword;
    WarWorldPoint at{0.0, 0.0};
    WarMapUnitCommand command;
};

struct WarMapVictoryConfig
{
    enum class Type {
        DestroyBuilding,   // 摧毁指定城堡
        EliminateAll,      // 消灭所有敌方单位
        ReachPoint,        // 任一己方单位到达目标点
        SurviveTime        // 坚持到指定时间
    };

    Type type = Type::DestroyBuilding;
    WarTeam team = WarTeam::Blue;          // 胜利方
    int building = -1;                      // castles 数组下标; -1=敌方城堡
    WarWorldPoint goal{0.0, 0.0};           // ReachPoint, 格坐标
    double radius = 1.0;                    // ReachPoint, 格
    double seconds = 0.0;                   // SurviveTime
};

struct WarMapCastleConfig
{
    WarTeam team = WarTeam::Blue;
    std::vector<WarCell> cells;
    bool hasHp = false;
    int hp = 300;
    bool hasGold = false;
    double gold = 0;
};

struct WarMapConfig
{
    std::string name;
    int cols = 40;
    int rows = 26;
    unsigned int seed = 0;
    std::vector<int> tiles;                    // 行优先: 0 草 / 1 路 / 2 海
    std::vector<WarCell> mines;
    std::vector<WarMapCastleConfig> castles;
    std::vector<WarMapUnitConfig> units;
    WarMapVictoryConfig victory;
};

bool loadWarMapConfig(const std::string& file, WarMapConfig& out, std::string& err);
bool parseWarMapConfig(const std::string& text, WarMapConfig& out, std::string& err);

#endif
