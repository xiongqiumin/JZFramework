#include "war_unit_behavior.h"

#include <algorithm>

void WarUnitBehavior::applyKind(WarUnit& u, WarUnitKind kind)
{
    u.kind = kind;
    u.maxHp = WarUnitType::hp(kind);
    u.hp = u.maxHp;
    u.count = u.startCount = 1;
    u.isHero = kind == WarUnitKind::Hero;
    const WarUnitDef* def = WarSkills::instance().unit(WarUnitType::index(kind));
    u.morale = def ? def->morale : 0;
    u.luck = def ? def->luck : 0;
    u.skills = WarSkills::instance().makeSkillInstances(def);
    if (!u.isHero) {
        u.heroDef = nullptr;
        u.heroId.clear();
        u.auraRadius = 0;
        u.auraAttack = u.auraDefense = 0;
        u.auraOffense = u.auraArmorer = u.auraArchery = 0;
    }
}

double WarUnitBehavior::totalHp(const WarUnit& u)
{
    if (u.count <= 0)
        return 0;
    return (double)(u.count - 1) * u.maxHp + u.hp;
}

double WarUnitBehavior::maxTotalHp(const WarUnit& u)
{
    return (double)u.startCount * u.maxHp;
}

int WarUnitBehavior::effectiveAttack(const WarUnit& u)
{
    return WarUnitType::attack(u.kind) + u.auraAttack;
}

int WarUnitBehavior::effectiveDefense(const WarUnit& u)
{
    return WarUnitType::defense(u.kind) + u.auraDefense;
}

double WarUnitBehavior::attackDefenseMultValues(int attack, int defense)
{
    const int k = attack - defense;
    if (k >= 0)
        return std::min(3.0, 1.0 + 0.05 * k);
    return std::max(0.3, 1.0 - 0.025 * (-k));
}

double WarUnitBehavior::attackDefenseMult(const WarUnit& u, const WarUnit* target)
{
    return attackDefenseMultValues(effectiveAttack(u),
                                   target ? effectiveDefense(*target) : 0);
}

double WarUnitBehavior::baseDamageRaw(const WarUnit& u, uint32_t& rngState)
{
    // 星级不参与; 单体伤害掷骰; 幸运按 -3..3 直接给 0.5x/1.5x; 攻击术/箭术按光环等级。
    rngState = rngState * 1664525u + 1013904223u;
    const double t = (double)(rngState >> 8) / (double)(1u << 24);
    const double lo = WarUnitType::damageMin(u.kind);
    const double hi = WarUnitType::damageMax(u.kind);
    const double roll = lo + t * (hi - lo);
    double raw = (double)u.count * roll;
    double skillMul = 1.0;
    if (WarUnitType::isRanged(u.kind)) {
        static const double kArchery[] = { 1.0, 1.1, 1.25, 1.5 };
        const int lv = std::min(3, std::max(0, u.auraArchery));
        skillMul *= kArchery[lv];
    } else {
        skillMul *= 1.0 + 0.1 * std::min(3, std::max(0, u.auraOffense));
    }
    if (u.luck > 0) skillMul *= 1.5;
    else if (u.luck < 0) skillMul *= 0.5;
    return damageMod(u).apply(raw) * skillMul;
}

double WarUnitBehavior::baseDamage(const WarUnit& u, const WarUnit* target, uint32_t& rngState)
{
    return baseDamageRaw(u, rngState) * attackDefenseMult(u, target);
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
    const double total = maxTotalHp(u);
    return total > 0 && totalHp(u) / total < retreatHp;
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
