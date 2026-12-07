#ifndef WAR_UNIT_BEHAVIOR_H_
#define WAR_UNIT_BEHAVIOR_H_
#pragma once

#include "war_skills.h"
#include "war_unit.h"
#include "war_unit_types.h"

#include <cstdint>

// 单位级纯逻辑: 初始化、指令下发、属性修饰、伤害基数。
// 这些只依赖 WarUnit + 数据表, 不碰地图/城堡/精灵层, 方便单测与复用。
class WarUnitBehavior
{
public:
    static void applyKind(WarUnit& u, WarUnitKind kind);
    static double baseDamage(const WarUnit& u, const WarUnit* target, uint32_t& rngState);
    static double baseDamageRaw(const WarUnit& u, uint32_t& rngState);
    static double attackDefenseMult(const WarUnit& u, const WarUnit* target);
    static double attackDefenseMultValues(int attack, int defense);
    static int effectiveAttack(const WarUnit& u);
    static int effectiveDefense(const WarUnit& u);
    static WarStatMod damageMod(const WarUnit& u);
    static WarStatMod moveMod(const WarUnit& u);
    static bool isHurt(const WarUnit& u, double retreatHp);
    static double totalHp(const WarUnit& u);      // count * maxHp + hp
    static double maxTotalHp(const WarUnit& u);   // startCount * maxHp

    static void orderMove(WarUnit& u, WarCell goal);
    static void orderAttackMove(WarUnit& u, WarCell goal);
    static void orderMoveWorld(WarUnit& u, const WarWorldPoint& goal, WarCell semanticGoal);
    static void orderAttackMoveWorld(WarUnit& u, const WarWorldPoint& goal, WarCell semanticGoal);
    static void orderAttackUnit(WarUnit& u, int targetId);
    static void orderPatrol(WarUnit& u, std::vector<WarCell> points);
    static void orderPatrolWorld(WarUnit& u, const std::vector<WarWorldPoint>& points,
                                 const std::vector<WarCell>& cells);
    static void orderFollow(WarUnit& u, int targetId);
    static void orderGather(WarUnit& u, int mineIndex, WarCell mineCell);
    static void orderGuard(WarUnit& u);
    static void orderHold(WarUnit& u);
    static void stopToGuard(WarUnit& u);
};

#endif // WAR_UNIT_BEHAVIOR_H_
