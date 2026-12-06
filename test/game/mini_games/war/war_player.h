#ifndef WAR_PLAYER_H_
#define WAR_PLAYER_H_

#include "JZUtilityAI.h"
#include "war_unit_types.h"

#include <memory>
#include <string>

// 玩家状态: 战略树与经济都属于 player, 不属于城堡。
// player id 与 team 一一对应 (0 = blue, 1 = red), 数量由地图的 players 给出。
struct WarPlayer
{
    int id = 0;
    WarTeam team = WarTeam::Blue;
    bool human = false;                 // true = 玩家手动控制, 不跑战略 AI
    double gold = 0;
    double spawnTimer = 0;
    int spawnCount = 0;
    std::unique_ptr<JZUtilityAI> strategy;
    std::string strategyChoice;
    double strategyScore = 0;
};

#endif // WAR_PLAYER_H_
