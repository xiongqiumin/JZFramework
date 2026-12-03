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

double toDouble(const std::string& s, double def = 0.0)
{
    if (s.empty()) return def;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    return end == s.c_str() ? def : v;
}

int toInt(const std::string& s, int def = 0)
{
    return (int)toDouble(s, def);
}

bool toBool(const std::string& s)
{
    return s == "1" || s == "true" || s == "True";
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

void WarSkills::loadUnits(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_units.clear();
    m_unitSkillIds.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "kind" || cols.size() < 8) continue;
        WarUnitDef d;
        d.kind = cols[0]; d.name = cols[1]; d.icon = cols[2];
        d.cost = toInt(cols[3]); d.hp = toDouble(cols[4]);
        d.damage = toDouble(cols[5]); d.range = toDouble(cols[6]);
        d.speed = toDouble(cols[7]);
        d.weapon = cols.size() > 8 ? cols[8] : "sword";
        d.gem = cols.size() > 9 ? cols[9] : "silver";
        m_units.push_back(d);
        m_unitSkillIds.push_back(cols.size() > 10 ? splitIds(cols[10]) : std::vector<std::string>());
    }
}

void WarSkills::loadSkillEffects(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_skillEffects.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "id" || cols.size() < 3) continue;
        WarSkillEffectDef d;
        d.id = cols[0];
        d.type = effectType(cols[1]);
        if (d.type == WarEffectType::None) continue;
        d.p1 = toDouble(cols[2]);
        d.p2 = cols.size() > 3 ? toDouble(cols[3]) : 0.0;
        d.p3 = cols.size() > 4 ? toDouble(cols[4]) : 0.0;
        d.s1 = cols.size() > 5 ? cols[5] : std::string();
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
        if (cols.empty() || cols[0] == "id" || cols.size() < 3) continue;
        WarSkillDef d;
        d.id = cols[0];
        d.trigger = triggerType(cols[1]);
        if (d.trigger == WarTrigger::None) continue;
        d.interval = toDouble(cols[2]);
        m_skills.push_back(d);
        m_skillFxIds.push_back(cols.size() > 3 ? splitIds(cols[3]) : std::vector<std::string>());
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
        if (cols.empty() || cols[0] == "id" || cols.size() < 8) continue;
        WarBuffDef d;
        d.id = cols[0];
        d.duration = toDouble(cols[1]);
        d.damage.add = toDouble(cols[2]);
        d.damage.mul = cols[3].empty() ? 1.0 : toDouble(cols[3], 1.0);
        d.moveSpeed.add = toDouble(cols[4]);
        d.moveSpeed.mul = cols[5].empty() ? 1.0 : toDouble(cols[5], 1.0);
        d.consumeOnHit = toBool(cols[6]);
        d.tickInterval = toDouble(cols[7]);
        d.onApply = {};   // ID -> 指针在 linkRefs 里绑
        d.onTick = {};
        m_buffs.push_back(d);
        m_buffApplyIds.push_back(cols.size() > 8 ? splitIds(cols[8]) : std::vector<std::string>());
        m_buffTickIds.push_back(cols.size() > 9 ? splitIds(cols[9]) : std::vector<std::string>());
        m_buffs.back().vfx = cols.size() > 10 ? cols[10] : std::string();
    }
}

void WarSkills::loadStars(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_stars.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "star" || cols.size() < 4) continue;
        WarStarTier t;
        t.star = toInt(cols[0]); t.xpRequired = toDouble(cols[1]);
        t.hpBonus = toDouble(cols[2]); t.damageBonus = toDouble(cols[3]);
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
        if (cols.empty() || cols[0] == "action" || cols.size() < 6) continue;
        WarAnimDef d;
        d.name = cols[0]; d.frames = toInt(cols[1]);
        d.firstDuration = toDouble(cols[2]); d.duration = toDouble(cols[3]);
        d.loop = toInt(cols[4]) != 0;
        // hit 列只配"有没有"; 命中帧统一在 C++ 层取最后一帧 (近战/远程一致)。
        d.hitFrame = (toInt(cols[5]) != 0) ? d.frames - 1 : -1;
        m_anims.push_back(d);
    }
}

void WarSkills::loadVfx(const std::string& text)
{
    const auto rows = jzParseCsv(text);
    m_vfx.clear();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto& cols = rows[r];
        if (cols.empty() || cols[0] == "key" || cols.size() < 5) continue;
        WarVfxDef d;
        d.key = cols[0]; d.frame = cols[1];
        d.count = toInt(cols[2]); d.size = toDouble(cols[3]); d.gravity = toDouble(cols[4]);
        m_vfx.push_back(d);
    }
}

void WarSkills::fillDefaults()
{
    // 效果表: 与 skill_effects.csv 同值
    if (m_skillEffects.empty()) {
        auto addEffect = [this](const char* id, WarEffectType type,
                                double p1, double p2, double p3, const char* s1) {
            WarSkillEffectDef e;
            e.id = id; e.type = type; e.p1 = p1; e.p2 = p2; e.p3 = p3; e.s1 = s1;
            m_skillEffects.push_back(e);
        };
        addEffect("crit_roll",    WarEffectType::RollMul,         0.20, 2.0, 0, "");
        addEffect("deal_damage",  WarEffectType::DealDamage,      0, 0, 0, "");
        addEffect("dot_burn",     WarEffectType::DealDamage,      6, 0, 0, "");
        addEffect("hot_regen",    WarEffectType::Heal,            8, 0, 0, "");
        addEffect("aoe_splash",   WarEffectType::AreaDamage,      80, 0.8, 0, "");
        addEffect("heal_pulse",   WarEffectType::AreaHeal,        120, 18, 0, "");
        addEffect("charge_buff",  WarEffectType::ApplyBuff,       0, 0, 0, "charge");
        addEffect("burn_buff",    WarEffectType::ApplyBuff,       0, 0, 0, "burn");
        addEffect("regen_buff",   WarEffectType::ApplyBuff,       0, 0, 0, "regen");
        addEffect("multi_arrow",  WarEffectType::SpawnProjectile, 2, 14, 1.0, "");
        addEffect("vfx_critical", WarEffectType::Vfx,             0, 0, 0, "critical");
        addEffect("vfx_multishot",WarEffectType::Vfx,             0, 0, 0, "multishot");
        addEffect("vfx_aoe",      WarEffectType::Vfx,             0, 0, 0, "aoe");
        addEffect("vfx_heal",     WarEffectType::Vfx,             0, 0, 0, "heal");
    }
    if (m_skills.empty()) {
        auto addSkill = [this](const char* id, WarTrigger trigger, double interval) {
            WarSkillDef s;
            s.id = id; s.trigger = trigger; s.interval = interval;
            m_skills.push_back(s);
        };
        addSkill("base_melee",  WarTrigger::OnHit,    0);
        addSkill("base_arrow",  WarTrigger::OnHit,    0);
        addSkill("crit_mod",    WarTrigger::OnHit,    0);
        addSkill("splash_mod",  WarTrigger::OnHit,    0);
        addSkill("charge_mod",  WarTrigger::OnAttack, 0);
        addSkill("heal_mod",    WarTrigger::OnTick,   1.5);
        addSkill("burn_mod",    WarTrigger::OnHit,    0);
        addSkill("regen_mod",   WarTrigger::OnAttack, 0);
    }
    if (m_buffs.empty()) {
        std::vector<std::string> emptyIds;
        WarBuffDef charge;
        charge.id = "charge"; charge.duration = 0.6;
        charge.damage.mul = 1.8; charge.moveSpeed.mul = 1.4;
        charge.consumeOnHit = true; charge.vfx = "charge";
        m_buffs.push_back(charge);
        m_buffApplyIds.push_back(emptyIds);
        m_buffTickIds.push_back(emptyIds);

        WarBuffDef burn;
        burn.id = "burn"; burn.duration = 3.0;
        burn.tickInterval = 0.5; burn.vfx = "critical";
        m_buffs.push_back(burn);
        m_buffApplyIds.push_back(emptyIds);
        std::vector<std::string> burnTicks;
        burnTicks.push_back("dot_burn");
        m_buffTickIds.push_back(burnTicks);

        WarBuffDef regen;
        regen.id = "regen"; regen.duration = 6.0;
        regen.tickInterval = 1.0; regen.vfx = "heal";
        m_buffs.push_back(regen);
        m_buffApplyIds.push_back(emptyIds);
        std::vector<std::string> regenTicks;
        regenTicks.push_back("hot_regen");
        m_buffTickIds.push_back(regenTicks);
    }
    if (m_units.empty()) {
        struct D { const char* kind; int cost; double hp, dmg, range, speed; const char* weapon; const char* gem; const char* skills; };
        static const D kDefs[] = {
            { "Sword", 30, 120, 16, 36, 58, "sword", "silver", "crit_mod;base_melee" },
            { "Archer", 45, 80, 12, 217, 48, "bow", "brown", "crit_mod;base_arrow" },
            { "Knight", 70, 180, 22, 44, 74, "lance", "silver", "charge_mod;base_melee;splash_mod" },
            { "Mage", 85, 70, 18, 180, 44, "staff", "cyan", "base_melee;splash_mod;burn_mod" },
            { "Priest", 60, 90, 6, 150, 50, "cross", "gold", "heal_mod;regen_mod" },
        };
        for (const auto& d : kDefs) {
            WarUnitDef u;
            u.kind = d.kind; u.name = d.kind; u.icon = std::string("unit_") + d.kind;
            u.cost = d.cost; u.hp = d.hp; u.damage = d.dmg;
            u.range = d.range; u.speed = d.speed;
            u.weapon = d.weapon; u.gem = d.gem;
            m_units.push_back(u);
            m_unitSkillIds.push_back(splitIds(d.skills));
        }
    }
    if (m_stars.empty()) {
        static const double kXp[] = { 40, 100, 180 };
        static const double kHp[] = { 0.20, 0.40, 0.60 };
        static const double kDmg[] = { 0.15, 0.30, 0.45 };
        for (int i = 0; i < 3; ++i) {
            WarStarTier t;
            t.star = i + 1; t.xpRequired = kXp[i];
            t.hpBonus = kHp[i]; t.damageBonus = kDmg[i];
            m_stars.push_back(t);
        }
    }
    if (m_anims.empty()) {
        auto addAnim = [this](const char* name, int frames,
                              double first, double dur, bool loop) {
            WarAnimDef a;
            a.name = name; a.frames = frames;
            a.firstDuration = first; a.duration = dur; a.loop = loop;
            a.hitFrame = (std::string(name) == "attack") ? frames - 1 : -1;
            m_anims.push_back(a);
        };
        addAnim("idle",   2, 0.30, 0.30, true);
        addAnim("move",   4, 0.15, 0.15, true);
        addAnim("attack", 3, 0.45, 0.225, false);
        addAnim("die",    2, 0.20, 0.20, false);
    }
    if (m_vfx.empty()) {
        auto addVfx = [this](const char* key, const char* frame,
                             int count, double size, double gravity) {
            WarVfxDef v;
            v.key = key; v.frame = frame;
            v.count = count; v.size = size; v.gravity = gravity;
            m_vfx.push_back(v);
        };
        addVfx("critical",  "orange",  6, 4, -20);
        addVfx("multishot", "gray",    3, 3, 20);
        addVfx("charge",    "yellow",  8, 5, -15);
        addVfx("aoe",       "cyan",   14, 6, -20);
        addVfx("heal",      "green",   6, 4, -20);
        addVfx("starup",    "yellow", 10, 5, -30);
    }
}

void WarSkills::linkRefs()
{
    static const struct { const char* skill; const char* fx[3]; } kSkillFx[] = {
        { "base_melee",  { "deal_damage", nullptr, nullptr } },
        { "base_arrow",  { "multi_arrow", "vfx_multishot", nullptr } },
        { "crit_mod",    { "crit_roll", "vfx_critical", nullptr } },
        { "splash_mod",  { "aoe_splash", "vfx_aoe", nullptr } },
        { "charge_mod",  { "charge_buff", nullptr, nullptr } },
        { "heal_mod",    { "heal_pulse", "vfx_heal", nullptr } },
        { "burn_mod",    { "burn_buff", "vfx_aoe", nullptr } },
        { "regen_mod",   { "regen_buff", "vfx_heal", nullptr } },
    };
    for (size_t i = 0; i < m_skills.size(); ++i) {
        WarSkillDef& s = m_skills[i];
        // 优先用 skills.csv 第 4 列的效果 ID 列表
        if (i < m_skillFxIds.size() && !m_skillFxIds[i].empty()) {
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
        } else {   // 表里没写才用默认组合
            for (const auto& combo : kSkillFx) {
                if (std::string(combo.skill) != s.id) continue;
                for (const char* f : combo.fx) {
                    if (!f) break;
                    if (const WarSkillEffectDef* e = skillEffect(f)) s.effects.push_back(e);
                }
                break;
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
        { "data/units.csv",          &WarSkills::loadUnits },
        { "data/skill_effects.csv",  &WarSkills::loadSkillEffects },
        { "data/skills.csv",         &WarSkills::loadSkills },
        { "data/buffs.csv",          &WarSkills::loadBuffs },
        { "data/stars.csv",          &WarSkills::loadStars },
        { "data/animations.csv",     &WarSkills::loadAnims },
        { "data/effects.csv",        &WarSkills::loadVfx },
    };
    m_issues.clear();
    m_usedDefaults = false;
    for (const Table& t : kTables) {
        std::string bytes;
        if (readTable(t.path, bytes)) {
            (this->*t.parser)(bytes);
        } else {
            m_usedDefaults = true;
            issue(WarResourceIssue::Warning, t.path, "missing table, using built-in defaults");
        }
    }
    fillDefaults();
    linkRefs();
    validate();
    std::printf("[war] data tables: units=%d effectDefs=%d skills=%d buffs=%d stars=%d anims=%d vfx=%d\n",
                (int)m_units.size(), (int)m_skillEffects.size(), (int)m_skills.size(),
                (int)m_buffs.size(), (int)m_stars.size(), (int)m_anims.size(), (int)m_vfx.size());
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
