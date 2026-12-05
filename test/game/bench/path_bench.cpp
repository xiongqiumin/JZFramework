// path_bench: JZTilePathFinder 耗时 + 内存基准。
// 输出纯 ASCII (PowerShell 重定向读日志只认 ASCII)。
// 内存口径: GetProcessMemoryInfo 的 PrivateUsage(当前私有字节) 与
//           PeakPagefileUsage(进程生命周期内的提交峰值, 单调不减)。
//           表里的 dPeakKB = 本用例前后峰值之差; 若前面用例已经创下更高峰值,
//           本列会是 0 —— 这只说明"没刷新纪录", 不代表本用例没分配内存。
//           要拿某个用例的干净峰值, 用 "--case N" 单独起一个进程跑。
#include "JZTilePathFinder.h"
#include "JZHexPathFinder.h"
#include "JZImage.h"
#include "JZPixmap.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <windows.h>
#include <psapi.h>

namespace {

struct MemSample {
    size_t privKB = 0;
    size_t peakKB = 0;
};

MemSample sampleMem()
{
    MemSample out;
    PROCESS_MEMORY_COUNTERS_EX pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        out.privKB = (size_t)(pmc.PrivateUsage / 1024);
        out.peakKB = (size_t)(pmc.PeakPagefileUsage / 1024);
    }
    return out;
}

JZTileMap makeMap(int cols, int rows, int pattern)
{
    JZTileMap m;
    m.setTileset(JZTileset(JZPixmap::fromImage(JZImage::create(8, 8)), 8, 8));

    std::vector<int> tiles((size_t)cols * rows, -1);
    if (pattern == 1) {
        // 竖墙, 只留最下面一行缺口: 强制绕远路。
        for (int r = 0; r < rows - 1; ++r)
            tiles[(size_t)r * cols + cols / 2] = 0;
    } else if (pattern == 2) {
        // 规则隔断 + 周期缺口: 死路多, 考验启发式。
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                const bool wall = (c > 0 && c % 16 == 0 && r % 9 != 0) ||
                                  (r > 0 && r % 16 == 0 && c % 9 != 0);
                if (wall)
                    tiles[(size_t)r * cols + c] = 0;
            }
        }
    }
    m.setTiles(cols, rows, std::move(tiles));
    return m;
}

struct Case {
    const char* name;
    int n;
    bool hex;
    bool pointy;
    bool diagonal;
    int pattern;
    int reps;
};

void runCase(int index, const Case& c, size_t previousPeakKB)
{
    const MemSample before = sampleMem();
    double best = 0;
    double total = 0;
    size_t pathSize = 0;

    if (c.hex) {
        JZHexMap map;
        map.setTileset(JZTileset(JZPixmap::fromImage(JZImage::create(8, 8)), 8, 8));
        map.setOrientation(c.pointy ? JZHexMap::Orientation::Pointy
                                     : JZHexMap::Orientation::Flat);
        map.setTiles(0, 0, c.n - 1, c.n - 1, std::vector<int>((size_t)c.n * c.n, -1));
        JZHexPathFinder finder(map);
        for (int i = 0; i < c.reps; ++i) {
            std::vector<JZHexPathFinder::Cell> one;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = finder.find(0, 0, c.n - 1, c.n - 1, one);
            const auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (!ok)
                one.clear();
            if (i == 0 || ms < best)
                best = ms;
            total += ms;
            if (i == 0)
                pathSize = one.size();
        }
    } else {
        JZTileMap map = makeMap(c.n, c.n, c.pattern);
        JZTilePathFinder::Options opt;
        opt.rectDiagonal = c.diagonal;
        JZTilePathFinder finder(map, opt);
        for (int i = 0; i < c.reps; ++i) {
            std::vector<JZTilePathFinder::Cell> one;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = finder.find(0, 0, c.n - 1, c.n - 1, one);
            const auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (!ok)
                one.clear();
            if (i == 0 || ms < best)
                best = ms;
            total += ms;
            if (i == 0)
                pathSize = one.size();
        }
    }

    const MemSample mem = sampleMem();
    const size_t dPeak = mem.peakKB > previousPeakKB ? mem.peakKB - previousPeakKB : 0;
    const long long dPriv = (long long)mem.privKB - (long long)before.privKB;
    std::printf("%2d %-22s %6d %5d %9.3f %9.3f %6zu %9lld %9zu\n",
                index, c.name, c.n * c.n, c.reps, best, total / c.reps,
                pathSize, dPriv, dPeak);
}

} // namespace

int main(int argc, char* argv[])
{
    bool quick = false;
    int only = -1;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--quick") == 0)
            quick = true;
        else if (std::strcmp(argv[i], "--case") == 0 && i + 1 < argc)
            only = std::atoi(argv[++i]);
    }

    std::printf("path_bench: JZTilePathFinder time + memory (single query, start 0,0 -> N-1,N-1)\n");
    std::printf("%2s %-22s %6s %5s %9s %9s %6s %9s %9s\n",
                "#", "case", "cells", "reps", "min_ms", "avg_ms", "path", "dPrivKB", "dPeakKB");

    const std::vector<Case> cases = {
        {"rect4 open 64",      64,  false, false, false, 0, 5},
        {"rect4 open 256",    256,  false, false, false, 0, 3},
        {"rect4 open 1024",  1024,  false, false, false, 0, 1},
        {"rect4 wall 256",    256,  false, false, false, 1, 3},
        {"rect4 blocks 256",  256,  false, false, false, 2, 3},
        {"rect8 open 256",    256,  false, false, true,  0, 3},
        {"hex pointy 256",    256,  true,  true,  false, 0, 3},
        {"hex flat 256",      256,  true,  false, false, 0, 3},
    };
    size_t peakKB = sampleMem().peakKB;
    for (size_t i = 0; i < cases.size(); ++i) {
        const Case& c = cases[i];
        if ((quick && c.n > 256) || (only >= 0 && (int)i != only))
            continue;
        runCase((int)i, c, peakKB);
        peakKB = sampleMem().peakKB;
    }
    return 0;
}
