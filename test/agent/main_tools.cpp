// ---------------------------------------------------------------------------
// agent 工具测试入口: 一个区域一个 exe / 一条 ctest
//
//   用法: test_agent_tools            (顺序跑全部用例, ctest 走这条)
//         test_agent_tools <case>     (单跑一个用例, 便于定位)
//
// 只收**自包含**的用例(临时工作区/本地 shell/进程内 JSON-RPC, 无模型、无网络)。
// 需要真实模型的仍独立: test_agent / test_agent_compress / test_image / test_mcpclient,
// 以及 fdb_v3_text / five_chess 两个跑批程序。
// ---------------------------------------------------------------------------
#include <cstdio>
#include <cstring>

#include "JZApplication.h"

typedef int (*JzAgentTestFn)(int argc, char *argv[]);

struct JzAgentTestCase
{
    const char *name;
    JzAgentTestFn fn;
};

extern int test_code_tools(int argc, char *argv[]);
extern int test_loopdetect(int argc, char *argv[]);
extern int test_terminal_tools(int argc, char *argv[]);
extern int test_agenttoolbridge(int argc, char *argv[]);
extern int test_omni(int argc, char *argv[]);

static const JzAgentTestCase kCases[] = {
    { "code_tools", test_code_tools },
    { "omni", test_omni },
    { "loopdetect", test_loopdetect },
    { "terminal_tools", test_terminal_tools },
    { "agenttoolbridge", test_agenttoolbridge },
};

static int runAll()
{
    JZApplication app;
    int failed = 0;
    char prog[] = "test_agent_tools";
    char *args[2] = { prog, nullptr };
    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++)
    {
        printf("\n===== [agent] %s =====\n", kCases[i].name);
        fflush(stdout);
        failed += kCases[i].fn(1, args);
    }
    printf("\n[agent] %s (%d case(s) failed)\n", failed ? "HAS FAIL" : "ALL PASS", failed);
    return failed == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "all") == 0)
        return runAll();

    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++)
    {
        if (strcmp(argv[1], kCases[i].name) != 0)
            continue;

        JZApplication app;
        return kCases[i].fn(argc - 1, argv + 1);
    }

    printf("用法: %s [all|<case>]\n可用用例:\n", argv[0]);
    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++)
        printf("  %s\n", kCases[i].name);
    return 2;
}
