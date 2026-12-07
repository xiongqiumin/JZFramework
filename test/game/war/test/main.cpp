// war 数据层测试统一入口: 用例都在本目录, 单独一个 exe / 一条 ctest。
#include <cstdio>

#include "JZApplication.h"

extern int test_war_skills();
extern int test_war_stats();

int main()
{
    JZApplication app;   // 资源加载按应用目录解析, 与原 test_game 入口一致

    int failed = 0;
    const struct {
        const char* name;
        int (*fn)();
    } cases[] = {
        { "war_skills", test_war_skills },
        { "war_stats", test_war_stats },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        std::printf("\n===== [war] %s =====\n", cases[i].name);
        failed += cases[i].fn();
    }

    std::printf("\n[war] %s (%d case(s) failed)\n", failed ? "HAS FAIL" : "ALL PASS", failed);
    return failed == 0 ? 0 : 1;
}
