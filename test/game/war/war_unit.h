#ifndef WAR_UNIT_H_
#define WAR_UNIT_H_
#pragma once

#include "JZAnimatedSprite.h"
#include "JZBehaviorTree.h"
#include "JZShape2D.h"
#include "war_skills.h"
#include "war_unit_types.h"

#include <memory>
#include <string>
#include <vector>

struct WarUnit;

// 效果执行上下文: 由触发器创建, 依次流过技能的每个效果。
struct WarEffectContext
{
    WarUnit* source = nullptr;
    WarUnit* target = nullptr;
    double value = 0;
    double x = 0, y = 0;
};


// ============================================================================
// WarUnit: war 玩法的运行时单位实体。
// 逻辑实体 (id/hp/cell/path/order) + JZAnimatedSprite 表现 + 技能/Buff/AI。
// 纯兵种数据不在这里, 由 WarUnitType 从 units.csv 查。
// ============================================================================
struct WarUnit : public JZAnimatedSprite
{
    WarUnit();

    JZShape2D shapeWorld() const override
    {
        return JZShape2D::circle(x, y, hitRadius > 0 ? hitRadius : 12.0);
    }

    int id = 0;
    WarTeam team = WarTeam::Blue;
    WarUnitKind kind = WarUnitKind::Sword;
    double hp = 100;                    // 当前生物的剩余血量 (伤害溢出后可能为 0)
    double maxHp = 100;                 // 单体满血
    int count = 1;                      // 栈内生物数量
    int startCount = 1;                 // 初始数量 (治疗复活上限)
    bool isHero = false;                // 英雄: 无 HP, 不能攻击
    std::string heroId;                 // units.csv 里 kind=Hero 的 hero_id
    const WarHeroDef* heroDef = nullptr;
    int morale = 0;                     // -3..3
    int luck = 0;                       // -3..3
    double moraleStun = 0;              // 低落无法行动剩余秒数
    // 由英雄光环每帧刷新; 非光环单位为 0。
    int auraAttack = 0;
    int auraDefense = 0;
    int auraOffense = 0;
    int auraArmorer = 0;
    int auraArchery = 0;
    double auraRadius = 0;              // 英雄光环半径(格), 非英雄为 0
    WarCell cell{0, 0};
    std::vector<WarCell> path;
    WarCell pathGoal{-1, -1};
    size_t pathIndex = 0;
    double repathCd = 0;
    double atkCd = 0;
    double hitRadius = 12;
    bool blocked = false;
    double stuckTimer = 0;

    std::vector<std::pair<double, double>> localPath;
    size_t localIndex = 0;
    double localRepathCd = 0;
    int localSide = 0;
    double localWait = 0;

    std::string action;
    bool faceLeft = false;
    bool dead = false;
    bool remove = false;
    int targetId = -1;
    int targetCastle = -1;
    // 起手后等动画 hit 帧结算的目标; 命令切换也不清, 避免近战攻击丢失。
    int swingTargetId = -1;
    int swingCastle = -1;

    WarOrder order = WarOrder::Guard;
    WarCell guardCell{0, 0};
    WarWorldPoint guardWorld{0, 0};      // 精确守卫点; 点击移动完成后停在这里
    bool hasGuardWorld = false;
    WarCell moveTarget{0, 0};
    WarWorldPoint moveTargetWorld{0, 0};  // 精确世界终点; AI/RL 格子命令退化为格心
    bool hasWorldTarget = false;          // 点击命令使用精确坐标, 格子命令走原逻辑
    int chaseId = -1;
    int followId = -1;          // Order::Follow 跟随的友方单位
    int gatherMine = -1;        // Order::Gather 的矿索引
    bool hold = false;

    // 玩家命令路径: 进攻移动的目标点 / 巡逻点序列。与 A* 的临时 path 分开,
    // 交战打断后还能回到原来的目标。
    std::vector<WarCell> commandPath;
    std::vector<WarWorldPoint> commandPathWorld;  // 与 commandPath 平行的精确巡逻点
    size_t commandIndex = 0;

    double xp = 0;
    int star = 0;
    std::vector<WarSkillInstance> skills;
    std::vector<WarBuffInstance> buffs;
    std::unique_ptr<JZBehaviorTree> ai;       // 电脑方决策
    std::unique_ptr<JZBehaviorTree> orders;   // 命令执行 (所有单位)
};

// 箭矢: 二次贝塞尔弧线 + 有限范围追踪。
struct WarArrow : public JZSprite
{
    WarTeam team = WarTeam::Blue;
    double damage = 0;
    int ownerId = -1;
    WarUnitKind kind = WarUnitKind::Archer;
    int targetId = -1;
    int targetCastle = -1;
    double p0x = 0, p0y = 0;
    double p1x = 0, p1y = 0;
    double p2x = 0, p2y = 0;
    double arcHeight = 0;
    double progress = 0;
    double duration = 1;
    bool dead = false;

    void onDraw(JZPainter* painter) const override;
};

#endif // WAR_UNIT_H_
