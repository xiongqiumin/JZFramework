// JZGame 测试统一入口: 一个区域一个 exe / 一条 ctest。
// 各用例文件只保留自己的 g_failed / 断言, 由这里顺序调度。
#include <cstdio>

#include "JZApplication.h"

extern int test_game_hex_map();
extern int test_game_tile_path();
extern int test_game_region_graph();
extern int test_game_behavior();
extern int test_game_shape();
extern int test_game_physics();
extern int test_game_resource_action();
extern int test_game_scene_stack();
extern int test_game_timer();
extern int test_war_skills();
extern int test_war_stats();

int main()
{
    JZApplication app;                  // scene_stack 等 UI 用例需要

    int failed = 0;
    const struct {
        const char* name;
        int (*fn)();
    } cases[] = {
        { "hex_map", test_game_hex_map },
        { "tile_path", test_game_tile_path },
        { "region_graph", test_game_region_graph },
        { "behavior", test_game_behavior },
        { "shape", test_game_shape },
        { "physics", test_game_physics },
        { "resource_action", test_game_resource_action },
        { "scene_stack", test_game_scene_stack },
        { "timer", test_game_timer },
        { "war_skills", test_war_skills },
        { "war_stats", test_war_stats },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        std::printf("\n===== [game] %s =====\n", cases[i].name);
        failed += cases[i].fn();
    }

    std::printf("\n[game] %s (%d case(s) failed)\n", failed ? "HAS FAIL" : "ALL PASS", failed);
    return failed == 0 ? 0 : 1;
}
