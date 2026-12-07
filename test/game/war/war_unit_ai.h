#ifndef WAR_UNIT_AI_H_
#define WAR_UNIT_AI_H_
#pragma once

#include "JZBehaviorTree.h"
#include "JZUtilityAI.h"
#include "war_unit.h"
#include "war_unit_types.h"

#include <memory>

class WarScene;

// 单位层行为树 + 城堡层造兵策略。
// 直接从 WarScene 查询战场状态; 场景通过友元开放这些查询/指令接口。
class WarUnitAi
{
public:
    explicit WarUnitAi(WarScene* scene)
        : m_scene(scene) {}

    std::unique_ptr<JZBehaviorTree> attach(const WarUnit& unit);
    // 命令执行树: 每单位一棵, 负责按 order 选择目标/路径并调用场景结算接口。
    std::unique_ptr<JZBehaviorTree> attachOrders(const WarUnit& unit);

private:
    WarScene* m_scene = nullptr;
};

class WarUnitStrategy
{
public:
    explicit WarUnitStrategy(WarScene* scene)
        : m_scene(scene) {}

    std::unique_ptr<JZUtilityAI> create(WarTeam team);

private:
    WarScene* m_scene = nullptr;
};

#endif // WAR_UNIT_AI_H_
