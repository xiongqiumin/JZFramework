#ifndef WAR_SKILLS_H_
#define WAR_SKILLS_H_
#pragma once

#include <string>
#include <vector>

class JZGameResourceManager;

// ============================================================================
// war 玩法数据层 (组合式): 兵种 / 技能 / Buff / 升星 / 表现, 全部 CSV 读表。
//
// 组合式三层:
//   效果   WarSkillEffect —— 最小可复用单元 (伤害/治疗/范围/掷骰/挂Buff/发射/特效)
//   技能   WarSkillDef    —— 触发器 + 效果 ID 列表 (见 skills.csv)
//   Buff   WarBuffDef     —— 属性修饰器 + onTick 效果 ID 列表 (见 buffs.csv)
// 兵种只挂技能 ID 列表 (units.csv 的 skills 列), 加技能不用改代码。
//
// 表: units.csv / skill_effects.csv / skills.csv / buffs.csv / stars.csv
//     animations.csv / effects.csv (表现层粒子)
// 经 JZGameResourceManager::readFile 读; 缺表/缺列/非法值都是配置错误。
// 本文件不保存任何内置兵种/技能/Buff 默认值, 玩法数值完全由 CSV 决定。
// ============================================================================

// ---- 可复用的效果单元 ----
enum class WarEffectType
{
    None,
    RollMul,         // 掷骰成功则 ctx.value *= p1(概率) p2(倍数) —— 暴击
    DealDamage,      // 对 ctx.target 造成 ctx.value 伤害 (结算经验)
    AreaDamage,      // 对 ctx.target 周围 p1(半径) 内敌人造成 ctx.value * p2(倍率)
    Heal,            // 治疗 ctx.target, p1=治疗量
    AreaHeal,        // 治疗 ctx.source 周围 p1(半径) 内友军, p2=每跳治疗量
    ApplyBuff,       // 给 ctx.source 挂 s1 指定的 Buff
    SpawnProjectile, // 发射投射物: p1=箭数 p2=散布(度) p3=每箭伤害比例
    Vfx,             // 播放表现层粒子: s1 = effects.csv 的 key
};

struct WarSkillEffectDef
{
    std::string id;
    WarEffectType type = WarEffectType::None;
    double p1 = 0, p2 = 0, p3 = 0;
    std::string s1;   // 字符串参数 (ApplyBuff 的 buff id / Vfx 的 key)
};

// ---- 触发器 ----
enum class WarTrigger { None, OnAttack, OnHit, OnTick };

// 技能 = 触发器 + 一组效果 (ID 引用 WarSkillEffectDef)
struct WarSkillDef
{
    std::string id;
    WarTrigger trigger = WarTrigger::None;
    double interval = 0;   // OnTick 专用: 触发间隔(秒), <=0 则每逻辑步
    std::vector<const WarSkillEffectDef*> effects;
};

// 属性修饰: 先加减再乘倍率 (业界通用两段式)
struct WarStatMod
{
    double add = 0;
    double mul = 1.0;
    double apply(double base) const { return (base + add) * mul; }
};

// Buff = 属性修饰 + 生命周期效果列表 (复用同一套 WarEffectDef)
struct WarBuffDef
{
    std::string id;
    double duration = 0;          // 持续时间(秒)
    WarStatMod damage;            // 伤害修饰
    WarStatMod moveSpeed;         // 移速修饰
    bool consumeOnHit = false;    // 命中后立刻移除 (冲锋用)
    double tickInterval = 0;      // >0 时周期触发 onTick 效果 (DOT / HoT)
    std::vector<const WarSkillEffectDef*> onApply;  // 挂上时执行一次
    std::vector<const WarSkillEffectDef*> onTick;   // 每 tick 执行 (DOT/HoT 在这里)
    std::string vfx;              // 挂上时播放的特效 key (可空)
};

// 运行时实例 (挂在单位上, 引用数据表定义)
struct WarSkillInstance
{
    const WarSkillDef* def = nullptr;
    double tickLeft = 0;       // OnTick 冷却
};

struct WarBuffInstance
{
    const WarBuffDef* def = nullptr;
    double timeLeft = 0;
    double tickLeft = 0;       // 本实例的周期计时
    int applierId = -1;        // 施加者 id (DOT 伤害归属; -1 = 自己)
};

// 资源自检结果
struct WarResourceIssue
{
    enum Severity { Warning, Error };
    Severity severity = Warning;
    std::string table;
    std::string message;
};

// ---- 兵种 ----
// H3 生物属性 (生成表 h3_creatures.csv, 来自 H3bitmap.lod/CRTRAITS.TXT, 不入库)。
// 兵种的 hp/攻防/伤害/速度/造价/产量一律由它提供, units.csv 不再手写这些数值。
struct WarH3Creature
{
    std::string name;           // H3 生物名 (units.csv 的 h3 列按它查)
    int cost = 0, growth = 0;
    double hp = 0, speed = 0;
    int attack = 0, defense = 0;
    double damageMin = 0, damageMax = 0;
    int shots = 0;
    std::string abilities;      // 特技说明 (参照用, 不参与逻辑)
};

struct WarUnitDef
{
    std::string kind;
    std::string name;
    std::string icon;
    std::string h3Name;                 // units.csv: h3 列, 去 h3_creatures.csv 查数值
    std::string defName;                // units.csv: def 列, 素材导出用 (游戏不读)
    // 以下数值全部来自 h3_creatures.csv (linkRefs 里合并)
    int cost = 0;
    double hp = 0, damage = 0, range = 0, speed = 0;
    int attack = 0, defense = 0, growth = 0;
    int morale = 0, luck = 0;                 // -3..3 (units.csv)
    double damageMin = 0, damageMax = 0;
    std::string weapon;
    std::string gem;
    std::string attackType;             // units.csv: melee / ranged
    std::vector<const WarSkillDef*> skills;   // 技能 ID 列表 (可多个)
};

// 英雄四维 + 光环技能. hero_id 对应 units.csv 里 kind=Hero 的 hero_id。
struct WarHeroDef
{
    std::string id;
    std::string name;
    int power = 0;
    int knowledge = 0;
    int attack = 0;
    int defense = 0;
    int offense = 0;      // 攻击术等级 0..3
    int armorer = 0;      // 防御术等级 0..3
    int archery = 0;      // 箭术等级 0..3
    double auraRadius = 0;  // 格
};

struct WarStarTier
{
    int star = 0;
    double xpRequired = 0;
    double hpBonus = 0;
    double damageBonus = 0;
};

// ---- 表现层 ----
struct WarAnimDef
{
    std::string name;
    int frames = 0;
    double firstDuration = 0;
    double duration = 0;
    bool loop = false;
    // animations.csv 的 hit 列只配"有没有"; hitFrame 由 C++ 统一取 frames-1。
    int hitFrame = -1;
};

struct WarVfxDef
{
    std::string key;
    std::string frame;
    int count = 0;
    double size = 0;
    double gravity = 0;
};

class WarSkills
{
public:
    static WarSkills& instance();
    // 注入资源管理器并读表 (调用方持有实例); 不再在构造时读全局资源。
    void setResourceManager(JZGameResourceManager* res);
    void load();

    const WarUnitDef* unit(int kindIndex) const;
    const WarUnitDef* unit(const std::string& kind) const;
    int unitCount() const { return (int)m_units.size(); }
    // H3 生物属性 (按生物名查, 只查不建)
    const WarH3Creature* h3Creature(const std::string& name) const;
    size_t h3CreatureCount() const { return m_h3Creatures.size(); }

    const WarHeroDef* hero(const std::string& id) const;
    const WarHeroDef* hero(int index) const;
    int heroCount() const { return (int)m_heroes.size(); }

    const WarSkillEffectDef* skillEffect(const std::string& id) const;
    const WarSkillDef* skill(const std::string& id) const;
    const WarBuffDef* buff(const std::string& id) const;
    size_t effectDefCount() const { return m_skillEffects.size(); }
    size_t skillCount() const { return m_skills.size(); }
    size_t buffCount() const { return m_buffs.size(); }

    const WarAnimDef* animation(const std::string& name) const;
    size_t animationCount() const { return m_anims.size(); }
    const WarVfxDef* vfx(const std::string& key) const;
    size_t vfxCount() const { return m_vfx.size(); }
    // 兼容旧调用名 (表现层粒子查询)
    const WarVfxDef* effect(const std::string& key) const { return vfx(key); }

    int starForXp(double xp) const;
    void starBonus(int star, double& hp, double& damage) const;

    // 按 ID 列表实例化单位技能 (CSV 分号分隔解析在 load 时完成, 这里直接拷贝定义指针)
    std::vector<WarSkillInstance> makeSkillInstances(const WarUnitDef* def) const;

    // 启动资源自检: 表缺失/ID 重复/引用断链/参数非法。load() 末尾自动跑并打印。
    const std::vector<WarResourceIssue>& issues() const { return m_issues; }
    int errorCount() const;
    int warningCount() const;

private:
    WarSkills() = default;
    void loadH3Creatures(const std::string& text);
    void loadUnits(const std::string& text);
    void loadHeroes(const std::string& text);
    void loadSkillEffects(const std::string& text);
    void loadSkills(const std::string& text);
    void loadBuffs(const std::string& text);
    void loadStars(const std::string& text);
    void loadAnims(const std::string& text);
    void loadVfx(const std::string& text);
    void linkRefs();          // ID -> 指针 关联 (表加载顺序无关)
    void validate();
    void issue(WarResourceIssue::Severity sev, const char* table, const std::string& msg);
    void rowIssue(const char* table, size_t row, const std::string& msg);
    std::vector<std::string> splitIds(const std::string& s) const;

    std::vector<WarSkillEffectDef> m_skillEffects;
    std::vector<WarSkillDef> m_skills;
    std::vector<WarBuffDef> m_buffs;
    std::vector<WarH3Creature> m_h3Creatures;
    std::vector<WarUnitDef> m_units;
    std::vector<WarHeroDef> m_heroes;
    std::vector<WarStarTier> m_stars;
    std::vector<WarAnimDef> m_anims;
    std::vector<WarVfxDef> m_vfx;
    // ID 列表暂存 (linkRefs 前, 分别与 m_units / m_skills / m_buffs 同序)
    std::vector<std::vector<std::string>> m_unitSkillIds;
    std::vector<std::vector<std::string>> m_skillFxIds;
    std::vector<std::vector<std::string>> m_buffApplyIds;
    std::vector<std::vector<std::string>> m_buffTickIds;
    std::vector<WarResourceIssue> m_issues;
    JZGameResourceManager* m_res = nullptr;   // 调用方持有
};

#endif // WAR_SKILLS_H_
