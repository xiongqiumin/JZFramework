#ifndef WAR_UNIT_TYPES_H_
#define WAR_UNIT_TYPES_H_
#pragma once

#include <utility>

// war 的兵种/阵营/指令类型。独立于 WarScene, 供场景、AI、环境服务共用。
// 顺序与 units.csv 一致 (Sword/Archer/Knight/Mage/Priest)。
enum class WarTeam { Blue = 0, Red = 1 };
enum class WarUnitKind { Sword, Archer, Knight, Mage, Priest, Hero, Count };
// 数值只追加, 保持 RL 状态里旧 order 编号不变。
// Guard = 待机; Hold = 原地不动; AttackMove = A+地点进攻移动。
// AttackCastle=3 保留旧编号兼容, 不再下发: 攻城就是 AttackMove 到城堡格。
enum class WarOrder {
    Guard = 0,
    Move = 1,
    AttackUnit = 2,
    AttackCastle = 3,
    AttackMove = 4,
    Patrol = 5,
    Hold = 6,
    Follow = 7,
    Gather = 8
};

using WarCell = std::pair<int, int>;
using WarWorldPoint = std::pair<double, double>;

// 兵种纯数据访问: 所有值来自 WarSkills 读的 units.csv, 这里只加兜底。
class WarUnitType
{
public:
    static const char* name(WarUnitKind kind);
    static const char* resName(WarUnitKind kind);
    static int cost(WarUnitKind kind);
    static double hp(WarUnitKind kind);
    static double damage(WarUnitKind kind);
    static double damageMin(WarUnitKind kind);
    static double damageMax(WarUnitKind kind);
    static int attack(WarUnitKind kind);
    static int defense(WarUnitKind kind);
    static int growth(WarUnitKind kind);   // 城堡每周产量
    static double range(WarUnitKind kind);
    static double speed(WarUnitKind kind);
    static int index(WarUnitKind kind);
    static const char* teamName(WarTeam team);
    static const char* orderName(WarOrder order);

    // units.csv 的 attack_type 是唯一来源。
    static bool isRanged(WarUnitKind kind);
    static bool isMelee(WarUnitKind kind);
};

#endif // WAR_UNIT_TYPES_H_
