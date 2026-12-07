#include "war_stats.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

const char* teamName(int team) { return team == 0 ? "BLUE" : "RED"; }

const char* kindName(int kind)
{
    static const char* kNames[] = { "Sword", "Archer", "Knight", "Mage", "Priest" };
    return kind >= 0 && kind < 5 ? kNames[kind] : "?";
}

} // namespace

void WarBattleStats::reset()
{
    for (int t = 0; t < kTeamCount; ++t) {
        m_goldSpent[t] = 0;
        m_castleDamage[t] = 0;
        for (int k = 0; k < kKindCount; ++k)
            m_units[t][k] = UnitRow();
    }
    m_byId.clear();
    m_orphanHits = 0;
    m_winner = 0;
    m_elapsed = 0;
    m_finished = false;
}

void WarBattleStats::recordSwing(int team, int kind)
{
    if (team < 0 || team >= kTeamCount || kind < 0 || kind >= kKindCount) return;
    ++m_units[team][kind].swings;
}

void WarBattleStats::recordHit(int team, int kind)
{
    if (team < 0 || team >= kTeamCount || kind < 0 || kind >= kKindCount) return;
    ++m_units[team][kind].hits;
}

void WarBattleStats::recordOrphanHit()
{
    ++m_orphanHits;
}

void WarBattleStats::recordDamage(int team, int kind, const std::string& effect, double amount)
{
    if (amount <= 0 || effect.empty()) return;
    if (team >= 0 && team < kTeamCount && kind >= 0 && kind < kKindCount)
        m_units[team][kind].damage += amount;
    EffectRow& row = m_byId[effect];
    ++row.hits;
    row.damage += amount;
}

void WarBattleStats::recordHealing(int team, int kind, const std::string& effect, double amount)
{
    if (effect.empty()) return;
    // 即使目标满血(实际治疗 0)也记触发次数 —— 调参时用来看 Buff 覆盖率。
    EffectRow& row = m_byId[effect];
    ++row.hits;
    if (amount <= 0) return;
    if (team >= 0 && team < kTeamCount && kind >= 0 && kind < kKindCount)
        m_units[team][kind].healing += amount;
    row.healing += amount;
}

void WarBattleStats::recordBonus(const std::string& effect, double amount)
{
    if (amount <= 0 || effect.empty()) return;
    m_byId[effect].bonus += amount;
}

void WarBattleStats::recordKill(int team, int kind)
{
    if (team < 0 || team >= kTeamCount || kind < 0 || kind >= kKindCount) return;
    ++m_units[team][kind].kills;
}

void WarBattleStats::recordRecruit(int team, int kind)
{
    if (team < 0 || team >= kTeamCount || kind < 0 || kind >= kKindCount) return;
    ++m_units[team][kind].recruited;
}

void WarBattleStats::recordGoldSpent(int team, double amount)
{
    if (team < 0 || team >= kTeamCount) return;
    m_goldSpent[team] += amount;
}

void WarBattleStats::recordCastleDamage(int team, double amount)
{
    if (team < 0 || team >= kTeamCount) return;
    m_castleDamage[team] += amount;
}

void WarBattleStats::finish(int winnerTeam, double elapsed)
{
    m_winner = winnerTeam == 1 ? 1 : 0;
    m_elapsed = elapsed;
    m_finished = true;
}

double WarBattleStats::totalDamage(int team) const
{
    double sum = 0;
    if (team < 0 || team >= kTeamCount) return 0;
    for (int k = 0; k < kKindCount; ++k) sum += m_units[team][k].damage;
    return sum;
}

double WarBattleStats::totalHealing(int team) const
{
    double sum = 0;
    if (team < 0 || team >= kTeamCount) return 0;
    for (int k = 0; k < kKindCount; ++k) sum += m_units[team][k].healing;
    return sum;
}

int WarBattleStats::totalKills(int team) const
{
    int sum = 0;
    if (team < 0 || team >= kTeamCount) return 0;
    for (int k = 0; k < kKindCount; ++k) sum += m_units[team][k].kills;
    return sum;
}

int WarBattleStats::totalRecruited(int team) const
{
    int sum = 0;
    if (team < 0 || team >= kTeamCount) return 0;
    for (int k = 0; k < kKindCount; ++k) sum += m_units[team][k].recruited;
    return sum;
}

void WarBattleStats::report(FILE* file, int detail) const
{
    if (!file) file = stdout;
    std::fprintf(file, "===== [war] BATTLE STATS =====\n");
    std::fprintf(file, "winner %s   duration %.1fs   orphanHits %d\n",
                 teamName(m_winner), m_elapsed, m_orphanHits);

    std::fprintf(file, "%-5s %7s %6s %6s %6s %9s %9s %10s %9s %8s\n",
                 "team", "swings", "hits", "kills", "recru", "damage",
                 "healing", "castleDmg", "goldSpent", "dps");
    for (int t = 0; t < kTeamCount; ++t) {
        int swings = 0, hits = 0;
        for (int k = 0; k < kKindCount; ++k) {
            swings += m_units[t][k].swings;
            hits += m_units[t][k].hits;
        }
        const double dmg = totalDamage(t);
        const double dps = m_elapsed > 0 ? dmg / m_elapsed : 0;
        std::fprintf(file, "%-5s %7d %6d %6d %6d %9.0f %9.0f %10.0f %9.0f %8.1f\n",
                     teamName(t), swings, hits, totalKills(t), totalRecruited(t),
                     dmg, totalHealing(t), m_castleDamage[t], m_goldSpent[t], dps);
    }

    if (detail <= 0) {
        std::fprintf(file, "================================\n");
        return;
    }

    std::fprintf(file, "\n%-5s %-7s %8s %7s %7s %7s %6s %6s %7s\n",
                 "team", "kind", "damage", "share", "healing", "kills", "hits", "swing", "recru");
    for (int t = 0; t < kTeamCount; ++t) {
        const double total = std::max(1.0, totalDamage(t));
        for (int k = 0; k < kKindCount; ++k) {
            const UnitRow& r = m_units[t][k];
            if (!r.damage && !r.healing && !r.kills && !r.recruited) continue;
            std::fprintf(file, "%-5s %-7s %8.0f %6.1f%% %7.0f %7d %6d %6d %7d\n",
                         teamName(t), kindName(k), r.damage,
                         r.damage / total * 100.0, r.healing, r.kills,
                         r.hits, r.swings, r.recruited);
        }
    }

    // 效果贡献: 按伤害降序, 便于一眼看出哪个参数最敏感
    struct Pair { std::string id; EffectRow row; };
    std::vector<Pair> rows;
    for (const auto& kv : m_byId) rows.push_back({ kv.first, kv.second });
    std::sort(rows.begin(), rows.end(), [](const Pair& a, const Pair& b) {
        return a.row.damage + a.row.bonus > b.row.damage + b.row.bonus;
    });
    double sumDamage = 0, sumBonus = 0, sumHeal = 0;
    for (const Pair& r : rows) {
        sumDamage += r.row.damage;
        sumBonus += r.row.bonus;
        sumHeal += r.row.healing;
    }
    std::fprintf(file, "\n%-18s %6s %9s %7s %9s %8s\n",
                 "effect", "hits", "damage", "share", "bonus", "healing");
    for (const Pair& r : rows) {
        const double total = std::max(1.0, sumDamage);
        std::fprintf(file, "%-18s %6d %9.0f %6.1f%% %9.0f %8.0f\n",
                     r.id.c_str(), r.row.hits, r.row.damage,
                     r.row.damage / total * 100.0, r.row.bonus, r.row.healing);
    }
    std::fprintf(file, "%-18s %6s %9.0f %7s %9.0f %8.0f\n",
                 "TOTAL", "-", sumDamage, "100%", sumBonus, sumHeal);
    std::fprintf(file, "================================\n");
    std::fflush(file);
}

bool WarBattleStats::writeJson(const std::string& path) const
{
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return false;
    std::fprintf(f, "{\n  \"winner\": \"%s\",\n  \"duration\": %.3f,\n  \"orphanHits\": %d,\n",
                 teamName(m_winner), m_elapsed, m_orphanHits);
    std::fprintf(f, "  \"teams\": [\n");
    for (int t = 0; t < kTeamCount; ++t) {
        std::fprintf(f, "    {\"name\": \"%s\", \"goldSpent\": %.1f, \"castleDamage\": %.1f, \"units\": [\n",
                     teamName(t), m_goldSpent[t], m_castleDamage[t]);
        for (int k = 0; k < kKindCount; ++k) {
            const UnitRow& r = m_units[t][k];
            std::fprintf(f, "      {\"kind\": \"%s\", \"damage\": %.1f, \"healing\": %.1f, "
                            "\"kills\": %d, \"hits\": %d, \"swings\": %d, \"recruited\": %d}%s\n",
                         kindName(k), r.damage, r.healing, r.kills, r.hits,
                         r.swings, r.recruited, k + 1 < kKindCount ? "," : "");
        }
        std::fprintf(f, "    ]}%s\n", t + 1 < kTeamCount ? "," : "");
    }
    std::fprintf(f, "  ],\n  \"effects\": {\n");
    size_t idx = 0;
    for (const auto& kv : m_byId) {
        const EffectRow& r = kv.second;
        std::fprintf(f, "    \"%s\": {\"hits\": %d, \"damage\": %.1f, \"bonus\": %.1f, \"healing\": %.1f}%s\n",
                     kv.first.c_str(), r.hits, r.damage, r.bonus, r.healing,
                     ++idx < m_byId.size() ? "," : "");
    }
    std::fprintf(f, "  }\n}\n");
    return std::fclose(f) == 0;
}
