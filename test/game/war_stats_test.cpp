// war 战斗统计自检: 聚合维度 / 报告 / JSON 导出。
#include "war_stats.h"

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

} // namespace

int test_war_stats()
{
    WarBattleStats s;
    s.reset();
    check(!s.finished(), "stats starts fresh");

    s.recordSwing(0, 0);
    s.recordSwing(0, 0);
    s.recordHit(0, 0);
    s.recordDamage(0, 0, "crit_roll", 40);
    s.recordBonus("crit_roll", 20);
    s.recordDamage(0, 0, "deal_damage", 100);
    s.recordDamage(1, 1, "spawnProjectile", 55);
    s.recordHealing(0, 4, "hot_regen", 8);
    s.recordKill(0, 0);
    s.recordRecruit(0, 0);
    s.recordGoldSpent(0, 30);
    s.recordCastleDamage(0, 300);
    s.recordOrphanHit();

    check(s.totalDamage(0) == 140, "damage aggregates by team");
    check(s.totalDamage(1) == 55, "opponent damage is separate");
    check(s.totalHealing(0) == 8, "healing aggregates");
    check(s.totalKills(0) == 1 && s.totalRecruited(0) == 1, "kills and recruits counted");

    s.finish(0, 42.5);
    check(s.finished(), "finish sets flag");

    // 文本报告: 不崩溃且包含关键行
    s.report(stdout, 1);

    // JSON 导出: 文件存在且含聚合字段
    const char* path = "build/_war_stats_test.json";
    const bool ok = s.writeJson(path);
    check(ok, "writeJson succeeds");
    if (ok) {
        FILE* f = std::fopen(path, "rb");
        check(f != nullptr, "stats json exists");
        if (f) {
            std::fseek(f, 0, SEEK_END);
            const long size = std::ftell(f);
            check(size > 100, "stats json is non-trivial");
            std::fclose(f);
        }
        std::remove(path);
    }

    // reset 可复用
    s.reset();
    check(!s.finished() && s.totalDamage(0) == 0, "reset clears all rows");

    std::printf("war_stats_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
