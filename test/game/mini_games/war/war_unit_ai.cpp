#include "war_unit_ai.h"

#include "war_scene.h"
#include "war_unit_behavior.h"

#include <algorithm>

namespace {
const double kTile = 64.0;
const double kAiInterval = 0.25;      // 决策间隔 (秒)
const double kAiRetreatHp = 0.35;     // 血量比例低于此值开始撤退
const double kAiRearmHp = 0.75;       // 回到这个比例才算养好, 才重新出战
const double kAiAggro = 5.0 * kTile;  // 警戒半径 (世界像素)
const double kAiMineRange = 12.0;     // 抢矿搜索半径 (格)
const int kAiPushUnits = 4;           // 存活单位到这么多才主动攻城

const double kStrategyInterval = 2.2;
const double kStrategyInertia = 0.08;
} // namespace

std::unique_ptr<JZBehaviorTree> WarUnitAi::attach(const WarUnit& unit)
{
    WarScene* scene = m_scene;
    const int uid = unit.id;
    std::unique_ptr<JZBehaviorTree> tree(new JZBehaviorTree());
    tree->setThinkInterval(kAiInterval);

    const auto selfOf = [scene, uid]() -> WarUnit* {
        WarUnit* self = scene->findUnit(uid);
        return (self && !self->dead) ? self : nullptr;
    };

    JZBehaviorSelector* root = new JZBehaviorSelector("电脑方决策");

    // 1) 撤退疗伤: 滞回避免卡在阈值边缘来回撤/回。
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("撤退疗伤");
        seq->add(new JZBehaviorCondition([scene, selfOf](JZBehaviorTree& t) {
            WarUnit* u = selfOf();
            if (!u)
                return false;
            const bool waiting = t.blackboard().boolValue("retreating", false);
            if (waiting && u->hp >= u->maxHp * kAiRearmHp) {
                t.blackboard().setBool("retreating", false);
                return false;
            }
            return waiting || WarUnitBehavior::isHurt(*u, kAiRetreatHp);
        }, "血量低 / 疗伤中"));
        seq->add(new JZBehaviorAction([scene, selfOf](JZBehaviorTree& t, double) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            t.blackboard().setBool("retreating", true);
            if (scene->nearCastle(*u, scene->m_castles[(int)u->team])) {
                u->hold = true;
                if (u->order != WarOrder::Guard)
                    WarUnitBehavior::stopToGuard(*u);
                return JZBehaviorStatus::Success;
            }
            const WarCell goal = scene->castleApproach(scene->m_castles[(int)u->team], *u);
            if (u->order != WarOrder::Move || u->moveTarget != goal)
                scene->orderMove(*u, goal);
            return JZBehaviorStatus::Success;
        }, "回城堡疗伤"));
        root->add(seq);
    }

    // 2) 交战: 警戒范围内有敌人就点名追。
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("交战");
        seq->add(new JZBehaviorCondition([scene, selfOf](JZBehaviorTree&) {
            WarUnit* u = selfOf();
            return u && scene->nearestEnemy(*u, kAiAggro) != nullptr;
        }, "警戒范围内有敌人"));
        seq->add(new JZBehaviorAction([scene, selfOf](JZBehaviorTree&, double) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            WarUnit* e = scene->nearestEnemy(*u, kAiAggro);
            if (!e)
                return JZBehaviorStatus::Failure;
            if (u->order != WarOrder::AttackUnit || u->chaseId != e->id)
                scene->orderAttackUnit(*u, e->id);
            return JZBehaviorStatus::Success;
        }, "追最近的敌人"));
        root->add(seq);
    }

    // 3) 抢矿: 占矿靠站在相邻格。
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("抢矿");
        seq->add(new JZBehaviorCondition([scene, selfOf](JZBehaviorTree&) {
            WarUnit* u = selfOf();
            return u && scene->aiNearestFreeMine(*u, kAiMineRange * kTile) != nullptr;
        }, "附近有可占的矿"));
        seq->add(new JZBehaviorAction([scene, selfOf](JZBehaviorTree&, double) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            auto mine = scene->aiNearestFreeMine(*u, kAiMineRange * kTile);
            if (!mine)
                return JZBehaviorStatus::Failure;
            const WarCell goal = scene->aiMineApproach(*mine, *u);
            if (goal.first < 0)
                return JZBehaviorStatus::Failure;
            if (u->order != WarOrder::Move || u->moveTarget != goal)
                scene->orderMove(*u, goal);
            return JZBehaviorStatus::Success;
        }, "去占金矿"));
        root->add(seq);
    }

    // 4) 推进: 人够了去打敌方城堡。
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("推进");
        seq->add(new JZBehaviorCondition([scene, selfOf](JZBehaviorTree&) {
            WarUnit* u = selfOf();
            return u && scene->unitCount(u->team) >= kAiPushUnits;
        }, "人数够推进"));
        seq->add(new JZBehaviorAction([scene, selfOf](JZBehaviorTree&, double) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            const int enemyCastle = (u->team == WarTeam::Blue) ? 1 : 0;
            if (u->order != WarOrder::AttackCastle || u->targetCastle != enemyCastle)
                scene->orderAttackCastle(*u, enemyCastle);
            return JZBehaviorStatus::Success;
        }, "推敌方城堡"));
        root->add(seq);
    }

    // 5) 兜底: 回守卫点, 到位后转回 Guard 等自动警戒。
    root->add(new JZBehaviorAction([scene, selfOf](JZBehaviorTree&, double) {
        WarUnit* u = selfOf();
        if (!u)
            return JZBehaviorStatus::Failure;
        u->hold = false;
        if (u->cell == u->guardCell) {
            if (u->order != WarOrder::Guard)
                WarUnitBehavior::stopToGuard(*u);
            return JZBehaviorStatus::Success;
        }
        if (u->order != WarOrder::Move || u->moveTarget != u->guardCell)
            scene->orderMove(*u, u->guardCell);
        return JZBehaviorStatus::Success;
    }, "回守卫点"));

    tree->setRoot(root);
    return tree;
}

std::unique_ptr<JZUtilityAI> WarUnitStrategy::create(WarTeam team)
{
    WarScene* scene = m_scene;
    const WarTeam enemyTeam = (team == WarTeam::Blue) ? WarTeam::Red : WarTeam::Blue;

    const auto countKind = [scene, team](WarUnitKind k) {
        int n = 0;
        scene->m_units.forEach([&](const JZSprite& s) {
            const WarUnit& u = static_cast<const WarUnit&>(s);
            if (!u.dead && u.team == team && u.kind == k)
                ++n;
        });
        return n;
    };
    const auto enemyCount = [scene, enemyTeam]() {
        int n = 0;
        scene->m_units.forEach([&](const JZSprite& s) {
            const WarUnit& u = static_cast<const WarUnit&>(s);
            if (!u.dead && u.team == enemyTeam)
                ++n;
        });
        return n;
    };
    const auto woundedCount = [scene, team]() {
        int n = 0;
        scene->m_units.forEach([&](const JZSprite& s) {
            const WarUnit& u = static_cast<const WarUnit&>(s);
            if (!u.dead && u.team == team && u.hp < u.maxHp * 0.8)
                ++n;
        });
        return n;
    };
    const auto populationCount = [scene, team]() {
        return scene->unitCount(team);
    };
    const auto goldRatio = [scene, team](WarUnitKind k) {
        return scene->m_castles[(int)team].gold / (double)WarUnitType::cost(k);
    };
    const auto recruit = [scene, team](WarUnitKind k) {
        scene->recruit(team, k);
    };

    std::unique_ptr<JZUtilityAI> ai(new JZUtilityAI());
    ai->setThinkInterval(kStrategyInterval);
    ai->setInertia(kStrategyInertia);

    auto addShortage = [&](const char* name, WarUnitKind k,
                           double divisor, double weight, const char* label,
                           double affordWeight = 1.0) {
        JZUtilityAction& act = ai->addAction(name, [recruit, k] { recruit(k); });
        act.add("afford", [goldRatio, k] { return goldRatio(k); },
                JZUtilityCurve::Sigmoid, affordWeight);
        act.add(label, [countKind, k, divisor] {
            return 1.0 - std::min(1.0, countKind(k) / divisor);
        }, JZUtilityCurve::Linear, weight);
        return &act;
    };

    addShortage("Sword", WarUnitKind::Sword, 4.0, 0.9, "meleeShortage")
        ->add("threat", [enemyCount] {
            return std::min(1.0, enemyCount() / 8.0);
        }, JZUtilityCurve::Smooth, 0.6);

    addShortage("Archer", WarUnitKind::Archer, 3.0, 0.9, "rangedShortage")
        ->add("threat", [enemyCount] {
            return std::min(1.0, enemyCount() / 8.0);
        }, JZUtilityCurve::Smooth, 0.4);

    addShortage("Knight", WarUnitKind::Knight, 2.0, 1.0, "heavyShortage", 1.2);

    addShortage("Mage", WarUnitKind::Mage, 2.0, 0.9, "shortage", 1.1)
        ->add("crowd", [enemyCount] {
            return std::min(1.0, enemyCount() / 10.0);
        }, JZUtilityCurve::Smooth, 0.7);

    addShortage("Priest", WarUnitKind::Priest, 1.0, 0.8, "shortage")
        ->add("wounded", [woundedCount] {
            return std::min(1.0, woundedCount() / 4.0);
        }, JZUtilityCurve::Smooth, 1.0);

    {
        JZUtilityAction& act = ai->addAction("SaveGold", [] {}, 1.3, 0.0);
        act.add("poor", [goldRatio] {
            return 1.0 - std::min(1.0, goldRatio(WarUnitKind::Sword));
        }, JZUtilityCurve::Sigmoid, 1.5);
        act.add("crowded", [populationCount] {
            return populationCount() >= 12 ? 1.0 : 0.0;
        }, JZUtilityCurve::Step, 1.2);
    }
    return ai;
}
