// ---------------------------------------------------------------------------
// JS 引擎测试入口: 一个区域一个 exe / 一条 ctest
//
//   用法: test_jsengine            (顺序跑全部用例, ctest 走这条)
//         test_jsengine <case>     (单跑一个用例, 便于定位)
//
// 模式同 test/net: 一个 main、一个 JZApplication、一次 jzco_init。
// 各用例文件只保留自己的 g_fail / 断言, 不再各自建 app 或初始化协程调度器。
// ---------------------------------------------------------------------------
#include <cstdio>
#include <cstring>

#include "JZApplication.h"
#include "JZCo.h"

typedef int (*JzTestFn)(int argc, char *argv[]);

struct JzTestCase
{
    const char *name;
    JzTestFn fn;
    const char *fixedArg;
};

extern int test_jsengine(int argc, char *argv[]);
extern int test_jsnet(int argc, char *argv[]);
extern int test_jssqlite(int argc, char *argv[]);
extern int test_jsmodbus(int argc, char *argv[]);
extern int test_jsworker(int argc, char *argv[]);

#ifdef JZ_TEST_HAS_WIDGET
extern int test_jsui(int argc, char *argv[]);
extern int test_load_ui(int argc, char *argv[]);
#endif

#ifdef JZ_TEST_HAS_CU
extern int test_jscu(int argc, char *argv[]);
#endif

static const JzTestCase kCases[] = {
    { "engine", test_jsengine, nullptr },
    { "net", test_jsnet, nullptr },
    { "sqlite", test_jssqlite, nullptr },
    { "modbus", test_jsmodbus, nullptr },
    { "worker", test_jsworker, nullptr },
#ifdef JZ_TEST_HAS_CU
    { "jscu", test_jscu, nullptr },   // 先跑: 虚拟桌面后不留真实窗口状态
#endif
#ifdef JZ_TEST_HAS_WIDGET
    { "ui", test_jsui, nullptr },
    { "load_ui.basic", test_load_ui, JZ_TEST_LOAD_UI_BASIC },
    { "load_ui.menubar", test_load_ui, JZ_TEST_LOAD_UI_MENUBAR },
    { "load_ui.containers", test_load_ui, JZ_TEST_LOAD_UI_CONTAINERS },
#endif
};

static int runCase(const JzTestCase &c, const char *userArg)
{
    const char *arg = userArg ? userArg : c.fixedArg;
    char *args[3] = { const_cast<char *>(c.name),
                      const_cast<char *>(arg ? arg : ""),
                      nullptr };
    return c.fn(arg ? 2 : 1, args);
}

static int runAll()
{
    int failed = 0;
    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++)
    {
        printf("\n===== [jsengine] %s =====\n", kCases[i].name);
        fflush(stdout);
        failed += runCase(kCases[i], nullptr);
    }
    printf("\n[jsengine] %s (%d case(s) failed)\n", failed ? "HAS FAIL" : "ALL PASS", failed);
    return failed == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    JZApplication app;
    jzco_init();                       // JZCoScheduler 全局唯一, 整个进程只做一次

    if (argc < 2 || strcmp(argv[1], "all") == 0)
        return runAll();

    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++)
    {
        if (strcmp(argv[1], kCases[i].name) == 0)
            return kCases[i].fn(argc - 1, argv + 1);
    }

    printf("用法: %s [all|<case>]\n可用用例:\n", argv[0]);
    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++)
        printf("  %s\n", kCases[i].name);
    return 2;
}
