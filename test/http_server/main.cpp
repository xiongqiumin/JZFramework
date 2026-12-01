// ---------------------------------------------------------------------------
// HTTP 测试入口: 一个区域一个 exe / 一条 ctest
//
//   用法: test_http            (顺序跑全部用例, ctest 走这条)
//         test_http <case>     (单跑一个用例, 便于定位)
//
// 约定: 用例函数不要自己 new JZApplication —— 这里统一建一个再调用。
// ---------------------------------------------------------------------------
#include <cstdio>
#include <cstring>

#include "JZApplication.h"

typedef int (*JZHttpTestFn)();

struct JZHttpTestCase
{
    const char *name;
    JZHttpTestFn fn;
};

// 各用例入口(原来的 int main(), 去掉了 JZApplication)
extern int test_static_files();
extern int test_http_all();
extern int test_compress();
extern int test_cookie();
extern int test_peer();
extern int test_route();
extern int test_routing();
extern int test_https();
extern int test_https_mtls();

static const JZHttpTestCase kCases[] = {
    { "static", test_static_files },
    { "sse_echo", test_http_all },
    { "compress", test_compress },
    { "cookie", test_cookie },
    { "peer", test_peer },
    { "route", test_route },
    { "routing", test_routing },
    { "https", test_https },
    { "https_mtls", test_https_mtls },
};

static int runAll()
{
    JZApplication app;
    int failed = 0;
    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++)
    {
        printf("\n===== [http_server] %s =====\n", kCases[i].name);
        fflush(stdout);
        failed += kCases[i].fn();
    }
    printf("\n[http_server] %s (%d case(s) failed)\n", failed ? "HAS FAIL" : "ALL PASS", failed);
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
        return kCases[i].fn();
    }

    printf("用法: %s [all|<case>]\n可用用例:\n", argv[0]);
    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); i++)
        printf("  %s\n", kCases[i].name);
    return 2;
}
