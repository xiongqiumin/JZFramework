#include "war_unit_ai.h"

#include "war_scene.h"
#include "war_unit_behavior.h"
#include "war_command.h"

#include <algorithm>

namespace {
const double kTile = 64.0;
const double kAiInterval = 0.25;      // 决策间隔 (秒)
const double kAiAggro = 5.0 * kTile;  // 警戒半径 (世界像素)
const double kAiMineRange = 12.0;     // 抢矿搜索半径 (格)
const int kAiPushUnits = 4;           // 存活单位到这么多才主动攻城

const double kStrategyInertia = 0.08;
// 城堡战略层的残血回城阈值: 只发 Move 命令, 回城后交给城堡回血。
const double kCastleRetreatHp = 0.35;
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

    // 1) 已有命令优先: AI 和用户命令都不半路改 order, 避免 AttackMove 丢掉原路径。
    //    用户键鼠操作时由 WarScene 直接关闭自动战斗, 不在单位上打接管标记。
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("执行已有命令");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && u->order != WarOrder::Guard;
        }, "已有命令"));
        seq->add(new JZBehaviorAction([](JZBehaviorTree&, double) {
            return JZBehaviorStatus::Success;   // 命令执行树每帧推进
        }, "保持命令"));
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
            if (u->order != WarOrder::AttackUnit || u->chaseId != e->id) {
                WarAttackUnitCommand c;
                c.source = WarCommandSource::Ai;
                c.units.push_back(u->id);
                c.targetId = e->id;
                scene->executeCommand(c);
            }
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
            if (u->order != WarOrder::Move || u->moveTarget != goal) {
                WarMoveCommand c;
                c.source = WarCommandSource::Ai;
                c.units.push_back(u->id);
                c.hasPoint = true;
                c.point = WarWorldPoint(goal.first * kTile, goal.second * kTile);
                scene->executeCommand(c);
            }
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
            if (enemyCastle >= (int)scene->m_castles.size())
                return JZBehaviorStatus::Failure;
            const WarCastle& c = scene->m_castles[enemyCastle];
            if (c.cells.empty())
                return JZBehaviorStatus::Failure;
            // 城堡只是 A 过去的目标: 沿路照常自动交战, 到城堡身边再打城堡。
            const WarCell goal = c.cells.front();
            if (u->order != WarOrder::AttackMove || u->moveTarget != goal) {
                WarAttackMoveCommand c;
                c.source = WarCommandSource::Ai;
                c.units.push_back(u->id);
                c.hasPoint = true;
                c.point = WarWorldPoint(goal.first * kTile, goal.second * kTile);
                scene->executeCommand(c);
            }
            return JZBehaviorStatus::Success;
        }, "推敌方城堡"));
        root->add(seq);
    }

    // 5) 兜底: 回守卫点, 到位后转回 Guard 等自动警戒。
    root->add(new JZBehaviorAction([scene, selfOf](JZBehaviorTree&, double dt) {
        WarUnit* u = selfOf();
        if (!u)
            return JZBehaviorStatus::Failure;
        u->hold = false;
        if (scene->moveToWorld(*u, u->guardWorld, dt)) {
            if (u->order != WarOrder::Guard)
                WarUnitBehavior::orderGuard(*u);
            return JZBehaviorStatus::Success;
        }
        return JZBehaviorStatus::Success;
    }, "回守卫点"));

    tree->setRoot(root);
    return tree;
}

std::unique_ptr<JZBehaviorTree> WarUnitAi::attachOrders(const WarUnit& unit)
{
    WarScene* scene = m_scene;
    const int uid = unit.id;
    std::unique_ptr<JZBehaviorTree> tree(new JZBehaviorTree());
    tree->setThinkInterval(0.0);   // 命令执行每帧重新决策

    const auto selfOf = [scene, uid]() -> WarUnit* {
        WarUnit* self = scene->findUnit(uid);
        return (self && !self->dead) ? self : nullptr;
    };
    const auto idle = [scene](WarUnit& u) {
        u.path.clear();
        u.pathIndex = 0;
        u.localPath.clear();
        u.localIndex = 0;
        scene->setAction(u, "idle");
    };
    const auto attackOrChase = [scene, idle](WarUnit& u, WarUnit& target,
                                             bool canChase, double dt) {
        // 近战攻击一旦起手, 目标就挂在 targetId 上, 动画 hit 帧统一结算。
        // 期间不能因为命令树重算而切回 move/idle, 否则动画被打断 = 攻击丢失。
        if (u.targetId == target.id && u.action == "attack" && u.isAnimPlaying()) {
            scene->faceTo(u, target.x);
            return;
        }
        if (scene->inAttackRange(u, target)) {
            scene->faceTo(u, target.x);
            scene->attackUnit(u, target);
            return;
        }
        if (!canChase) {
            idle(u);
            return;
        }
        const double dx = target.x - u.x, dy = target.y - u.y;
        const double chase2 = kTile * 2.5;
        if (dx * dx + dy * dy <= chase2 * chase2)
            scene->stepToward(u, target.x, target.y, dt);
        else
            scene->moveTo(u, scene->approachCellFor(u, target), dt);
    };
    const auto autoTarget = [scene](const WarUnit& u) -> WarUnit* {
        const bool autoEngage = u.order == WarOrder::Guard ||
                                u.order == WarOrder::AttackMove ||
                                u.order == WarOrder::Patrol ||
                                u.order == WarOrder::Hold;
        if (u.hold || !autoEngage)
            return nullptr;
        const double ur = u.hitRadius > 0 ? u.hitRadius : 12.0;
        const double range = WarUnitType::range(u.kind) + ur + 12.0;  // 目标半径默认 12
        const double search = (u.order == WarOrder::Hold) ? range : kAiAggro;
        WarUnit* target = scene->nearestEnemy(u, search);
        if (!target)
            return nullptr;
        if (u.order == WarOrder::Guard || u.order == WarOrder::Hold) {
            double gx = 0, gy = 0;
            scene->m_map.tileCenter(u.guardCell.first, u.guardCell.second, gx, gy);
            const double leash = (u.order == WarOrder::Hold) ? range : kAiAggro;
            const double dx = target->x - gx, dy = target->y - gy;
            if (dx * dx + dy * dy > leash * leash)
                return nullptr;
        }
        return target;
    };

    JZBehaviorSelector* root = new JZBehaviorSelector("命令执行");

    // 0) 起手攻击未到 hit 帧: 保持动作, 不被后续命令/移动清掉。
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("结算中的近战攻击");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && u->action == "attack" && u->isAnimPlaying() &&
                   (u->swingTargetId >= 0 || u->swingCastle >= 0);
        }, "攻击动画进行中"));
        seq->add(new JZBehaviorAction([selfOf](JZBehaviorTree&, double) {
            return selfOf() ? JZBehaviorStatus::Success : JZBehaviorStatus::Failure;
        }, "等待 hit 帧"));
        root->add(seq);
    }

    // 1) 攻击指定目标
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("攻击指定目标");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && u->order == WarOrder::AttackUnit;
        }, "AttackUnit"));
        seq->add(new JZBehaviorAction([scene, selfOf, idle, attackOrChase]
                                      (JZBehaviorTree&, double dt) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            WarUnit* target = scene->findUnit(u->chaseId);
            if (!target || target->dead || target->hp <= 0 || target->team == u->team) {
                u->chaseId = -1;
                WarUnitBehavior::orderGuard(*u);
                idle(*u);
                return JZBehaviorStatus::Success;
            }
            attackOrChase(*u, *target, true, dt);
            return JZBehaviorStatus::Success;
        }, "追击/攻击目标"));
        root->add(seq);
    }

    // 2) 自动交战: Guard/AttackMove/Patrol/Hold 按各自警戒范围索敌
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("自动交战");
        seq->add(new JZBehaviorCondition([selfOf, autoTarget](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && autoTarget(*u) != nullptr;
        }, "警戒范围内有敌人"));
        seq->add(new JZBehaviorAction([scene, selfOf, autoTarget, attackOrChase]
                                      (JZBehaviorTree&, double dt) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            WarUnit* target = autoTarget(*u);
            if (!target)
                return JZBehaviorStatus::Failure;
            attackOrChase(*u, *target, u->order != WarOrder::Hold, dt);
            return JZBehaviorStatus::Success;
        }, "追击/攻击敌人"));
        root->add(seq);
    }

    // 3) 跟随
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("跟随");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && u->order == WarOrder::Follow;
        }, "Follow"));
        seq->add(new JZBehaviorAction([scene, selfOf, idle]
                                      (JZBehaviorTree&, double dt) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            WarUnit* leader = scene->findUnit(u->followId);
            if (!leader || leader->dead || leader->hp <= 0 || leader->team != u->team) {
                u->followId = -1;
                WarUnitBehavior::orderGuard(*u);
                idle(*u);
                return JZBehaviorStatus::Success;
            }
            const WarCell goal = scene->approachCellFor(*u, *leader);
            if (goal.first < 0 || scene->moveTo(*u, goal, dt))
                idle(*u);
            return JZBehaviorStatus::Success;
        }, "贴到目标邻格"));
        root->add(seq);
    }

    // 4) 采集/占矿
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("采集");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && u->order == WarOrder::Gather;
        }, "Gather"));
        seq->add(new JZBehaviorAction([scene, selfOf, idle]
                                      (JZBehaviorTree&, double dt) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            const int idx = u->gatherMine;
            if (idx < 0 || idx >= (int)scene->m_mines.size()) {
                WarUnitBehavior::orderGuard(*u);
                idle(*u);
                return JZBehaviorStatus::Success;
            }
            const WarScene::Mine& mine = scene->m_mines[idx];
            if (std::max(std::abs(mine.cell.first - u->cell.first),
                         std::abs(mine.cell.second - u->cell.second)) <= 1) {
                idle(*u);
                return JZBehaviorStatus::Success;
            }
            const WarCell goal = scene->aiMineApproach(mine, *u);
            if (goal.first < 0 || scene->moveTo(*u, goal, dt))
                idle(*u);
            return JZBehaviorStatus::Success;
        }, "去矿边"));
        root->add(seq);
    }

    // 5) 原地不动
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("原地不动");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && u->order == WarOrder::Hold;
        }, "Hold"));
        seq->add(new JZBehaviorAction([selfOf, idle](JZBehaviorTree&, double) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            idle(*u);
            return JZBehaviorStatus::Success;
        }, "站着"));
        root->add(seq);
    }

    // 6) 路径命令: Move / AttackMove / Patrol
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("路径命令");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && (u->order == WarOrder::Move ||
                         u->order == WarOrder::AttackMove ||
                         u->order == WarOrder::Patrol);
        }, "Move/AttackMove/Patrol"));
        seq->add(new JZBehaviorAction([scene, selfOf, idle]
                                      (JZBehaviorTree&, double dt) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            WarCell goal = u->guardCell;
            WarWorldPoint goalWorld = WarWorldPoint(u->x, u->y);
            bool advancePatrol = false;
            bool useWorldTarget = u->hasWorldTarget &&
                (u->order == WarOrder::Move || u->order == WarOrder::AttackMove);
            if (useWorldTarget)
                goalWorld = u->moveTargetWorld;
            if (u->order == WarOrder::Move || u->order == WarOrder::AttackMove) {
                goal = u->moveTarget;
            } else if (u->order == WarOrder::Patrol) {
                if (u->commandPath.empty()) {
                    WarUnitBehavior::orderGuard(*u);
                    goal = u->guardCell;
                } else {
                    if (u->commandIndex >= u->commandPath.size())
                        u->commandIndex = 0;
                    goal = u->commandPath[u->commandIndex];
                    if (u->hasWorldTarget &&
                        u->commandIndex < u->commandPathWorld.size()) {
                        goalWorld = u->commandPathWorld[u->commandIndex];
                        useWorldTarget = true;
                    }
                    advancePatrol = true;
                }
            }
            // moveTo 自己判: 有路就继续走, 没路时才按目标碰撞体结束。
            const bool reached = useWorldTarget
                ? scene->moveToWorld(*u, goalWorld, dt)
                : scene->moveTo(*u, goal, dt);
            if (!reached)
                return JZBehaviorStatus::Success;

            const int castle = scene->castleIndexAt(goal);
            if (u->order == WarOrder::AttackMove && castle >= 0 &&
                scene->m_castles[castle].team != u->team) {
                scene->attackCastle(*u, castle);   // A 到城堡后打城堡
                return JZBehaviorStatus::Success;
            }
            if (advancePatrol) {
                u->commandIndex = (u->commandIndex + 1) % u->commandPath.size();
            } else if (u->order == WarOrder::Move || u->order == WarOrder::AttackMove) {
                u->guardCell = goal;
                u->guardWorld = useWorldTarget ? goalWorld : WarWorldPoint(u->x, u->y);
                u->hasGuardWorld = true;
                WarUnitBehavior::orderGuard(*u);
            }
            idle(*u);
            return JZBehaviorStatus::Success;
        }, "走路径"));
        root->add(seq);
    }

    // 7) Guard: 没敌人就回守卫点, 到位后待命
    {
        JZBehaviorSequence* seq = new JZBehaviorSequence("回守卫点");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const WarUnit* u = selfOf();
            return u && u->order == WarOrder::Guard;
        }, "Guard"));
        seq->add(new JZBehaviorAction([scene, selfOf, idle]
                                      (JZBehaviorTree&, double dt) {
            WarUnit* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            const bool reached = u->hasGuardWorld
                ? scene->moveToWorld(*u, u->guardWorld, dt)
                : scene->moveTo(*u, u->guardCell, dt);
            if (reached)
                idle(*u);
            return JZBehaviorStatus::Success;
        }, "回守卫位"));
        root->add(seq);
    }

    // 8) 兜底: 待命
    root->add(new JZBehaviorAction([scene, selfOf, idle](JZBehaviorTree&, double) {
        WarUnit* u = selfOf();
        if (!u)
            return JZBehaviorStatus::Failure;
        idle(*u);
        return JZBehaviorStatus::Success;
    }, "待命"));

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
            if (!u.dead && u.team == team &&
                WarUnitBehavior::totalHp(u) < WarUnitBehavior::maxTotalHp(u) * 0.8)
                ++n;
        });
        return n;
    };
    // 城堡战略动作: 残血单位只收到普通 Move 命令, 回城途中不再特殊处理。
    const auto retreatNeed = [scene, team]() {
        int n = 0;
        scene->m_units.forEach([&](const JZSprite& s) {
            const WarUnit& u = static_cast<const WarUnit&>(s);
            if (!u.dead && u.team == team &&
                WarUnitBehavior::isHurt(u, kCastleRetreatHp))
                ++n;
        });
        return n <= 0 ? 0.0 : std::min(1.0, n / 4.0);
    };
    const auto retreatWounded = [scene, team]() {
        if ((int)scene->m_castles.size() <= (int)team)
            return;
        const WarCastle& castle = scene->m_castles[(int)team];
        if (castle.cells.empty())
            return;
        const WarCell goal = castle.cells.front();
        scene->m_units.forEach([&](JZSprite& s) {
            WarUnit& u = static_cast<WarUnit&>(s);
            if (u.dead || u.team != team)
                return;
            if (!WarUnitBehavior::isHurt(u, kCastleRetreatHp))
                return;
            // 这里只看是否已经回到城堡范围; 有路时仍让命令树继续推进。
            if (scene->reachedMoveTarget(u, goal) &&
                u.order == WarOrder::Move && u.moveTarget == goal)
                return;
            if (u.order != WarOrder::Move || u.moveTarget != goal) {
                WarMoveCommand c;
                c.source = WarCommandSource::Ai;
                c.units.push_back(u.id);
                c.hasPoint = true;
                c.point = WarWorldPoint(goal.first * kTile, goal.second * kTile);
                scene->executeCommand(c);
            }
        });
    };
    const auto populationCount = [scene, team]() {
        return scene->unitCount(team);
    };
    const auto goldRatio = [scene, team](WarUnitKind k) {
        const WarPlayer* p = scene->playerForTeam(team);
        return p ? p->gold / (double)WarUnitType::cost(k) : 0.0;
    };
    const auto recruit = [scene, team](WarUnitKind k) {
        WarRecruitCommand c;
        c.source = WarCommandSource::Ai;
        c.team = team;
        c.kind = k;
        scene->executeCommand(c);
    };

    std::unique_ptr<JZUtilityAI> ai(new JZUtilityAI());
    ai->setThinkInterval(WarCastleRules::spawnInterval());
    ai->setInertia(kStrategyInertia);

    {
        JZUtilityAction& act = ai->addAction("RetreatWounded", retreatWounded, 2.4);
        act.add("wounded", retreatNeed, JZUtilityCurve::Smooth, 1.4);
    }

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
