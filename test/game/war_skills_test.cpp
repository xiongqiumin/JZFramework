// war 组合式玩法数据层自检: CSV / 基础技能组合 / Buff / 升星 / 表现层。
#include "war_map_config.h"
#include "war_skills.h"
#include "JZDocument/JZCsv.h"
#include "JZGameResourceManager.h"
#include "JZPlatform.h"

#include <cstdio>
#include <string>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

bool hasEffect(const WarSkillDef* skill, const std::string& id)
{
    if (!skill) return false;
    for (const WarSkillEffectDef* fx : skill->effects)
        if (fx && fx->id == id) return true;
    return false;
}

int skillIndex(const WarUnitDef* unit, const std::string& id)
{
    if (!unit) return -1;
    for (size_t i = 0; i < unit->skills.size(); ++i)
        if (unit->skills[i] && unit->skills[i]->id == id) return (int)i;
    return -1;
}

} // namespace

int test_war_skills()
{
    // CSV 解析: 注释/空行/引号/逗号
    const std::string text =
        "# comment\n"
        "a,b,c\n"
        "1,\"x,y\", 3 \n"
        "\n";
    const auto rows = jzParseCsv(text);
    check(rows.size() == 2, "war csv skips comments and blank lines");
    check(rows.size() > 0 && rows[0].size() == 3 && rows[0][0] == "a",
          "war csv parses header");
    check(rows.size() > 1 && rows[1][1] == "x,y", "war csv handles quoted comma");
    check(rows.size() > 1 && rows[1][2] == "3", "war csv trims spaces");

    JZGameResourceManager res;
    check(res.loadManifest(JZPlatform::applicationDirPath() +
                           "/war_assets/manifest.json"), "war manifest loads");
    WarSkills& skills = WarSkills::instance();
    skills.setResourceManager(&res);
    check(skills.unitCount() == 5, "war data has 5 unit kinds");

    // 基础技能库: 6 个原子技能, 每个只做一件事
    check(skills.effectDefCount() >= 14, "effect defs loaded");
    check(skills.skillCount() == 8, "8 basic skills loaded");
    check(skills.buffCount() == 3, "3 buff defs loaded");

    const WarSkillDef* melee = skills.skill("base_melee");
    check(melee && melee->trigger == WarTrigger::OnHit && hasEffect(melee, "deal_damage"),
          "base_melee is a single-effect attack block");
    const WarSkillDef* arrow = skills.skill("base_arrow");
    check(arrow && hasEffect(arrow, "multi_arrow"), "base_arrow fires projectiles");
    const WarSkillDef* crit = skills.skill("crit_mod");
    check(crit && hasEffect(crit, "crit_roll") && !hasEffect(crit, "deal_damage"),
          "crit_mod only modifies, no damage of its own");
    const WarSkillDef* splash = skills.skill("splash_mod");
    check(splash && hasEffect(splash, "aoe_splash"), "splash_mod is a reusable aoe block");
    const WarSkillDef* charge = skills.skill("charge_mod");
    check(charge && charge->trigger == WarTrigger::OnAttack &&
          hasEffect(charge, "charge_buff"), "charge_mod triggers on attack");
    const WarSkillDef* heal = skills.skill("heal_mod");
    check(heal && heal->trigger == WarTrigger::OnTick && heal->interval > 0 &&
          hasEffect(heal, "heal_pulse"), "heal_mod is periodic");

    // 复用: deal_damage 只定义在 base_melee 里, 所有近战兵种共享同一份指针
    const WarSkillEffectDef* dd = skills.skillEffect("deal_damage");
    check(dd && dd->type == WarEffectType::DealDamage, "dealDamage effect definition");
    check(melee && hasEffect(melee, "deal_damage"), "attack block uses shared damage effect");

    // Buff: 两段式属性 + 命中消费
    const WarBuffDef* chargeBuff = skills.buff("charge");
    check(chargeBuff && chargeBuff->damage.mul > 1 && chargeBuff->moveSpeed.mul > 1 &&
          chargeBuff->consumeOnHit, "charge buff has modifiers and consume-on-hit");
    check(chargeBuff && chargeBuff->damage.add == 0 && chargeBuff->damage.apply(100) > 100,
          "stat mod applies add-then-mul");

    // DOT / HoT: 周期效果复用 skill_effects
    const WarBuffDef* burn = skills.buff("burn");
    check(burn && burn->tickInterval > 0 && burn->onTick.size() == 1 &&
          burn->onTick[0] && burn->onTick[0]->id == "dot_burn",
          "burn buff ticks a shared damage effect");
    const WarBuffDef* regen = skills.buff("regen");
    check(regen && regen->tickInterval > 0 && regen->onTick.size() == 1 &&
          regen->onTick[0] && regen->onTick[0]->type == WarEffectType::Heal,
          "regen buff ticks a heal effect");
    const WarSkillEffectDef* dot = skills.skillEffect("dot_burn");
    check(dot && dot->type == WarEffectType::DealDamage && dot->p1 > 0,
          "dot_burn uses fixed damage parameter");

    // 基础组合: 每个兵种挂多个基础技能, 修饰类排在伤害类前面
    const WarUnitDef* sword = skills.unit("Sword");
    check(sword && sword->skills.size() == 2, "sword combines 2 blocks");
    check(skillIndex(sword, "crit_mod") >= 0 && skillIndex(sword, "base_melee") >= 0 &&
          skillIndex(sword, "crit_mod") < skillIndex(sword, "base_melee"),
          "sword: crit_mod before base_melee");

    const WarUnitDef* archer = skills.unit("Archer");
    check(archer && archer->skills.size() == 2 &&
          skillIndex(archer, "crit_mod") < skillIndex(archer, "base_arrow"),
          "archer: crit_mod before base_arrow");

    const WarUnitDef* knight = skills.unit("Knight");
    check(knight && knight->skills.size() == 3, "knight combines 3 blocks");
    check(knight && knight->attackType == "melee", "knight is configured as melee");
    check(knight && knight->range >= 64, "knight lance has extended attack range");
    const WarUnitDef* archerCfg = skills.unit("Archer");
    check(archerCfg && archerCfg->attackType == "ranged" &&
          archerCfg->attackType != knight->attackType,
          "attack type comes from units.csv, not weapon fallback");
    check(skillIndex(knight, "charge_mod") >= 0 &&
          skillIndex(knight, "base_melee") >= 0 &&
          skillIndex(knight, "splash_mod") >= 0,
          "knight: charge + melee + splash");

    const WarUnitDef* mage = skills.unit("Mage");
    check(mage && mage->skills.size() == 3 &&
          skillIndex(mage, "base_melee") < skillIndex(mage, "splash_mod") &&
          skillIndex(mage, "burn_mod") >= 0,
          "mage: melee then splash, plus burn buff");

    const WarUnitDef* priest = skills.unit("Priest");
    check(priest && priest->skills.size() == 2 &&
          skillIndex(priest, "heal_mod") >= 0 && skillIndex(priest, "regen_mod") >= 0,
          "priest uses periodic heal and regen buff");

    // 运行时实例: 每个技能独立实例, OnTick 冷却独立
    const auto insts = skills.makeSkillInstances(knight);
    check(insts.size() == 3 && insts[0].def && insts[0].def->trigger == WarTrigger::OnAttack,
          "skill instances preserve unit order");
    const auto priestInsts = skills.makeSkillInstances(priest);
    check(priestInsts.size() == 2 && priestInsts[0].def &&
          priestInsts[0].def->interval > 0 && priestInsts[0].tickLeft > 0,
          "onTick instance carries its own timer");

    check(skills.starForXp(0) == 0, "zero xp = zero star");
    check(skills.starForXp(50) == 1, "xp 50 = 1 star");
    check(skills.starForXp(120) == 2, "xp 120 = 2 stars");
    check(skills.starForXp(200) == 3, "xp 200 = 3 stars");
    double hpB = 0, dmgB = 0;
    skills.starBonus(3, hpB, dmgB);
    check(hpB > 0 && dmgB > 0, "3-star gives positive bonuses");

    // 表现层: 动画表 / 粒子表 / 兵种外形
    const WarAnimDef* attack = skills.animation("attack");
    check(attack && attack->frames == 3 && attack->hitFrame == attack->frames - 1,
          "attack hit frame is always the last frame");
    const WarAnimDef* idle = skills.animation("idle");
    check(idle && idle->hitFrame == -1, "no hit flag means no hit event");
    check(skills.vfx("aoe") && skills.vfx("aoe")->frame == "cyan",
          "vfx table drives particle color");
    check(sword && sword->weapon == "sword" && mage && mage->weapon == "staff",
          "unit weapon shape comes from table");

    // 固定地图: 蓝方单阵营 + 单位初始命令 (参考 path_cross_demo 的格子坐标)
    WarMapConfig fixed;
    std::string mapErr;
    const char* fixedJson =
        "{\"name\":\"blue only\",\"players\":1,\"size\":{\"cols\":20,\"rows\":12},"
        "\"blocked\":[[5,5]],\"mines\":[[8,6]],"
        "\"units\":[{\"id\":1,\"team\":\"blue\","
        "\"kind\":\"Castle\",\"at\":[1.5,10.5]},"
        "{\"id\":2,\"team\":\"blue\",\"kind\":\"Knight\",\"at\":[3.5,9.5],"
        "\"command\":{\"type\":\"move\",\"goal\":[7.5,9.5]}}]}";
    check(parseWarMapConfig(fixedJson, fixed, mapErr), "fixed map json parses");
    check(fixed.cols == 20 && fixed.rows == 12 && fixed.tiles.size() == 240,
          "fixed map keeps size and semantic tiles");
    check(fixed.players == 1 && fixed.castles.size() == 1 &&
          fixed.castles[0].team == WarTeam::Blue,
          "fixed map declares one player and one castle unit");
    check(fixed.units.size() == 1 &&
          fixed.units[0].command.type == WarMapUnitCommand::Type::Move,
          "fixed map parses initial unit command");

    WarMapConfig eliminated;
    std::string eliminatedErr;
    const char* singlePlayerEliminate =
        "{\"size\":{\"cols\":10,\"rows\":8},\"players\":1,"
        "\"units\":[{\"id\":1,\"team\":\"blue\",\"kind\":\"Castle\",\"at\":[1.5,6.5]}],"
        "\"victory\":{\"type\":\"eliminate_all\",\"team\":\"blue\"}}";
    check(!parseWarMapConfig(singlePlayerEliminate, eliminated, eliminatedErr) &&
          eliminatedErr.find("opposing team") != std::string::npos,
          "single-team map rejects eliminate_all");

    // 启动资源自检: 当前 assets 应零错误
    check(skills.errorCount() == 0, "assets pass resource self-check (no errors)");
    check(skills.warningCount() == 0, "all data tables present (no warnings)");

    std::printf("war_skills_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
