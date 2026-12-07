#include "war_skills.h"

#include "JZDocument/JZCsv.h"
#include "JZGameResourceManager.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace {

std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

bool parseDouble(const std::string& s, double& out)
{
    const std::string v = trim(s);
    if (v.empty())
        return false;
    char* end = nullptr;
    const double d = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || *end != '\0')
        return false;
    out = d;
    return true;
}

bool parseInt(const std::string& s, int& out)
{
    const std::string v = trim(s);
    if (v.empty())
        return false;
    char* end = nullptr;
    const long n = std::strtol(v.c_str(), &end, 10);
    if (end == v.c_str() || *end != '\0')
        return false;
    out = (int)n;
    return true;
}

bool parseBool(const std::string& s, bool& out)
{
    if (s == "1") { out = true; return true; }
    if (s == "0") { out = false; return true; }
    return false;
}

WarEffectType effectType(const std::string& s)
{
    if (s == "rollMul")         return WarEffectType::RollMul;
    if (s == "dealDamage")      return WarEffectType::DealDamage;
    if (s == "areaDamage")      return WarEffectType::AreaDamage;
    if (s == "heal")            return WarEffectType::Heal;
    if (s == "areaHeal")        return WarEffectType::AreaHeal;
    if (s == "applyBuff")       return WarEffectType::ApplyBuff;
    if (s == "spawnProjectile") return WarEffectType::SpawnProjectile;
    if (s == "vfx")             return WarEffectType::Vfx;
    return WarEffectType::None;
}

WarTrigger triggerType(const std::string& s)
{
    if (s == "onAttack") return WarTrigger::OnAttack;
    if (s == "onHit")    return WarTrigger::OnHit;
    if (s == "onTick")   return WarTrigger::OnTick;
    return WarTrigger::None;
}

} // namespace

WarSkills& WarSkills::instance()
{
    static WarSkills inst;
    return inst;
}

std::vector<std::string> WarSkills::splitIds(const std::string& s) const
{
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t end = s.find(';', start);
        const std::string part = trim(s.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (!part.empty()) out.push_back(part);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

void WarSkills::loadH3Creatures(const std::string& text)
{
    // 生成表: name,hp,speed,attack,defense,damage_min,damage_max,cost,growth,
    //         shots,fight_value,ai_value,abilities  (后 4 列只有 shots 用到)
    const auto rows = jzParseCsv(text);
    m_h3Creatures.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "name") continue;
        if (cols.size() < 9) {
            rowIssue("h3_creatures.csv", r + 1, "needs 9 columns");
            continue;
        }
        WarH3Creature c;
        c.name = cols[0];
        bool ok = parseDouble(cols[1], c.hp) && parseDouble(cols[2], c.speed) &&
                  parseInt(cols[3], c.attack) && parseInt(cols[4], c.defense) &&
                  parseDouble(cols[5], c.damageMin) && parseDouble(cols[6], c.damageMax) &&
                  parseInt(cols[7], c.cost) && parseInt(cols[8], c.growth);
        if (cols.size() > 9)
            parseInt(cols[9], c.shots);
        if (cols.size() > 12)
            c.abilities = cols[12];
        if (!ok || c.name.empty() || c.hp <= 0 || c.damageMin <= 0 ||
            c.damageMax < c.damageMin || c.growth <= 0) {
            rowIssue("h3_creatures.csv", r + 1, "invalid or missing field");
            continue;
        }
        m_h3Creatures.push_back(c);
    }
}

void WarSkills::loadUnits(const std::string& text)
{
    // units.csv 只放项目自己的配置; hp/攻防/伤害/速度/造价/产量由 h3 列到
    // h3_creatures.csv 里取 (linkRefs 合并), 数值不再手写在这张表。
    const auto rows = jzParseCsv(text);
    m_units.clear();
    m_unitSkillIds.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "kind") continue;
        if (cols.size() < 12) {
            rowIssue("units.csv", r + 1, "needs 12 columns");
            continue;
        }
        WarUnitDef d;
        d.kind = cols[0]; d.name = cols[1]; d.icon = cols[2]; d.h3Name = cols[3];
        d.defName = cols[4];
        bool ok = parseDouble(cols[5], d.range) &&
                  parseInt(cols[6], d.morale) && parseInt(cols[7], d.luck);
        d.weapon = cols[8]; d.gem = cols[9]; d.attackType = cols[10];
        const auto ids = splitIds(cols[11]);
        if (d.kind.empty() || d.name.empty() || d.icon.empty() || d.weapon.empty() ||
            d.attackType != "melee" && d.attackType != "ranged" || ids.empty() ||
            d.range < 0 || d.morale < -3 || d.morale > 3 || d.luck < -3 || d.luck > 3) {
            ok = false;
        }
        if (!ok) {
            rowIssue("units.csv", r + 1, "invalid or missing field");
            continue;
        }
        m_units.push_back(d);
        m_unitSkillIds.push_back(ids);
    }
}

void WarSkills::loadHeroes(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_heroes.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "id") continue;
        if (cols.size() < 10) {
            rowIssue("heroes.csv", r + 1, "needs 10 columns");
            continue;
        }
        WarHeroDef d;
        d.id = cols[0]; d.name = cols[1];
        bool ok = parseInt(cols[2], d.power) && parseInt(cols[3], d.knowledge) &&
                  parseInt(cols[4], d.attack) && parseInt(cols[5], d.defense) &&
                  parseInt(cols[6], d.offense) && parseInt(cols[7], d.armorer) &&
                  parseInt(cols[8], d.archery) && parseDouble(cols[9], d.auraRadius);
        if (d.id.empty() || d.auraRadius <= 0) ok = false;
        if (!ok) {
            rowIssue("heroes.csv", r + 1, "invalid or missing field");
            continue;
        }
        m_heroes.push_back(d);
    }
}

void WarSkills::loadSkillEffects(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_skillEffects.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "id") continue;
        if (cols.size() < 6) {
            rowIssue("skill_effects.csv", r + 1, "needs 6 columns");
            continue;
        }
        WarSkillEffectDef d;
        d.id = cols[0];
        d.type = effectType(cols[1]);
        if (d.id.empty() || d.type == WarEffectType::None ||
            !parseDouble(cols[2], d.p1) || !parseDouble(cols[3], d.p2) ||
            !parseDouble(cols[4], d.p3)) {
            rowIssue("skill_effects.csv", r + 1, "invalid or missing field");
            continue;
        }
        d.s1 = cols[5];
        m_skillEffects.push_back(d);
    }
}

void WarSkills::loadSkills(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_skills.clear();
    m_skillFxIds.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "id") continue;
        if (cols.size() < 4) {
            rowIssue("skills.csv", r + 1, "needs 4 columns");
            continue;
        }
        WarSkillDef d;
        d.id = cols[0];
        d.trigger = triggerType(cols[1]);
        const auto ids = splitIds(cols[3]);
        if (d.id.empty() || d.trigger == WarTrigger::None ||
            !parseDouble(cols[2], d.interval) || ids.empty()) {
            rowIssue("skills.csv", r + 1, "invalid or missing field");
            continue;
        }
        m_skills.push_back(d);
        m_skillFxIds.push_back(ids);
    }
}

void WarSkills::loadBuffs(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_buffs.clear();
    m_buffApplyIds.clear();
    m_buffTickIds.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "id") continue;
        if (cols.size() < 11) {
            rowIssue("buffs.csv", r + 1, "needs 11 columns");
            continue;
        }
        WarBuffDef d;
        d.id = cols[0];
        const bool ok = parseDouble(cols[1], d.duration) &&
                        parseDouble(cols[2], d.damage.add) &&
                        parseDouble(cols[3], d.damage.mul) &&
                        parseDouble(cols[4], d.moveSpeed.add) &&
                        parseDouble(cols[5], d.moveSpeed.mul) &&
                        parseBool(cols[6], d.consumeOnHit) &&
                        parseDouble(cols[7], d.tickInterval);
        if (!ok || d.id.empty()) {
            rowIssue("buffs.csv", r + 1, "invalid or missing field");
            continue;
        }
        d.onApply = {};   // ID -> 指针在 linkRefs 里绑
        d.onTick = {};
        d.vfx = cols[10];
        m_buffs.push_back(d);
        m_buffApplyIds.push_back(splitIds(cols[8]));
        m_buffTickIds.push_back(splitIds(cols[9]));
    }
}

void WarSkills::loadStars(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_stars.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "star") continue;
        if (cols.size() < 4) {
            rowIssue("stars.csv", r + 1, "needs 4 columns");
            continue;
        }
        WarStarTier t;
        if (!parseInt(cols[0], t.star) || !parseDouble(cols[1], t.xpRequired) ||
            !parseDouble(cols[2], t.hpBonus) || !parseDouble(cols[3], t.damageBonus)) {
            rowIssue("stars.csv", r + 1, "invalid or missing field");
            continue;
        }
        m_stars.push_back(t);
    }
    std::sort(m_stars.begin(), m_stars.end(),
              [](const WarStarTier& a, const WarStarTier& b) { return a.xpRequired < b.xpRequired; });
}

void WarSkills::loadAnims(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_anims.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "action") continue;
        if (cols.size() < 6) {
            rowIssue("animations.csv", r + 1, "needs 6 columns");
            continue;
        }
        WarAnimDef d;
        d.name = cols[0];
        bool loop = false, hit = false;
        if (!parseInt(cols[1], d.frames) || !parseDouble(cols[2], d.firstDuration) ||
            !parseDouble(cols[3], d.duration) || !parseBool(cols[4], loop) ||
            !parseBool(cols[5], hit) || d.name.empty() || d.frames <= 0) {
            rowIssue("animations.csv", r + 1, "invalid or missing field");
            continue;
        }
        d.loop = loop;
        // hit 列只配"有没有"; 命中帧由表里的 frames 决定。
        d.hitFrame = hit ? d.frames - 1 : -1;
        m_anims.push_back(d);
    }
}

void WarSkills::loadVfx(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_vfx.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "key") continue;
        if (cols.size() < 5) {
            rowIssue("effects.csv", r + 1, "needs 5 columns");
            continue;
        }
        WarVfxDef d;
        d.key = cols[0]; d.frame = cols[1];
        if (!parseInt(cols[2], d.count) || !parseDouble(cols[3], d.size) ||
            !parseDouble(cols[4], d.gravity) || d.key.empty() || d.frame.empty()) {
            rowIssue("effects.csv", r + 1, "invalid or missing field");
            continue;
        }
        m_vfx.push_back(d);
    }
}


void WarSkills::linkRefs()
{
    // 技能 -> 效果: 只按 skills.csv 第 4 列绑定, 没有内置组合。
    for (size_t i = 0; i < m_skills.size(); ++i) {
        WarSkillDef& s = m_skills[i];
        for (const std::string& id : m_skillFxIds[i]) {
            if (const WarSkillEffectDef* e = skillEffect(id)) {
                s.effects.push_back(e);
            } else {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "skill '%s' references unknown effect '%s'",
                              s.id.c_str(), id.c_str());
                issue(WarResourceIssue::Error, "skills.csv", buf);
            }
        }
    }
    // Buff -> onApply / onTick 效果: 与技能同款绑定
    for (size_t i = 0; i < m_buffs.size(); ++i) {
        if (i < m_buffApplyIds.size())
            for (const std::string& id : m_buffApplyIds[i]) {
                if (const WarSkillEffectDef* e = skillEffect(id)) m_buffs[i].onApply.push_back(e);
                else issue(WarResourceIssue::Error, "buffs.csv",
                           "buff '" + m_buffs[i].id + "' references unknown effect '" + id + "'");
            }
        if (i < m_buffTickIds.size())
            for (const std::string& id : m_buffTickIds[i]) {
                if (const WarSkillEffectDef* e = skillEffect(id)) m_buffs[i].onTick.push_back(e);
                else issue(WarResourceIssue::Error, "buffs.csv",
                           "buff '" + m_buffs[i].id + "' references unknown effect '" + id + "'");
            }
    }
    // 单位 -> 技能: 用加载时暂存的 ID 列表
    for (size_t i = 0; i < m_units.size() && i < m_unitSkillIds.size(); ++i) {
        if (!m_units[i].skills.empty()) continue;
        for (const std::string& id : m_unitSkillIds[i]) {
            if (const WarSkillDef* s = skill(id)) m_units[i].skills.push_back(s);
            else issue(WarResourceIssue::Error, "units.csv",
                       "unit '" + m_units[i].kind + "' references unknown skill '" + id + "'");
        }
    }
    // 单位 -> H3 生物属性: hp/攻防/伤害/速度/造价/产量全部来自 h3_creatures.csv。
    // 名字对不上就是配置错误 (启动会因此报错退出), 不做任何兜底。
    for (WarUnitDef& u : m_units) {
        if (u.h3Name.empty()) {
            if (u.kind != "Hero")
                issue(WarResourceIssue::Error, "units.csv",
                      "unit '" + u.kind + "' has empty h3 column");
            continue;
        }
        const WarH3Creature* c = h3Creature(u.h3Name);
        if (!c) {
            issue(WarResourceIssue::Error, "units.csv",
                  "unit '" + u.kind + "' references unknown h3 creature '" + u.h3Name +
                  "' (data/h3_creatures.csv)");
            continue;
        }
        u.cost = c->cost;
        u.hp = c->hp;
        u.speed = c->speed;
        u.attack = c->attack;
        u.defense = c->defense;
        u.damageMin = c->damageMin;
        u.damageMax = c->damageMax;
        u.damage = (c->damageMin + c->damageMax) * 0.5;
        u.growth = c->growth;
    }
}

void WarSkills::setResourceManager(JZGameResourceManager* res)
{
    m_res = res;
    load();
}

void WarSkills::load()
{
    auto readTable = [this](const char* file, std::string& bytes) {
        return m_res && m_res->readFile(file, bytes);
    };
    struct Table { const char* path; void (WarSkills::*parser)(const std::string&); };
    static const Table kTables[] = {
        { "data/h3_creatures.csv",   &WarSkills::loadH3Creatures },   // 兵种数值来源
        { "data/units.csv",          &WarSkills::loadUnits },
        { "data/heroes.csv",         &WarSkills::loadHeroes },
        { "data/skill_effects.csv",  &WarSkills::loadSkillEffects },
        { "data/skills.csv",         &WarSkills::loadSkills },
        { "data/buffs.csv",          &WarSkills::loadBuffs },
        { "data/stars.csv",          &WarSkills::loadStars },
        { "data/animations.csv",     &WarSkills::loadAnims },
        { "data/effects.csv",        &WarSkills::loadVfx },
    };
    m_issues.clear();
    m_skillEffects.clear();
    m_skills.clear();
    m_skillFxIds.clear();
    m_buffs.clear();
    m_buffApplyIds.clear();
    m_buffTickIds.clear();
    m_h3Creatures.clear();
    m_units.clear();
    m_unitSkillIds.clear();
    m_heroes.clear();
    m_stars.clear();
    m_anims.clear();
    m_vfx.clear();
    for (const Table& t : kTables) {
        std::string bytes;
        if (readTable(t.path, bytes))
            (this->*t.parser)(bytes);
        else
            issue(WarResourceIssue::Error, t.path, "missing required table");
    }
    linkRefs();
    validate();
    std::printf("[war] data tables: units=%d h3creatures=%d effectDefs=%d skills=%d "
                "buffs=%d stars=%d anims=%d vfx=%d\n",
                (int)m_units.size(), (int)m_h3Creatures.size(), (int)m_skillEffects.size(),
                (int)m_skills.size(), (int)m_buffs.size(), (int)m_stars.size(),
                (int)m_anims.size(), (int)m_vfx.size());
    std::printf("[war] resource check: %d error(s), %d warning(s)\n", errorCount(), warningCount());
    for (const WarResourceIssue& i : m_issues)
        std::printf("[war]   %s %s: %s\n",
                    i.severity == WarResourceIssue::Error ? "ERROR" : "WARN ",
                    i.table.c_str(), i.message.c_str());
    std::fflush(stdout);
}

const WarUnitDef* WarSkills::unit(int kindIndex) const
{
    return kindIndex >= 0 && kindIndex < (int)m_units.size() ? &m_units[kindIndex] : nullptr;
}

const WarUnitDef* WarSkills::unit(const std::string& kind) const
{
    for (const auto& u : m_units) if (u.kind == kind) return &u;
    return nullptr;
}

const WarH3Creature* WarSkills::h3Creature(const std::string& name) const
{
    for (const auto& c : m_h3Creatures) if (c.name == name) return &c;
    return nullptr;
}

const WarHeroDef* WarSkills::hero(const std::string& id) const
{
    for (const auto& h : m_heroes) if (h.id == id) return &h;
    return nullptr;
}

const WarHeroDef* WarSkills::hero(int index) const
{
    return index >= 0 && index < (int)m_heroes.size() ? &m_heroes[index] : nullptr;
}

const WarSkillEffectDef* WarSkills::skillEffect(const std::string& id) const
{
    for (const auto& e : m_skillEffects) if (e.id == id) return &e;
    return nullptr;
}

const WarSkillDef* WarSkills::skill(const std::string& id) const
{
    for (const auto& s : m_skills) if (s.id == id) return &s;
    return nullptr;
}

const WarBuffDef* WarSkills::buff(const std::string& id) const
{
    for (const auto& b : m_buffs) if (b.id == id) return &b;
    return nullptr;
}

const WarAnimDef* WarSkills::animation(const std::string& name) const
{
    for (const auto& a : m_anims) if (a.name == name) return &a;
    return nullptr;
}

const WarVfxDef* WarSkills::vfx(const std::string& key) const
{
    for (const auto& v : m_vfx) if (v.key == key) return &v;
    return nullptr;
}

std::vector<WarSkillInstance> WarSkills::makeSkillInstances(const WarUnitDef* def) const
{
    std::vector<WarSkillInstance> out;
    if (!def) return out;
    for (const WarSkillDef* s : def->skills) {
        if (!s) continue;
        WarSkillInstance inst;
        inst.def = s;
        inst.tickLeft = s->interval > 0 ? s->interval : 0;
        out.push_back(inst);
    }
    return out;
}

int WarSkills::starForXp(double xp) const
{
    int star = 0;
    for (const auto& t : m_stars)
        if (xp >= t.xpRequired) star = t.star;
    return star;
}

void WarSkills::starBonus(int star, double& hp, double& damage) const
{
    hp = damage = 0;
    for (const auto& t : m_stars) {
        if (t.star <= star) { hp = t.hpBonus; damage = t.damageBonus; }
    }
}

void WarSkills::issue(WarResourceIssue::Severity sev, const char* table, const std::string& msg)
{
    WarResourceIssue i;
    i.severity = sev; i.table = table; i.message = msg;
    m_issues.push_back(i);
}

void WarSkills::rowIssue(const char* table, size_t row, const std::string& msg)
{
    char buf[192];
    std::snprintf(buf, sizeof(buf), "row %zu: %s", row, msg.c_str());
    issue(WarResourceIssue::Error, table, buf);
}

int WarSkills::errorCount() const
{
    int n = 0;
    for (const auto& i : m_issues) if (i.severity == WarResourceIssue::Error) ++n;
    return n;
}

int WarSkills::warningCount() const
{
    int n = 0;
    for (const auto& i : m_issues) if (i.severity == WarResourceIssue::Warning) ++n;
    return n;
}

void WarSkills::validate()
{
    // ID 唯一性
    const auto unique = [&](const char* table, const std::vector<std::string>& ids) {
        for (size_t i = 0; i < ids.size(); ++i)
            for (size_t j = i + 1; j < ids.size(); ++j)
                if (ids[i] == ids[j]) {
                    char buf[160];
                    std::snprintf(buf, sizeof(buf), "duplicate id '%s'", ids[i].c_str());
                    issue(WarResourceIssue::Error, table, buf);
                }
    };
    std::vector<std::string> ids;
    for (const auto& e : m_skillEffects) ids.push_back(e.id);
    unique("skill_effects.csv", ids);
    ids.clear();
    for (const auto& s : m_skills) ids.push_back(s.id);
    unique("skills.csv", ids);
    ids.clear();
    for (const auto& b : m_buffs) ids.push_back(b.id);
    unique("buffs.csv", ids);
    ids.clear();
    for (const auto& u : m_units) ids.push_back(u.kind);
    unique("units.csv", ids);
    ids.clear();
    for (const auto& v : m_vfx) ids.push_back(v.key);
    unique("effects.csv", ids);

    // 引用完整性
    for (const WarUnitDef& u : m_units) {
        if (u.skills.empty())
            issue(WarResourceIssue::Error, "units.csv", "unit '" + u.kind + "' has no skill");
    }
    for (const WarSkillDef& s : m_skills) {
        if (s.effects.empty())
            issue(WarResourceIssue::Error, "skills.csv", "skill '" + s.id + "' has no effect");
        if (s.trigger == WarTrigger::OnTick && s.interval <= 0)
            issue(WarResourceIssue::Error, "skills.csv", "onTick skill '" + s.id + "' needs positive interval");
    }
    for (const WarBuffDef& b : m_buffs) {
        if (b.duration <= 0)
            issue(WarResourceIssue::Error, "buffs.csv", "buff '" + b.id + "' needs positive duration");
        if (b.damage.mul <= 0 || b.moveSpeed.mul <= 0)
            issue(WarResourceIssue::Error, "buffs.csv", "buff '" + b.id + "' has non-positive multiplier");
        if (b.tickInterval > 0 && b.onTick.empty())
            issue(WarResourceIssue::Warning, "buffs.csv", "buff '" + b.id + "' ticks but has no onTick effect");
        if (b.tickInterval <= 0 && !b.onTick.empty())
            issue(WarResourceIssue::Error, "buffs.csv", "buff '" + b.id + "' has onTick effects but no interval");
    }
    for (const WarSkillEffectDef& e : m_skillEffects) {
        if (e.type == WarEffectType::RollMul && (e.p1 < 0 || e.p1 > 1 || e.p2 <= 0))
            issue(WarResourceIssue::Error, "skill_effects.csv",
                  "rollMul '" + e.id + "' needs chance in [0,1] and positive multiplier");
        if ((e.type == WarEffectType::AreaDamage || e.type == WarEffectType::AreaHeal) && e.p1 <= 0)
            issue(WarResourceIssue::Error, "skill_effects.csv", "area effect '" + e.id + "' needs positive radius");
        if (e.type == WarEffectType::ApplyBuff && !buff(e.s1))
            issue(WarResourceIssue::Error, "skill_effects.csv",
                  "applyBuff '" + e.id + "' references unknown buff '" + e.s1 + "'");
        if (e.type == WarEffectType::Vfx && !vfx(e.s1))
            issue(WarResourceIssue::Error, "skill_effects.csv",
                  "vfx '" + e.id + "' references unknown particle '" + e.s1 + "'");
    }
}
