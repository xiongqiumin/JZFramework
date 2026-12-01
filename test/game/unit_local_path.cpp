#include "unit_local_path.h"

#include <algorithm>
#include <cmath>

namespace {

double dist2(double ax, double ay, double bx, double by)
{
    const double dx = ax - bx;
    const double dy = ay - by;
    return dx * dx + dy * dy;
}

// 这个位置站得下吗: 地形 + 所有单位圆 (细网格口径, 与 canStand 一致)
bool standable(const UnitLocalPath::Input& in, double x, double y)
{
    if (!in.terrainOk || !in.terrainOk(x, y))
        return false;
    if (!in.blockers)
        return true;
    const std::vector<UnitLocalPath::Blocker>& bs = *in.blockers;
    for (size_t i = 0; i < bs.size(); ++i) {
        const double rr = in.radius + bs[i].r;
        if (dist2(x, y, bs[i].x, bs[i].y) < rr * rr)
            return false;
    }
    return true;
}

// 线段走得过去吗: 每 4px 采样。
// 起点可能已经贴着对方 (刚被顶住时两人只差 26px): 这时不能要求满 clearance,
// 只要求"别比现在更近" —— 否则任何候选都过不了, 侧身根本发不出去。
bool segmentClear(const UnitLocalPath::Input& in, double clearance,
                  double ax, double ay, double bx, double by)
{
    const double dx = bx - ax;
    const double dy = by - ay;
    const double len = std::sqrt(dx * dx + dy * dy);
    int steps = (int)std::ceil(len / 4.0);
    if (steps < 1)
        steps = 1;
    for (int i = 0; i <= steps; ++i) {
        const double t = (double)i / (double)steps;
        const double x = ax + dx * t;
        const double y = ay + dy * t;
        if (!in.terrainOk || !in.terrainOk(x, y))
            return false;
        if (!in.blockers)
            continue;
        const std::vector<UnitLocalPath::Blocker>& bs = *in.blockers;
        for (size_t k = 0; k < bs.size(); ++k) {
            const double dStart = std::sqrt(dist2(ax, ay, bs[k].x, bs[k].y));
            double need = clearance;
            const double limit = dStart - 1.0;
            if (limit < need)
                need = limit > 0.0 ? limit : 0.0;
            if (dist2(x, y, bs[k].x, bs[k].y) < need * need)
                return false;
        }
    }
    return true;
}

// splitmix32 -> [0,1)。用 LCG 的话相邻种子 (1,2,3...) 的第一个输出几乎一样,
// "两条候选随机挑一条"会退化成永远挑同一条。
double nextRandom(std::uint32_t* state)
{
    if (!state)
        return 0.5;
    std::uint32_t z = ((*state) += 0x9E3779B9u);
    z = (z ^ (z >> 16)) * 0x21F0AAADu;
    z = (z ^ (z >> 15)) * 0x735A2D97u;
    z = z ^ (z >> 15);
    return (double)(z >> 8) / 16777216.0;
}

} // namespace

bool UnitLocalPath::randomStep(const Input& in, const Params& p, Result& out)
{
    out.path.clear();
    out.picked = 0;
    out.jitter = false;
    out.outcome = Result::NoRoute;

    double freeX = 0, freeY = 0;
    bool hasFree = false;
    for (int attempt = 0; attempt < std::max(1, p.jitterTries); ++attempt) {
        const double ang = nextRandom(in.rng) * 6.283185307179586;
        const double len = p.jitterMin +
                          nextRandom(in.rng) * std::max(0.0, p.jitterMax - p.jitterMin);
        const double x = in.x + std::cos(ang) * len;
        const double y = in.y + std::sin(ang) * len;
        if (in.terrainOk && !in.terrainOk(x, y))
            continue;                    // 撞地形: 这个方向没用
        if (!hasFree) {
            hasFree = true;
            freeX = x;
            freeY = y;
        }
        // 优先挑不压到别人的落点 (压上去会被顶回来, 等于白挪)
        bool overlap = false;
        if (in.blockers) {
            const std::vector<Blocker>& bs = *in.blockers;
            for (size_t i = 0; i < bs.size() && !overlap; ++i) {
                const double rr = in.radius + bs[i].r;
                if (dist2(x, y, bs[i].x, bs[i].y) < rr * rr)
                    overlap = true;
            }
        }
        if (overlap)
            continue;
        out.path.push_back(std::make_pair(x, y));
        out.jitter = true;
        out.outcome = Result::Planned;
        return true;
    }
    if (hasFree) {
        // 到处都挤: 也先挪过去 (走到人身上会沿边滑开, 比原地不动强)
        out.path.push_back(std::make_pair(freeX, freeY));
        out.jitter = true;
        out.outcome = Result::Planned;
        return true;
    }
    return false;
}

bool UnitLocalPath::plan(const Input& in, const Params& p, Result& out)
{
    out.path.clear();
    out.picked = 0;

    if (!in.map || !in.path || in.path->empty() || in.pathIndex >= in.path->size())
        return false;
    const std::vector<Cell>& gpath = *in.path;

    // 0) 朝向: 下一个路点; 它若已在身后 (局部绕路期间 pathIndex 不推进) 就朝终点
    double wx = 0, wy = 0, gxw = 0, gyw = 0;
    in.map->tileCenter(gpath[in.pathIndex].first, gpath[in.pathIndex].second, wx, wy);
    in.map->tileCenter(in.goalCell.first, in.goalCell.second, gxw, gyw);
    if ((wx - in.x) * (gxw - in.x) + (wy - in.y) * (gyw - in.y) < 0.0) {
        wx = gxw;
        wy = gyw;
    }
    double hx = wx - in.x, hy = wy - in.y;
    const double hlen = std::sqrt(hx * hx + hy * hy);
    if (hlen < 1e-6)
        return false;
    hx /= hlen;
    hy /= hlen;

    // 1) 前方还走得动就不用局部规划 (路过别人时不该无缘无故侧身)
    if (standable(in, in.x + hx * p.probe, in.y + hy * p.probe))
        return false;

    // 2) 细网格窗口: 边长 = 一个身位
    const double cell = std::max(8.0, in.radius * 2.0);
    const int fc = (int)std::floor(in.x / cell);
    const int fr = (int)std::floor(in.y / cell);
    const int c0 = fc - p.span, c1 = fc + p.span;
    const int r0 = fr - p.span, r1 = fr + p.span;
    const int w = c1 - c0 + 1, hh = r1 - r0 + 1;
    const int n = w * hh;
    if (n <= 0)
        return false;

    // 细格 <-> 世界; 下标 = (r - r0) * w + (c - c0)
    std::vector<double> centersX((size_t)w), centersY((size_t)hh);
    for (int c = 0; c < w; ++c)
        centersX[(size_t)c] = (c0 + c + 0.5) * cell;
    for (int r = 0; r < hh; ++r)
        centersY[(size_t)r] = (r0 + r + 0.5) * cell;

    // 3) 拥挤度表: 每格把周围单位按距离平方衰减累加 (1 = 站在该格心上)
    const double clearance = p.clearance > 0.0 ? p.clearance : in.radius * 2.0 + 4.0;

    // 只留窗口附近的单位: 否则每格、每个视线采样都要遍历全场单位 ——
    // 100 个单位时一次规划能到十几 ms (实测), 而窗口只有 ±144px, 远处的人根本影响不到。
    std::vector<Blocker> nearby;
    if (in.blockers) {
        const double x0 = (double)c0 * cell - clearance - in.radius;
        const double x1 = (double)(c1 + 1) * cell + clearance + in.radius;
        const double y0 = (double)r0 * cell - clearance - in.radius;
        const double y1 = (double)(r1 + 1) * cell + clearance + in.radius;
        nearby.reserve(in.blockers->size());
        for (size_t k = 0; k < in.blockers->size(); ++k) {
            const Blocker& b = (*in.blockers)[k];
            if (b.x < x0 || b.x > x1 || b.y < y0 || b.y > y1)
                continue;
            nearby.push_back(b);
        }
    }
    Input lin = in;              // 下面一律只看 nearby
    lin.blockers = &nearby;

    std::vector<double> cong((size_t)n, 0.0);
    bool crowded = false;
    {
        const std::vector<Blocker>& bs = nearby;
        for (size_t k = 0; k < bs.size(); ++k) {
            for (int r = 0; r < hh; ++r) {
                for (int c = 0; c < w; ++c) {
                    const double dd = std::sqrt(dist2(centersX[(size_t)c],
                                                      centersY[(size_t)r],
                                                      bs[k].x, bs[k].y));
                    if (dd >= p.congestionRadius)
                        continue;
                    const double t = 1.0 - dd / p.congestionRadius;
                    cong[(size_t)(r * w + c)] += t * t;
                    crowded = true;
                }
            }
        }
    }
    if (!crowded)
        return false;      // 附近其实没人: 走全局路径即可

    // 4) 逐格标"能走吗": **只有地形是禁走**, 别人只是"贵"(拥挤度进代价)。
    //    一格装得下 5 个单位, 站不下 != 走不过; 把人当墙会让 A* 在密集时直接无路,
    //    调用方只能原地等 —— 那是"旁边很空也不动"的来源。走不动的情况交给随机游走。
    auto terrainOkAt = [&](double x, double y) {
        return !in.terrainOk || in.terrainOk(x, y);
    };
    std::vector<char> passable((size_t)n, 0);
    for (int r = 0; r < hh; ++r) {
        for (int c = 0; c < w; ++c) {
            if (terrainOkAt(centersX[(size_t)c], centersY[(size_t)r]))
                passable[(size_t)(r * w + c)] = 1;
        }
    }

    // 5) 局部目标 = 全局路径上前面约 2 格的那个格心 (站不下就往回退一格), 夹到窗口内
    int gc = -1, gr = -1;
    for (int back = 0; back <= 2 && gc < 0; ++back) {
        const size_t gi = in.pathIndex + (size_t)(2 - back);
        if (gi >= gpath.size())
            continue;
        double tx = 0, ty = 0;
        in.map->tileCenter(gpath[gi].first, gpath[gi].second, tx, ty);
        const int tc = std::max(c0, std::min(c1, (int)std::floor(tx / cell))) - c0;
        const int tr = std::max(r0, std::min(r1, (int)std::floor(ty / cell))) - r0;
        if (passable[(size_t)(tr * w + tc)]) {
            gc = tc;
            gr = tr;
        }
    }

    // 5b) 上面那 3 个候选都不行时**不要立刻放弃**: 人一密集, 前面 1~2 格几乎一定被占,
    //     以前这里直接 return false, 于是运动层只能朝正前方硬顶 —— 50v50 实测 98.8%
    //     的规划都死在这一行, 最后全员顶成僵局。改成"窗口内沿朝向最远的可站格"。
    if (gc < 0) {
        double bestProj = -1e18;
        for (int r = 0; r < hh; ++r) {
            for (int c = 0; c < w; ++c) {
                if (!passable[(size_t)(r * w + c)])
                    continue;
                const double dx = centersX[(size_t)c] - in.x;
                const double dy = centersY[(size_t)r] - in.y;
                const double proj = dx * hx + dy * hy;   // 沿朝向的投影
                if (proj < cell * 0.5)                    // 至少往前一格, 别原地转
                    continue;
                if (proj > bestProj) {
                    bestProj = proj;
                    gc = c;
                    gr = r;
                }
            }
        }
    }

    // 5c) 连一个可站格都没有 (被完全围住): 随机抖一步, 只求离开这个僵局。
    //     方向锁在"这一个目标点"上 (走过去要 ~0.2s), 不是每帧重掷, 所以不会抖成筛子。
    if (gc < 0) {
        const double jr = std::max(24.0, in.radius * 2.0);
        for (int attempt = 0; attempt < 8; ++attempt) {
            const double ang = nextRandom(in.rng) * 6.283185307179586;
            const double jx = in.x + std::cos(ang) * jr;
            const double jy = in.y + std::sin(ang) * jr;
            if (!standable(lin, jx, jy))
                continue;
            out.path.clear();
            out.path.push_back(std::make_pair(jx, jy));
            out.outcome = Result::Planned;
            out.jitter = true;
            return true;
        }
        out.outcome = Result::NoRoute;   // 真挤死了: 让调用方原地等, 别再硬顶
        return false;
    }

    const int start = (fr - r0) * w + (fc - c0);
    if (start == gr * w + gc) {
        // 目标就是脚下格 (贴着路点时常见): 拿"沿朝向最远可站格"当目标, 别放弃
        double bestProj = -1e18;
        int bc = -1, br = -1;
        for (int r = 0; r < hh; ++r) {
            for (int c = 0; c < w; ++c) {
                if (!passable[(size_t)(r * w + c)])
                    continue;
                const double proj = (centersX[(size_t)c] - in.x) * hx +
                                    (centersY[(size_t)r] - in.y) * hy;
                if (proj < cell * 0.5)
                    continue;
                if (proj > bestProj) {
                    bestProj = proj;
                    bc = c;
                    br = r;
                }
            }
        }
        if (bc < 0) {
            out.outcome = Result::NoRoute;
            return false;
        }
        gc = bc;
        gr = br;
    }
    const int goal = gr * w + gc;

    // 6) 同一张表上跑两遍 A*: side = +1 偏右手边, -1 偏左手边
    const double nx = -hy, ny = hx;          // 朝向的右手边
    struct Route
    {
        std::vector<int> cells;
        double cost = 1e100;
    };

    // 八向距离做启发 (步价 >= 1, 可采纳)
    auto heur = [&](int k) {
        const double dc = std::abs((k % w) - gc);
        const double dr = std::abs((k / w) - gr);
        return std::max(dc, dr) + 0.4142135623730951 * std::min(dc, dr);
    };

    auto runPass = [&](int side, Route& outRoute) -> bool {
        std::vector<double> g((size_t)n, 1e100);
        std::vector<int> parent((size_t)n, -1);
        std::vector<char> done((size_t)n, 0);

        // 小二叉堆 (f, node): 169 格用线性扫描也行, 堆能把每次规划压到几十 us
        std::vector<std::pair<double, int> > heap;
        g[(size_t)start] = 0.0;
        heap.push_back(std::make_pair(heur(start), start));
        std::push_heap(heap.begin(), heap.end(), std::greater<std::pair<double, int> >());

        for (;;) {
            int k = -1;
            while (!heap.empty()) {
                std::pop_heap(heap.begin(), heap.end(),
                              std::greater<std::pair<double, int> >());
                const std::pair<double, int> top = heap.back();
                heap.pop_back();
                if (!done[(size_t)top.second]) {
                    k = top.second;
                    break;
                }
            }
            if (k < 0 || k == goal)
                break;
            done[(size_t)k] = 1;
            const int bc = k % w, br = k / w;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (!dx && !dy)
                        continue;
                    const int nc = bc + dx, nr = br + dy;
                    if (nc < 0 || nc >= w || nr < 0 || nr >= hh)
                        continue;
                    const int ni = nr * w + nc;
                    if (done[(size_t)ni] || !passable[(size_t)ni])
                        continue;      // 站不下的格直接禁走, 单位只加价
                    const bool diag = (dx != 0 && dy != 0);
                    double cost = (diag ? 1.4142135623730951 : 1.0)
                                * (1.0 + p.congestionWeight * cong[(size_t)ni]);
                    // 侧向偏置: 站到"偏好那一侧"之外就加价 -> 两遍得到左右两条候选
                    const double lat = ((centersX[(size_t)nc] - in.x) * nx +
                                        (centersY[(size_t)nr] - in.y) * ny) / cell;
                    cost += p.sideBias * std::max(0.0, -side * lat);
                    const double ng = g[(size_t)k] + cost;
                    if (ng < g[(size_t)ni] - 1e-9) {
                        g[(size_t)ni] = ng;
                        parent[(size_t)ni] = k;
                        heap.push_back(std::make_pair(ng + heur(ni), ni));
                        std::push_heap(heap.begin(), heap.end(),
                                       std::greater<std::pair<double, int> >());
                    }
                }
            }
        }
        if (parent[(size_t)goal] < 0)
            return false;
        outRoute.cells.clear();
        for (int k = goal;; k = parent[(size_t)k]) {
            outRoute.cells.push_back(k);
            if (k == start)
                break;
        }
        std::reverse(outRoute.cells.begin(), outRoute.cells.end());
        outRoute.cost = g[(size_t)goal];
        return true;
    };

    Route cand[2];
    const bool ok0 = runPass(+1, cand[0]);
    const bool ok1 = runPass(-1, cand[1]);

    // 7) 加权随机: 权重 = 1/代价^2; 候选 0 (偏右手边) 再乘 (1 + 先验权重)。
    //    先验 = 0 时两条等价就是纯 50/50; 调大就更倾向"各走各的右边"。
    int pick = -1;
    if (ok0 && ok1) {
        double w0 = (1.0 + p.sidePrior) /
                    std::max(1e-6, cand[0].cost * cand[0].cost);
        double w1 = 1.0 / std::max(1e-6, cand[1].cost * cand[1].cost);
        // 惯性: 上次走哪边就继续给它加权, 免得密集时每 0.1s 重掷一次、原地上下抖
        if (in.preferSide > 0)
            w0 *= (1.0 + p.keepSideWeight);
        else if (in.preferSide < 0)
            w1 *= (1.0 + p.keepSideWeight);
        const double r = nextRandom(in.rng);
        pick = (r * (w0 + w1) < w0) ? 0 : 1;
    } else if (ok0) {
        pick = 0;
    } else if (ok1) {
        pick = 1;
    } else {
        out.outcome = Result::NoRoute;   // 两遍 A* 都没路: 等一等再试
        return false;
    }

    // 8) 选中那条 -> 世界坐标点列 (第 1 个是脚下真实位置)
    std::vector<Point> pts;
    pts.reserve(cand[pick].cells.size() + 1);
    pts.push_back(std::make_pair(in.x, in.y));
    for (size_t i = 0; i < cand[pick].cells.size(); ++i) {
        const int k = cand[pick].cells[i];
        if (k == start)
            continue;
        pts.push_back(std::make_pair(centersX[(size_t)(k % w)],
                                     centersY[(size_t)(k / w)]));
    }
    if (pts.size() < 2) {
        out.outcome = Result::NoRoute;
        return false;
    }

    // 9) 视线化简: 细格折线还有一格宽的台阶, 能直连就把中间点砍掉
    std::vector<Point> simplified;
    size_t i = 0;
    while (i + 1 < pts.size()) {
        size_t j = pts.size() - 1;
        for (; j > i + 1; --j) {
            if (segmentClear(lin, clearance, pts[i].first, pts[i].second,
                             pts[j].first, pts[j].second))
                break;
        }
        simplified.push_back(pts[j]);
        i = j;
    }

    out.path.swap(simplified);
    out.picked = pick;
    out.outcome = Result::Planned;
    out.jitter = false;
    return !out.path.empty();
}
