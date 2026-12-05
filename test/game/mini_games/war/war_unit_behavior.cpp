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
    u.followId = -1;
    u.gatherMine = -1;
}

} // namespace

void WarUnitBehavior::orderMove(WarUnit& u, WarCell goal)
{
    u.hold = false;
    u.order = WarOrder::Move;
    u.moveTarget = goal;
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
    u.chaseId = -1;
    u.targetCastle = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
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

void WarUnitBehavior::orderAttackCastle(WarUnit& u, int castleIndex)
{
    u.hold = false;
    u.order = WarOrder::AttackCastle;
    u.targetCastle = castleIndex;
    u.chaseId = -1;
    u.commandPath.clear();
    u.commandIndex = 0;
    clearPath(u);
}

void WarUnitBehavior::orderPatrol(WarUnit& u, std::vector<WarCell> points)
{
    u.hold = false;
    u.order = points.empty() ? WarOrder::Guard : WarOrder::Patrol;
    u.commandPath = std::move(points);
    u.commandIndex = 0;
    u.moveTarget = u.commandPath.empty() ? u.cell : u.commandPath[0];
    u.chaseId = -1;
    u.targetCastle = -1;
    clearPath(u);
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
