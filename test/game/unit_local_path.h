#ifndef UNIT_LOCAL_PATH_H_
#define UNIT_LOCAL_PATH_H_

#include "JZTileMap.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

// ============================================================================
// UnitLocalPath —— 单位"局部绕路"的共用实现
//
// 使用方: test/game/path_cross_demo.cpp (CrossScene) 与
//         test/game/mini_games/war/war_scene.cpp (WarScene)
// 两边只提供"地形能不能站"和"周围有哪些单位", 算法只有这一份 ——
// 以前各写一份, 改一边忘一边, 行为和参数就慢慢跑偏了。
//
// 做法 (细网格, 不是 64px 瓦片):
//   1) 窗口: 脚下细格为中心 ±span 格; 细格边长 = 一个身位 (2*radius)
//      —— 一格就是一个单位宽, 于是"侧移最小单位"就是 24px 而不是 64px
//   2) 逐格算两件事: 站得下吗 (地形 + 其它单位) / 拥挤度 (离别人多近)
//   3) 同一张表上跑两遍 A*: 一遍偏右手边、一遍偏左手边 -> 两条候选
//   4) 按代价反比加权随机挑一条 (sidePrior 可以让"各走右手边"占更大权重)
//   5) 视线化简: 能直连就把中间点砍掉, 交给调用方逐点走
//
// ⚠ 只决定"这几步怎么走", 不改全局路径; 走完由调用方重新要一次全局 A* 路径。
// ⚠ 单位只是"站不下的位置", 不是"不可走的格子" —— 这是刻意的:
//   一格装得下 5 个单位, 标死会造出不存在的死路。
// ============================================================================
class UnitLocalPath
{
public:
    typedef std::pair<int, int> Cell;      // 大格 (瓦片) 坐标
    typedef std::pair<double, double> Point;

    struct Params
    {
        int span = 6;                     // 窗口半径 (细格) => 13x13 = 169 格
        double congestionWeight = 1.5;    // 越挤越贵 (拥挤度 1 => 步价 x2.5)
        double congestionRadius = 48.0;   // 拥挤影响半径 (细网格尺度, px)
        double clearance = 0.0;           // 与其它单位保持的距离; <=0 用 2*radius+4
        double probe = 20.0;              // 前方这么远还走得动就不绕
        double sideBias = 0.4;            // 两遍 A* 的侧向偏置 (一左一右, 破镜像)
        double sidePrior = 0.0;           // 0 = 两条候选纯随机; 调大更偏"各走右手边"
    };

    // 其它单位 (当成圆; 只影响可行性/代价, 不做精确分离)
    struct Blocker
    {
        double x = 0.0;
        double y = 0.0;
        double r = 12.0;
    };

    struct Input
    {
        const JZTileMap* map = nullptr;            // 用来换算格心 / 世界->格
        double x = 0.0, y = 0.0;                   // 自己位置
        double radius = 12.0;                      // 自己的碰撞半径 (定细格边长)
        Cell goalCell{0, 0};                       // 最终终点格 (下一个路点已在身后时定朝向)
        const std::vector<Cell>* path = nullptr;   // 全局路径 (大格)
        size_t pathIndex = 0;                      // 当前要走的那个路点
        const std::vector<Blocker>* blockers = nullptr;   // 其它单位 (不含自己)
        // 两条候选里挑一条用的随机数状态 (splitmix32)。只在真要挑的时候推进它 ——
        // 所以"这次没算出候选"不会白消耗随机流。传 nullptr 就是取中间值 (确定性)。
        std::uint32_t* rng = nullptr;
        // 地形能不能站 (不含单位): war 还要查城堡/金矿, 测试台只查水/山与边界
        std::function<bool(double, double)> terrainOk;
    };

    struct Result
    {
        std::vector<Point> path;   // 微路径 (世界坐标点列, 不含自己当前位置)
        int picked = 0;            // 0 = 用了偏右手边那条, 1 = 偏左手边那条
    };

    // 返回 false = 不用/算不出局部微路径 (调用方继续沿全局路径走)
    static bool plan(const Input& in, const Params& p, Result& out);
};

#endif // UNIT_LOCAL_PATH_H_
