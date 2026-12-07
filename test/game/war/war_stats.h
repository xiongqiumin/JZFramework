#ifndef WAR_STATS_H_
#define WAR_STATS_H_
#pragma once

#include <cstdio>
#include <map>
#include <string>

// war 战斗统计: 为调参提供数据支撑, 不参与玩法逻辑。
// 两个聚合维度:
//   队伍 x 兵种 —— 看哪个兵种在输出/承伤/治疗上贡献了多少
//   效果 ID     —— 看暴击/AOE/DOT/HoT/箭矢各自贡献了多少伤害
// 战斗结束时 report() 打印文本报告; writeJson() 导出结构化数据供脚本批量对比。
class WarBattleStats
{
public:
    static const int kTeamCount = 2;
    static const int kKindCount = 5;

    struct UnitRow
    {
        double damage = 0;      // 造成的单位伤害
        double healing = 0;     // 治疗量
        int kills = 0;
        int hits = 0;           // 命中帧次数
        int swings = 0;         // 出手次数
        int recruited = 0;      // 招募数
    };

    struct EffectRow
    {
        int hits = 0;           // 触发次数
        double damage = 0;      // 该效果造成的伤害
        double healing = 0;     // 该效果造成的治疗
        double bonus = 0;       // 修饰类效果带来的额外伤害 (如暴击)
    };

    void reset();

    void recordSwing(int team, int kind);
    void recordHit(int team, int kind);
    void recordOrphanHit();
    void recordDamage(int team, int kind, const std::string& effect, double amount);
    void recordHealing(int team, int kind, const std::string& effect, double amount);
    void recordBonus(const std::string& effect, double amount);
    void recordKill(int team, int kind);
    void recordRecruit(int team, int kind);
    void recordGoldSpent(int team, double amount);
    void recordCastleDamage(int team, double amount);

    void finish(int winnerTeam, double elapsed);
    bool finished() const { return m_finished; }

    // 文本报告 (stdout); 详细程度: 0=汇总 1=含兵种/效果明细
    void report(FILE* file, int detail = 1) const;
    // JSON 导出: 供外部脚本对比不同参数配置
    bool writeJson(const std::string& path) const;

    double totalDamage(int team) const;
    double totalHealing(int team) const;
    int totalKills(int team) const;
    int totalRecruited(int team) const;

private:
    UnitRow m_units[kTeamCount][kKindCount];
    std::map<std::string, EffectRow> m_byId;   // 效果 ID -> 贡献
    double m_goldSpent[kTeamCount] = {};
    double m_castleDamage[kTeamCount] = {};
    int m_orphanHits = 0;
    int m_winner = 0;
    double m_elapsed = 0;
    bool m_finished = false;
};

#endif // WAR_STATS_H_
