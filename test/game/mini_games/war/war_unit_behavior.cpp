#include "war_unit_behavior.h"

void WarUnitBehavior::applyKind(WarUnit& u, WarUnitKind kind)
{
    u.kind = kind;
    u.hp = u.maxHp = WarUnitType::hp(kind);
    u.skills = WarSkills::instance().makeSkillInstances(
        WarSkills::instance().unit(WarUnitType::index(kind)));
}

double WarUnitBehavior::baseDamage(const WarUnit& u)
{
    double hpBonus = 0, dmgBonus = 0;
    WarSkills::instance().starBonus(u.star, hpBonus, dmgBonus);
    return damageMod(u).apply(WarUnitType::damage(u.kind) * (1.0 + dmgBonus));
}

WarStatMod WarUnitBehavior::damageMod(const WarUnit& u)
{
    WarStatMod mod;
    for (const WarBuffInstance& b : u.buffs) {
        if (!b.def || b.timeLeft <= 0)
            continue;
        mod.add += b.def->damage.add;
        mod.mul *= b.def->damage.mul;
    }
    return mod;
}

WarStatMod WarUnitBehavior::moveMod(const WarUnit& u)
{
    WarStatMod mod;
    for (const WarBuffInstance& b : u.buffs) {
        if (!b.def || b.timeLeft <= 0)
            continue;
        mod.add += b.def->moveSpeed.add;
        mod.mul *= b.def->moveSpeed.mul;
    }
    return mod;
}

bool WarUnitBehavior::isHurt(const WarUnit& u, double retreatHp)
{
    return u.maxHp > 0 && u.hp / u.maxHp < retreatHp;
}

namespace {

void clearPath(WarUnit& u)
{
    u.path.clear();
    u.pathIndex = 0;
    u.pathGoal = WarCell(-1, -1);
    u.repathCd = 0;
    u.localPath.clear();
    u.localIndex = 0;
    u.localRepathCd = 0;
    u.blocked = false;
    u.stuckTimer = 0;
    // 切命令时取消上一条命令残留的命中/攻城目标, 防止 hit 帧打到旧目标。
    u.targetId = -1;
    u.targetCastle = -1;
    // swing* 是动画 hit 帧的挂起目标, 不随命令切换清空。
    u.followId = -1;
    u.gatherMine = -1;
    u.hasWorldTarget = false;
    u.commandPathWorld.clear();
}

} // namespace

void WarUnitBehavior::orderMove(WarUnit& u, WarCell goal)
{
    u.hold = false;
    u.order = WarOrder::Move;
    u.moveTarget = goal;
    u.hasWorldTarget = false;
    u.chaseId = -1;
    u.targetCastle = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
}

void WarUnitBehavior::orderAttackMove(WarUnit& u, WarCell goal)
{
    u.hold = false;
    u.order = WarOrder::AttackMove;
    u.moveTarget = goal;
    u.hasWorldTarget = false;
    u.chaseId = -1;
    u.targetCastle = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
}

void WarUnitBehavior::orderMoveWorld(WarUnit& u, const WarWorldPoint& goal,
                                     WarCell semanticGoal)
{
    orderMove(u, semanticGoal.first >= 0 ? semanticGoal : u.cell);
    u.moveTargetWorld = goal;
    u.hasWorldTarget = true;
}

void WarUnitBehavior::orderAttackMoveWorld(WarUnit& u, const WarWorldPoint& goal,
                                           WarCell semanticGoal)
{
    orderAttackMove(u, semanticGoal.first >= 0 ? semanticGoal : u.cell);
    u.moveTargetWorld = goal;
    u.hasWorldTarget = true;
}

void WarUnitBehavior::orderAttackUnit(WarUnit& u, int targetId)
{
    u.hold = false;
    u.order = WarOrder::AttackUnit;
    u.chaseId = targetId;
    u.targetCastle = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
}

void WarUnitBehavior::orderPatrol(WarUnit& u, std::vector<WarCell> points)
{
    u.hold = false;
    u.hasWorldTarget = false;
    u.order = points.empty() ? WarOrder::Guard : WarOrder::Patrol;
    u.commandPath = std::move(points);
    u.commandPathWorld.clear();
    u.commandIndex = 0;
    u.moveTarget = u.commandPath.empty() ? u.cell : u.commandPath[0];
    u.chaseId = -1;
    u.targetCastle = -1;
    clearPath(u);
}

void WarUnitBehavior::orderPatrolWorld(WarUnit& u, const std::vector<WarWorldPoint>& points,
                                       const std::vector<WarCell>& cells)
{
    orderPatrol(u, cells);
    u.commandPathWorld = points;
    u.moveTargetWorld = points.empty() ? WarWorldPoint(u.x, u.y) : points[0];
    u.hasWorldTarget = !points.empty();
}

void WarUnitBehavior::orderFollow(WarUnit& u, int targetId)
{
    u.hold = false;
    u.order = WarOrder::Follow;
    u.chaseId = -1;
    u.targetCastle = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
    u.followId = targetId;
}

void WarUnitBehavior::orderGather(WarUnit& u, int mineIndex, WarCell mineCell)
{
    u.hold = false;
    u.order = WarOrder::Gather;
    u.moveTarget = mineCell;
    u.chaseId = -1;
    u.targetCastle = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
    u.gatherMine = mineIndex;
}

void WarUnitBehavior::orderGuard(WarUnit& u)
{
    u.hold = false;
    u.order = WarOrder::Guard;
    u.chaseId = -1;
    u.followId = -1;
    u.gatherMine = -1;
    u.targetCastle = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
}

void WarUnitBehavior::orderHold(WarUnit& u)
{
    u.hold = false;
    u.order = WarOrder::Hold;
    u.guardCell = u.cell;
    u.guardWorld = WarWorldPoint(u.x, u.y);
    u.hasGuardWorld = true;
    u.chaseId = -1;
    u.targetCastle = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
}

void WarUnitBehavior::stopToGuard(WarUnit& u)
{
    u.order = WarOrder::Guard;
    clearPath(u);
}
