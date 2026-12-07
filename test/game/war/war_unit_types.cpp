#include "JZCore/JZGlobal.h"
#include "war_unit_types.h"
#include "war_skills.h"

#include <cctype>
#include <string>

namespace {

const WarUnitDef* defOf(WarUnitKind kind)
{
    const WarUnitDef* def = WarSkills::instance().unit((int)kind);
    JZ_ASSERT(def && "unit kind is missing from units.csv");
    return def;
}

const char* emptyString()
{
    static const std::string s;
    return s.c_str();
}

} // namespace

const char* WarUnitType::name(WarUnitKind kind)
{
    const WarUnitDef* def = defOf(kind);
    return def ? def->name.c_str() : emptyString();
}

const char* WarUnitType::resName(WarUnitKind kind)
{
    // units.csv 的 icon 形如 "unit_sword"; 素材 key 用小写去前缀。
    const WarUnitDef* def = defOf(kind);
    if (!def)
        return emptyString();
    static std::string buf;
    const std::string& icon = def->icon;
    const size_t p = icon.find("unit_");
    buf = (p == 0) ? icon.substr(5) : icon;
    for (char& ch : buf)
        ch = (char)std::tolower((unsigned char)ch);
    return buf.c_str();
}

int WarUnitType::cost(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->cost : 0;
}

double WarUnitType::hp(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->hp : 0;
}

double WarUnitType::damage(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->damage : 0;
}

double WarUnitType::damageMin(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->damageMin : 0;
}

double WarUnitType::damageMax(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->damageMax : 0;
}

int WarUnitType::attack(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->attack : 0;
}

int WarUnitType::defense(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->defense : 0;
}

int WarUnitType::growth(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->growth : 0;
}

double WarUnitType::range(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->range : 0;
}

double WarUnitType::speed(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->speed : 0;
}

int WarUnitType::index(WarUnitKind kind)
{
    const int n = (int)kind;
    JZ_ASSERT(n >= 0 && n < WarSkills::instance().unitCount());
    return n;
}

const char* WarUnitType::teamName(WarTeam team)
{
    return team == WarTeam::Blue ? "BLUE" : "RED";
}

const char* WarUnitType::orderName(WarOrder order)
{
    switch (order) {
    case WarOrder::Move:         return "Move";
    case WarOrder::AttackMove:   return "AttackMove";
    case WarOrder::AttackUnit:   return "AttackTarget";
    case WarOrder::AttackCastle: return "Siege";
    case WarOrder::Patrol:       return "Patrol";
    case WarOrder::Hold:         return "Hold";
    case WarOrder::Follow:       return "Follow";
    case WarOrder::Gather:       return "Gather";
    case WarOrder::Guard:
    default:                     return "Guard";
    }
}

bool WarUnitType::isRanged(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d && d->attackType == "ranged";
}

bool WarUnitType::isMelee(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d && d->attackType == "melee";
}
