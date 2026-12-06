#ifndef WAR_MAP_CONFIG_H_
#define WAR_MAP_CONFIG_H_

#include "war_unit_types.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

// 语义瓦片 id: 固定图 JSON 与随机图生成器共用同一套口径。
// 玩法碰撞只看这层; 三张渲染层由 JZTileAutoTiler 从它自动选砖。
namespace WarMapTile {
constexpr int Grass = 0;
constexpr int Road = 1;
constexpr int Sea = 2;
}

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
    int unit = -1;                            // 执行者 unit id (顶层 commands 用)
    int step = 0;                             // 到达该逻辑步才执行 (0 = 出生即执行)
    WarWorldPoint goal{0.0, 0.0};             // move / attack_move
    std::vector<WarWorldPoint> points;         // patrol
    int targetId = -1;                         // attack_unit / follow: 目标 unit id
    int target = -1;                           // 解析后换算出的 units 数组下标
    int mine = -1;                             // gather
    int castle = -1;                           // attack_castle: castles 数组下标
};

struct WarMapUnitConfig
{
    int id = -1;                       // 地图内唯一整数 id, 直接作为运行时单位 id
    WarTeam team = WarTeam::Blue;
    WarUnitKind kind = WarUnitKind::Sword;
    std::string heroId;                // kind=Hero 时指向 heroes.csv 的 id
    WarWorldPoint at{0.0, 0.0};        // 格中心坐标
    WarMapUnitCommand command;                    // 首条命令 (普通固定图用)
    std::vector<WarMapUnitCommand> commands;      // 全部命令, 按 step 调度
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

// 城堡在地图里只有一个位置, 占几格由城堡自身规则决定 (见 WarCastleRules::footprint)。
struct WarMapCastleConfig
{
    int id = -1;                       // 与 unit 共用 id 空间; 城堡不生成 WarUnit, 只占位
    WarTeam team = WarTeam::Blue;
    WarWorldPoint at{0.0, 0.0};
    bool hasHp = false;
    int hp = 300;
};

struct WarMapConfig
{
    std::string name;
    int players = 2;                           // player i 对应 team i (0=blue, 1=red)
    std::vector<bool> playerAi;                // 每个 player 是否由 AI 控制; 空则沿用默认
    bool fog = false;                          // 是否启用迷雾 (探索后永久打开)
    int fogVision = 6;                         // 己方单位/城堡的视野半径(格)
    int cols = 40;
    int rows = 26;
    unsigned int seed = 0;
    std::vector<int> tiles;                    // 行优先: 0 草 / 1 路 / 2 海
    std::vector<WarCell> mines;
    std::vector<WarMapCastleConfig> castles;
    std::vector<WarMapUnitConfig> units;
    std::vector<WarMapUnitCommand> commands;   // 顶层命令: unit id + type + step
    WarMapVictoryConfig victory;

    // 诊断字段: 随机图生成器填充, JSON 固定图可留空。只用于日志/调试显示。
    std::vector<int> bridgeRows;
    int riverCenter = 0;
    int riverWidth = 0;

    // 读取地图后, 下一个可用单位 id = 所有已配置 id 的最大值 + 1。
    int nextUnitId() const
    {
        int next = 1;
        for (const WarMapUnitConfig& u : units)
            next = std::max(next, u.id + 1);
        for (const WarMapCastleConfig& c : castles)
            next = std::max(next, c.id + 1);
        return next;
    }
};

bool loadWarMapConfig(const std::string& file, WarMapConfig& out, std::string& err);
bool parseWarMapConfig(const std::string& text, WarMapConfig& out, std::string& err);

#endif
