#include "war_unit_types.h"
#include "war_skills.h"

#include <cctype>
#include <string>

namespace {

const WarUnitDef* defOf(WarUnitKind kind)
{
    return WarSkills::instance().unit((int)kind);
}

} // namespace

const char* WarUnitType::name(WarUnitKind kind)
{
    const WarUnitDef* def = defOf(kind);
    return def ? def->name.c_str() : "Unknown";
}

const char* WarUnitType::resName(WarUnitKind kind)
{
    // units.csv 的 icon 形如 "unit_sword"; 素材 key 用小写去前缀。
    const WarUnitDef* def = defOf(kind);
    static std::string buf;
    if (!def)
        return "sword";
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
    return d ? d->cost : 30;
}

double WarUnitType::hp(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->hp : 100;
}

double WarUnitType::damage(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->damage : 10;
}

double WarUnitType::range(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->range : 40;
}

double WarUnitType::speed(WarUnitKind kind)
{
    const WarUnitDef* d = defOf(kind);
    return d ? d->speed : 50;
}

int WarUnitType::index(WarUnitKind kind)
{
    const int n = (int)kind;
    return n < 0 || n >= WarSkills::instance().unitCount() ? 0 : n;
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
    if (!d)
        return false;
    return d->weapon == "bow" || d->weapon == "crossbow";
}
