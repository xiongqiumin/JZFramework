// ============================================================================
// 单位"局部寻路"试验台 (独立小 exe, 不挂 ctest)
//
// 场景: 蓝方从左端走到右端, 红方从右端走到左端 —— 空白场地里唯一的障碍就是
//       对面那个单位。考察"相向而行时能不能侧身让过", 而不是互相顶死。
//
// ⚠ 这一版是**细网格局部寻路**的试验版, 只在测试台里跑, war_scene.cpp 还没同步。
//   全局部分与 war 一致 (repathTo / moveTo / canStand):
//     repathTo()  -> 64px 大格 A* 整条路径
//     moveTo()    -> 沿路点(或局部微路径)走 + 轴分离滑动
//   局部部分是本文件的新算法 planLocal():
//     格子边长 = 单位碰撞体积 (2*hitRadius = 24px), 窗口 13x13;
//     在同一张拥挤度表上跑两遍 A* (一偏左一偏右) 得到两条候选;
//     按代价反比加权随机选一条, 再做视线化简交给 moveTo。
//
// 决策层: **每个单位挂一棵自己的 JZBehaviorTree**(Selector 当决策树), 每帧 tick 一次,
//   从上到下判条件: 已到达 -> 重规划 -> 原地等待 -> 卡住绕行 -> 局部规划 -> 前进。
//   树只发"做什么"的动作, 具体"怎么走"仍由 moveTo/UnitLocalPath 执行。
//
// 用法:
//   test_game_path_cross                     窗口里跑 (R 重开, 自动判定)
//   test_game_path_cross --auto               判定完自己关窗 (退出码 0/1)
//   test_game_path_cross --per-side 50        每边人数 (默认 5)
//   test_game_path_cross --max-per-col 10     每列最多几人 (默认 10) -> 50 人 = 5 列
//   test_game_path_cross --stagger 24         红方起点纵向错开 24px (默认 0 = 正对)
//   test_game_path_cross --seed 7             换随机种子 (同一 seed 轨迹完全一样)
//   test_game_path_cross --timeout 40         超时秒数 (默认按人数算)
//   test_game_path_cross --shot out.png --shot-time 3.1
//   test_game_path_cross --json scene.json --auto    从 JSON 读障碍/单位/目标
//
// JSON 格式 (坐标是格子 [col,row], 单位位置/目标可用小数格坐标精确定位):
// {"size":{"cols":12,"rows":7},"blocked":[[3,2],[3,3]],
//  "units":[
//    {"side":"blue","at":[1,3],"mode":"hold"},
//    {"side":"red","at":[10,3],"mode":"move","goal":[1,3]},
//    {"side":"blue","at":[2,5],"mode":"patrol","points":[[2,5],[8,5],[8,1]]}]}
// mode: hold = 不动; move = 走到 goal; patrol = 沿 points 循环巡逻。
// 默认红蓝对穿也是同一套配置, 只是由 makeDefaultConfig() 在内部构造 JSON。
// JSON 模式下 patrol 会一直跑到超时, 超时不算失败 (有 move 没到达才算)。
// ============================================================================
#include "JZApplication.h"
#include "JZWindow.h"
#include "JZGameView.h"
#include "JZGameScene.h"
#include "JZJson/JZJson.h"
#include "JZBehaviorTree.h"
#include "JZBehaviorNode.h"
#include "JZTileMap.h"
#include "JZTilePathFinder.h"
#include "JZShape2D.h"
#include "JZBrush.h"
#include "JZColor.h"
#include "JZFont.h"
#include "JZImage.h"
#include "JZKeyEvent.h"
#include "JZPainter.h"
#include "JZPen.h"
#include "JZPixmap.h"
#include "JZPoint.h"

#include "unit_local_path.h"   // 局部寻路 (与 war_scene 共用同一份实现)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

const int kTile = 64;
// 场地大小可配 (--size 20x7): 人多了必须给成比例的面积, 否则不是算法问题而是没地方站。
const int kDefaultCols = 12;
const int kDefaultRows = 7;

// war_scene.cpp 的移动参数
const double kStuckDetourTime = 0.15;   // 这么久没"真前进"就算卡住
const double kProgressEps = 3.0;        // "真前进" = 位移超过这个 (px)
const double kRepathCd = 0.7;
const double kRepathCdFail = 0.9;
const double kMoveEps = 1e-9;      // 分轴滑动里"这个轴到底动没动"的判定阈值

// 局部寻路的**算法**参数在 UnitLocalPath::Params 里 (unit_local_path.h, war 共用);
// 这里只留"什么时候跑一次"和"要不要跑"这两个调度参数。
const double kLocalRepathTime = 0.12;          // 微路径复算间隔 (秒)
const double kLocalNearRadius = kTile * 3.0;   // 附近没单位就不跑局部规划
const double kLocalWaitTime = 0.12;            // 被彻底围住时原地等这么久再重算

// war 里剑士 58px/s; 这里放大到 120 (只影响"多久碰上", 不影响判定)
const double kSpeed = 120.0;
const double kHitRadius = 12.0;
// 超时不算常量: 人越多越慢, 在 reset() 里按人数算 (--timeout 可覆盖)

double dist2(double ax, double ay, double bx, double by)
{
    const double dx = bx - ax, dy = by - ay;
    return dx * dx + dy * dy;
}

enum class Side { Blue = 0, Red = 1 };

const char* sideName(Side s)
{
    return s == Side::Blue ? "BLUE" : "RED";
}

JZColor sideColor(Side s)
{
    return s == Side::Blue ? JZColor(90, 170, 255) : JZColor(255, 110, 110);
}

enum class UnitMode { Hold, Move, Patrol };

const char* modeName(UnitMode m)
{
    if (m == UnitMode::Hold)
        return "hold";
    return m == UnitMode::Patrol ? "patrol" : "move";
}

// 格子坐标 [col,row]: 障碍格必须是整数; 单位位置/目标允许小数 (内部默认场景就靠它精确定位)。
using GridPos = std::pair<double, double>;

bool parseCell(const Json::Value& v, std::pair<int, int>& out)
{
    if (!v.isArray() || v.size() < 2 || !v[0].isInt() || !v[1].isInt())
        return false;
    out.first = v[0].asInt();
    out.second = v[1].asInt();
    return true;
}

bool parsePos(const Json::Value& v, GridPos& out)
{
    if (!v.isArray() || v.size() < 2 ||
        !v[0].isNumeric() || !v[1].isNumeric())
        return false;
    out.first = v[0].asDouble();
    out.second = v[1].asDouble();
    return true;
}

std::pair<int, int> posCell(const GridPos& p)
{
    return std::make_pair((int)std::floor(p.first), (int)std::floor(p.second));
}

std::string lowerAscii(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
    }
    return out;
}

const int kBlockedTile = 1;   // >=0 的 id 默认实心, 专门给 JSON 障碍格用

// 场地在窗口里的落点 (只是画面居中, 世界坐标不变)
const int kMapLeft = 96;
const int kMapTop = 6;

// --auto 时的进程退出码: 0 = 双方都走到终点, 1 = 超时 (以后想挂自动化可直接用)
int g_exitCode = 0;

} // namespace

// ============================================================================
// 场景
// ============================================================================
class CrossScene : public JZGameScene
{
public:
    using Cell = std::pair<int, int>;

    struct UnitConfig {
        Side side = Side::Blue;
        GridPos at{0, 0};
        UnitMode mode = UnitMode::Move;
        GridPos goal{0, 0};
        std::vector<GridPos> patrol;
        double speed = kSpeed;
    };

    CrossScene();

    // JSON 模式: 读障碍/单位配置, 失败时 err 写原因。
    bool loadJson(const std::string& file, std::string& err);
    // 默认的红蓝对穿场景也走同一条 JSON 管线, 只是配置在内部构造。
    void loadDefaultConfig();

    void setShotPath(const std::string& path) { m_shotPath = path; }
    void setShotTime(double t) { m_shotTime = t; }
    void setAuto(bool on) { m_auto = on; }
    // 红方起点纵向错开多少像素 (0 = 正对; 用来验证不是只有"正对"这一种相遇)
    void setStagger(double px)
    {
        m_stagger = px;
        if (!m_jsonMode)
            loadDefaultConfig();
    }
    void setSeed(uint32_t seed) { m_rng = seed ? seed : 1u; }
    // 选路先验: 0 = 纯随机; 越大越倾向"各走各的右边" (冲突更少)
    void setSidePrior(double v) { m_sidePrior = v; }
    // 每边几个人 (默认 5; 1 = 原来的一对一)
    void setPerSide(int n)
    {
        m_perSide = std::max(1, n);
        if (!m_jsonMode)
            loadDefaultConfig();
    }
    // 每列最多几个人 (默认 10): 50 人 = 5 列 x 10
    void setMaxPerCol(int n)
    {
        m_maxPerCol = std::max(1, n);
        if (!m_jsonMode)
            loadDefaultConfig();
    }
    // 场地尺寸 (--size COLSxROWS); 世界坐标不变, 大场地整体画小。
    // 立刻重建地图/寻路器: 建大图 + prepare() 是"初始化耗时", 必须在 addScene/开始
    // 跑循环之前做完 —— 拖到 onShow 里做会被固定定时器算成逻辑落后 (容差 ~480ms)。
    void setSize(int cols, int rows)
    {
        m_cols = std::max(4, cols);
        m_rows = std::max(3, rows);
        if (!m_jsonMode)
            loadDefaultConfig();
        else
            buildMap();
    }
    // 超时 (秒); <=0 = 按人数自动算
    void setTimeout(double s) { m_timeoutOverride = s; }
    // 跑完一局自动重开, 连跑 n 局 (压力测试/复现偶发卡帧)
    void setLoops(int n) { m_loopLeft = std::max(0, n - 1); }
    void setBlockMs(int ms) { m_blockMs = ms; }

    // 逻辑落后 (JZFixedTimer 落后 > maxCatchUp ≈ 480ms) 时框架会:
    //   场景 sigError -> JZGameView 切到内置报错页 -> 倒计时 5 秒关窗退出。
    // 这里只把当时的耗时打出来, 好判断是"逻辑算得慢"还是"消息循环被占住"。
    // (不去 override onFallBehind: 就让默认的报错页流程跑一遍, 当验证)
    void onShow() override { reset(); }
    void update(double dt) override;
    void renderBackground(JZPainter* p) override;
    void renderWorld(JZPainter* p) override;
    void renderHud(JZPainter* p) override;
    std::string debugText() const override;

private:
    // 单位 = war_scene 的 Unit 里与"走路"相关的那些字段
    struct Mover {
        int id = 0;
        Side side = Side::Blue;
        UnitMode mode = UnitMode::Move;
        std::vector<Cell> patrolPoints;     // 寻路用的整数格
        std::vector<GridPos> patrolPos;     // 到达判定用的小数格坐标
        size_t patrolIndex = 0;
        double x = 0, y = 0;
        double speed = kSpeed;
        double hitRadius = kHitRadius;
        Cell cell{0, 0};
        std::vector<Cell> path;
        Cell pathGoal{-1, -1};
        size_t pathIndex = 0;
        double repathCd = 0;
        double stuckTimer = 0;
        double progressX = 0, progressY = 0;   // 上一次"真前进"的位置 (卡住判定用)
        bool blocked = false;
        // 局部绕路: planLocal() 算出的几格长微路径 (连续世界坐标点, 已贴边松弛)
        std::vector<std::pair<double, double>> localPath;
        size_t localIndex = 0;
        double localRepathCd = 0;
        int localSide = 0;       // 上次让路选了哪边 (+1 右 / -1 左), 给下次当惯性
        double localWait = 0;    // >0: 被彻底围住, 原地等一下再重算 (别硬顶)
        int jitterCount = 0;     // 随机抖动触发了几次
        Cell goal{0, 0};
        GridPos goalPos{0, 0};   // 真实目标位置 (可为小数格), 到达判定用它
        bool arrived = false;
        int localPlans = 0;      // 局部规划跑了几次
        int altPicks = 0;        // 其中随机选中"另一条候选 (偏左)"的次数
        int stuckCount = 0;      // 顶住 (连续受阻) 触发了几次重规划
        double planMicros = 0;   // 局部规划累计耗时
        int planCalls = 0;       // planLocal 被调了几次 (含提前返回)
        double travelled = 0;    // 实走距离 (算绕行率)
        double maxDeviation = 0; // 轨迹到"起点->终点"直线的最大垂距
        double startX = 0, startY = 0, endX = 0, endY = 0, baseline = 0;
        std::vector<std::pair<double, double>> trail;   // 实际走过的位置 (画轨迹用)
        std::unique_ptr<JZBehaviorTree> ai;            // 每个单位一棵, 不共享
    };

    bool applyConfig(const Json::Value& root, std::string& err, bool jsonMode);
    Json::Value makeDefaultConfig() const;
    void reset();
    Mover* findMover(int id);
    void attachTree(Mover& u);
    void pushLog(const std::string& s);
    void buildMap();
    bool walkableAt(int c, int r) const;
    bool canStand(const Mover& u, double x, double y) const;
    bool canStandTerrain(const Mover& u, double x, double y) const;
    bool reachedGoal(const Mover& u) const;   // 单位圆与目标圆按碰撞半径重合
    // 局部寻路: 算法在 unit_local_path.cpp (与 war 共用), 这里只做适配
    bool planLocal(Mover& u);
    bool randomWalk(Mover& u);
    void makeLocalInput(const Mover& u, UnitLocalPath::Input& in);
    void collectBlockers(const Mover& u, std::vector<UnitLocalPath::Blocker>& out) const;
    bool anyUnitNear(const Mover& u, double radius) const;
    void repathTo(Mover& u, Cell goal);
    bool moveTo(Mover& u, double dt);

    void stepSim(double dt);
    void finish(bool pass);
    bool unitDone(const Mover& u) const;
    std::string stateText(const Mover& u) const;

    JZTileMap m_map;                                   // 空地/JSON 障碍: 格心换算 + 实心判定
    std::unique_ptr<JZTilePathFinder> m_finder;
    std::vector<int> m_tiles;                          // -1 = 空地, kBlockedTile = 障碍
    std::vector<Mover> m_movers;
    std::vector<UnitConfig> m_configUnits;             // JSON 模式下的单位定义
    bool m_jsonMode = false;
    std::vector<UnitLocalPath::Blocker> m_blockers;    // 复用缓冲 (每次规划重填)

    double m_time = 0;
    double m_nextLog = 0;
    double m_holdTime = 0;      // 同帧"被顶住且彼此靠得近"的对数 (取最大)
    double m_stillTime = 0;     // 全队一步都没动静的连续时长 (整体死锁)
    int m_maxBlocked = 0;       // 同帧被顶住的人数峰值
    bool m_finished = false;
    bool m_pass = false;
    std::vector<std::string> m_lines;   // HUD 事件行

    std::string m_shotPath;
    double m_shotTime = 2.0;
    bool m_shotDone = false;
    bool m_auto = false;
    double m_stagger = 0;
    double m_sidePrior = 0;     // --prior
    int m_cols = kDefaultCols;  // --size
    int m_rows = kDefaultRows;
    int m_mapCols = 0;          // 当前地图实际尺寸 (尺寸变了就重建)
    int m_mapRows = 0;
    double m_viewScale = 1.0;   // 大场地画小一点, 世界坐标不变
    int m_perSide = 5;          // --per-side
    int m_maxPerCol = 10;       // --max-per-col
    double m_timeout = 20.0;    // 按规模在 reset() 里算, --timeout 可覆盖
    double m_timeoutOverride = 0.0;
    int m_loopLeft = 0;         // --loop
    int m_fallBehind = 0;       // 触发过几次"落后太多"
    int m_blockMs = 0;          // --block-ms: 人为堵一次 UI 线程 (复现用)
    bool m_blockDone = false;
    uint32_t m_rng = 12345u;    // --seed

    // 逻辑帧耗时监控 (偶发卡住 = 某帧爆了 -> 固定定时器追不上 -> stopLogic)
    double m_maxFrameMs = 0;
    double m_frameSumMs = 0;
    long long m_frameCount = 0;
    int m_slowFrames = 0;
    // 逻辑拍间隔监控: gap 大而 update 很快 => 消息循环被别的东西占着 (渲染/拖窗口),
    // 不是玩法算得慢。这是"固定定时器追不上"的两种截然不同的根因。
    std::chrono::steady_clock::time_point m_lastTickWall;
    double m_maxGapMs = 0;
    double m_maxRenderMs = 0;
    int m_slowRenders = 0;
};

CrossScene::CrossScene()
{
    loadDefaultConfig();

    // 场景出错 (逻辑落后太多) 时框架会切报错页 + 5 秒后关窗;
    // 这里只把现场数据留下, 并把退出码设成 2 (区别于"没走到终点"的 1)。
    connect(&sigError, this, [this](const std::string& msg) {
        ++m_fallBehind;
        std::printf("[cross] !!! 场景报错: %s\n", msg.c_str());
        std::printf("[cross]     现场: 最大拍间隔 %.0fms / 最大逻辑帧 %.1fms / 最大渲染 %.1fms\n",
                    m_maxGapMs, m_maxFrameMs, m_maxRenderMs);
        std::fflush(stdout);
    });
}

bool CrossScene::loadJson(const std::string& file, std::string& err)
{
    std::ifstream in(file.c_str(), std::ios::binary);
    if (!in) {
        err = "cannot open " + file;
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(ss.str(), root) || !root.isObject()) {
        err = "invalid JSON in " + file;
        return false;
    }
    return applyConfig(root, err, true);
}

bool CrossScene::applyConfig(const Json::Value& root, std::string& err, bool jsonMode)
{
    int cols = m_cols, rows = m_rows;
    if (root.isMember("size")) {
        const Json::Value& size = root["size"];
        if (!size.isObject()) {
            err = "'size' must be an object";
            return false;
        }
        if (size.isMember("cols") && size["cols"].isInt())
            cols = std::max(4, size["cols"].asInt());
        if (size.isMember("rows") && size["rows"].isInt())
            rows = std::max(3, size["rows"].asInt());
    }

    std::vector<int> tiles((size_t)cols * rows, -1);
    if (root.isMember("blocked")) {
        const Json::Value& blocked = root["blocked"];
        if (!blocked.isArray()) {
            err = "'blocked' must be an array of [col,row]";
            return false;
        }
        for (Json::ArrayIndex i = 0; i < blocked.size(); ++i) {
            Cell c;
            if (!parseCell(blocked[i], c) || c.first < 0 || c.second < 0 ||
                c.first >= cols || c.second >= rows) {
                err = "bad blocked cell at index " + std::to_string(i);
                return false;
            }
            tiles[(size_t)c.second * cols + c.first] = kBlockedTile;
        }
    }

    const Json::Value& units = root["units"];
    if (!units.isArray() || units.empty()) {
        err = "'units' must be a non-empty array";
        return false;
    }
    std::vector<UnitConfig> configs;
    configs.reserve(units.size());
    for (Json::ArrayIndex i = 0; i < units.size(); ++i) {
        const Json::Value& v = units[i];
        UnitConfig cfg;
        if (v.isMember("side")) {
            const std::string side = lowerAscii(v["side"].asString());
            if (side == "red")
                cfg.side = Side::Red;
            else if (side != "blue") {
                err = "unit " + std::to_string(i) + ": side must be blue or red";
                return false;
            }
        }
        if (!v.isMember("at") || !parsePos(v["at"], cfg.at)) {
            err = "unit " + std::to_string(i) + ": missing/invalid 'at'";
            return false;
        }
        if (cfg.at.first < 0 || cfg.at.second < 0 ||
            cfg.at.first >= cols || cfg.at.second >= rows) {
            err = "unit " + std::to_string(i) + ": 'at' out of map";
            return false;
        }
        const std::string mode = v.isMember("mode")
            ? lowerAscii(v["mode"].asString()) : std::string("move");
        if (mode == "hold") {
            cfg.mode = UnitMode::Hold;
        } else if (mode == "move") {
            cfg.mode = UnitMode::Move;
            if (!v.isMember("goal") || !parsePos(v["goal"], cfg.goal) ||
                cfg.goal.first < 0 || cfg.goal.second < 0 ||
                cfg.goal.first >= cols || cfg.goal.second >= rows) {
                err = "unit " + std::to_string(i) + ": move needs valid 'goal'";
                return false;
            }
        } else if (mode == "patrol") {
            cfg.mode = UnitMode::Patrol;
            if (!v.isMember("points") || !v["points"].isArray() || v["points"].empty()) {
                err = "unit " + std::to_string(i) + ": patrol needs 'points'";
                return false;
            }
            for (Json::ArrayIndex j = 0; j < v["points"].size(); ++j) {
                GridPos p;
                if (!parsePos(v["points"][j], p) || p.first < 0 || p.second < 0 ||
                    p.first >= cols || p.second >= rows) {
                    err = "unit " + std::to_string(i) + ": bad patrol point";
                    return false;
                }
                cfg.patrol.push_back(p);
            }
        } else {
            err = "unit " + std::to_string(i) + ": unknown mode " + mode;
            return false;
        }
        if (v.isMember("speed") && v["speed"].isNumeric())
            cfg.speed = v["speed"].asDouble();
        configs.push_back(cfg);
    }

    m_cols = cols;
    m_rows = rows;
    m_tiles = std::move(tiles);
    m_configUnits = std::move(configs);
    m_jsonMode = jsonMode;
    buildMap();
    return true;
}

// 默认的红蓝对穿也编成一份 JSON: 位置用小数格子坐标, 保持原来的像素布局。
Json::Value CrossScene::makeDefaultConfig() const
{
    Json::Value root(Json::objectValue);
    Json::Value size(Json::objectValue);
    size["cols"] = m_cols;
    size["rows"] = m_rows;
    root["size"] = size;
    root["blocked"] = Json::Value(Json::arrayValue);

    const int n = std::max(1, m_perSide);
    const int perCol = std::min(std::max(1, m_maxPerCol), n);
    const int colCount = (n + perCol - 1) / perCol;
    const double mapW = (double)m_cols * kTile;
    const double mapH = (double)m_rows * kTile;
    const double marginX = 16.0;
    const double marginY = 20.0;
    double colStep = 44.0;
    const double maxSpan = mapW * 0.30;
    if (colCount > 1 && (colCount - 1) * colStep > maxSpan)
        colStep = maxSpan / (colCount - 1);
    const double rowSpan = std::max(1.0, mapH - marginY * 2.0);
    const auto rowOf = [this](double y) {
        return std::min(m_rows - 1, std::max(0, (int)std::floor(y / kTile)));
    };

    Json::Value units(Json::arrayValue);
    for (int i = 0; i < n; ++i) {
        const int col = i / perCol;
        const int k = i % perCol;
        const int countInCol = std::min(perCol, n - col * perCol);
        const double slot = (k + 0.5) + (perCol - countInCol) * 0.5;
        const double y = marginY + slot * rowSpan / (double)perCol;
        const double xBlue = marginX + col * colStep;
        const double xRed = mapW - marginX - col * colStep;

        Json::Value blue(Json::objectValue);
        blue["side"] = "blue";
        Json::Value blueAt(Json::arrayValue);
        blueAt.append(xBlue / kTile);
        blueAt.append(y / kTile);
        blue["at"] = blueAt;
        blue["mode"] = "move";
        Json::Value blueGoal(Json::arrayValue);
        blueGoal.append(m_cols - 1);
        blueGoal.append(rowOf(y));
        blue["goal"] = blueGoal;
        units.append(blue);

        Json::Value red(Json::objectValue);
        red["side"] = "red";
        Json::Value redAt(Json::arrayValue);
        redAt.append(xRed / kTile);
        redAt.append((y + m_stagger) / kTile);
        red["at"] = redAt;
        red["mode"] = "move";
        Json::Value redGoal(Json::arrayValue);
        redGoal.append(0);
        redGoal.append(rowOf(y + m_stagger));
        red["goal"] = redGoal;
        units.append(red);
    }
    root["units"] = units;
    return root;
}

void CrossScene::loadDefaultConfig()
{
    std::string err;
    if (!applyConfig(makeDefaultConfig(), err, false))
        std::printf("[cross] 内部默认配置错误: %s\n", err.c_str());
}

// 地图 + 寻路器; 尺寸变了 (--size) 或 JSON 配置换了就重建一次
void CrossScene::buildMap()
{
    if ((int)m_tiles.size() != m_cols * m_rows)
        m_tiles.assign((size_t)m_cols * m_rows, -1);

    // tileset 必须有, 否则 tileCenter/tileBody 拿不到格宽; id>=0 默认实心。
    JZTileset ts(JZPixmap::fromImage(JZImage::create(kTile, kTile)), kTile, kTile);
    m_map.setTileset(ts);
    m_map.setSolid(kBlockedTile, true);
    m_map.setTiles(m_cols, m_rows, m_tiles);
    m_map.setGrid(JZTileMap::Grid::Rect);

    JZTilePathFinder::Options opt;
    opt.rectDiagonal = true;   // 与 war 一致: 大地图 8 向
    opt.walkable = [this](int c, int r, int) { return walkableAt(c, r); };
    m_finder.reset(new JZTilePathFinder(m_map, opt));
    m_finder->prepare();

    m_mapCols = m_cols;
    m_mapRows = m_rows;
}

void CrossScene::reset()
{
    m_movers.clear();
    m_lines.clear();
    m_time = 0;
    m_nextLog = 0;
    m_holdTime = 0;
    m_stillTime = 0;
    m_maxBlocked = 0;
    m_finished = false;
    m_pass = false;

    if (m_mapCols != m_cols || m_mapRows != m_rows)
        buildMap();     // --size 改了: 重建地图与寻路器

    // 默认对穿与 --json 都走同一份 m_configUnits, 只是默认配置是内部构造的。
    const int n = (int)m_configUnits.size();
    const int perCol = m_jsonMode ? n : std::min(std::max(1, m_maxPerCol), m_perSide);
    const int cols = m_jsonMode ? 1 : (m_perSide + perCol - 1) / perCol;

    m_movers.reserve((size_t)n);
    for (const UnitConfig& cfg : m_configUnits) {
        m_movers.emplace_back();
        Mover& u = m_movers.back();
        u.id = (int)m_movers.size();
        u.side = cfg.side;
        u.mode = cfg.mode;
        u.speed = cfg.speed;
        u.patrolIndex = 0;
        // JSON 坐标是格子坐标 (可为小数): 直接乘格宽换成世界坐标。
        u.x = cfg.at.first * kTile;
        u.y = cfg.at.second * kTile;
        if (cfg.mode == UnitMode::Move) {
            u.goalPos = cfg.goal;
            u.goal = posCell(cfg.goal);
        } else if (cfg.mode == UnitMode::Patrol) {
            u.patrolPos = cfg.patrol;
            for (const GridPos& p : cfg.patrol)
                u.patrolPoints.push_back(posCell(p));
            u.goalPos = cfg.patrol.front();
            u.goal = u.patrolPoints.front();
        } else {
            u.goalPos = cfg.at;
            u.goal = posCell(cfg.at);
        }
    }

    int cc = 0, cr = 0;
    for (Mover& u : m_movers) {
        // 起点 -> 终点 = 对面同高度的那一格 (走的是"横穿整张图")
        if (m_map.cellAtWorld(u.x, u.y, cc, cr))
            u.cell = Cell(cc, cr);
        u.trail.emplace_back(u.x, u.y);
        u.progressX = u.x;
        u.progressY = u.y;
        // 指标基准线 = 起点 -> 真实目标 (支持小数格坐标)
        u.startX = u.x;
        u.startY = u.y;
        u.endX = u.goalPos.first * kTile;
        u.endY = u.goalPos.second * kTile;
        u.baseline = std::sqrt(dist2(u.startX, u.startY, u.endX, u.endY));
    }

    // 每个单位一棵独立的决策树: 节点带 Running 记忆, 不能跨单位共享。
    for (Mover& u : m_movers)
        attachTree(u);

    // 超时按规模放大: 50v50 挤过去比 5v5 慢得多; JSON 模式巡逻靠超时收尾。
    // n 是总单位数; 默认场景按每边人数算, 与原版一致。
    const double scale = (double)(m_jsonMode ? n : n / 2);
    m_timeout = m_timeoutOverride > 0.0
        ? m_timeoutOverride
        : m_jsonMode ? std::max(20.0, 5.0 + 2.0 * scale)
                     : std::max(20.0, 10.0 + 0.5 * scale);

    if (m_jsonMode) {
        int blocked = 0;
        for (int id : m_tiles) {
            if (id == kBlockedTile)
                ++blocked;
        }
        std::printf("[cross] JSON 模式 %dx%d 格 / %dpx; %d 单位, %d 障碍格, 超时 %.0fs\n",
                    m_cols, m_rows, kTile, n, blocked, m_timeout);
    } else {
        const int perSideCount = n / 2;
        std::printf("[cross] 空地 %dx%d 格 / %dpx; 蓝 %d 人 x 红 %d 人 (每列最多 %d, 共 %d 列), 超时 %.0fs\n",
                    m_cols, m_rows, kTile, perSideCount, perSideCount, perCol, cols, m_timeout);
    }
    std::fflush(stdout);
}

CrossScene::Mover* CrossScene::findMover(int id)
{
    for (Mover& u : m_movers) {
        if (u.id == id)
            return &u;
    }
    return nullptr;
}

// 每个单位一棵树: 节点有 Running 记忆, 不能跨单位共享。
// 这里用 Selector 当决策树 —— 从上往下判条件, 命中就执行对应动作;
// 所有动作都是一次性(Success), 所以下一帧会从头重新决策。
void CrossScene::attachTree(Mover& unit)
{
    const int uid = unit.id;
    JZBehaviorTree* tree = new JZBehaviorTree();
    tree->setThinkInterval(0.0);

    // 回调不持有 Mover*: reset() 会换掉整批单位, 用 id 现查最安全。
    const auto selfOf = [this, uid]() -> Mover* { return findMover(uid); };
    const auto mark = [](JZBehaviorTree& t, const char* name) {
        t.blackboard().setString("decision", name);
    };

    JZBehaviorSelector* root = new JZBehaviorSelector("单位决策");

    // 0) 驻守: 完全不动, 也不参与重规划/局部绕路。
    {
        auto* seq = new JZBehaviorSequence("驻守");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const Mover* u = selfOf();
            return u && u->mode == UnitMode::Hold;
        }, "mode = hold"));
        seq->add(new JZBehaviorAction([selfOf, mark](JZBehaviorTree& t, double) {
            mark(t, "hold");
            return JZBehaviorStatus::Success;
        }, "原地不动"));
        root->add(seq);
    }

    // 1) 已到达: move 停住; patrol 换下一个路点继续走。
    {
        auto* seq = new JZBehaviorSequence("已到达");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const Mover* u = selfOf();
            return u && u->arrived;
        }, "到达目标格"));
        seq->add(new JZBehaviorAction([this, selfOf, mark](JZBehaviorTree& t, double) {
            Mover* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            if (u->mode == UnitMode::Patrol && !u->patrolPoints.empty()) {
                u->patrolIndex = (u->patrolIndex + 1) % u->patrolPoints.size();
                u->goal = u->patrolPoints[u->patrolIndex];
                u->goalPos = u->patrolPos[u->patrolIndex];
                u->arrived = false;
                u->path.clear();
                u->pathGoal = Cell(-1, -1);
                u->pathIndex = 0;
                u->localPath.clear();
                u->localIndex = 0;
                u->repathCd = 0;
                u->endX = u->goalPos.first * kTile;
                u->endY = u->goalPos.second * kTile;
                u->baseline = std::sqrt(dist2(u->startX, u->startY, u->endX, u->endY));
                mark(t, "patrol");
            } else {
                mark(t, "arrived");
            }
            return JZBehaviorStatus::Success;
        }, "停在终点 / 切巡逻点"));
        root->add(seq);
    }

    // 2) 路径失效/冷却到: 先重算整条大格 A* 路。
    {
        auto* seq = new JZBehaviorSequence("重新规划");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const Mover* u = selfOf();
            return u && !u->arrived &&
                   (u->pathGoal != u->goal || u->path.empty() ||
                    u->pathIndex >= u->path.size() || u->repathCd <= 0);
        }, "路径失效 / 冷却到"));
        seq->add(new JZBehaviorAction([this, selfOf, mark](JZBehaviorTree& t, double) {
            Mover* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            mark(t, "repath");
            repathTo(*u, u->goal);
            return u->path.empty() ? JZBehaviorStatus::Failure
                                   : JZBehaviorStatus::Success;
        }, "A* 重算整条路"));
        root->add(seq);
    }

    // 3) 被彻底围住: 原地等一下, 别朝正前方硬顶。
    {
        auto* seq = new JZBehaviorSequence("原地等待");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const Mover* u = selfOf();
            return u && !u->arrived && u->localWait > 0;
        }, "局部规划报无路"));
        seq->add(new JZBehaviorAction([selfOf, mark](JZBehaviorTree& t, double dt) {
            Mover* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            mark(t, "wait");
            u->localWait = std::max(0.0, u->localWait - dt);
            u->blocked = true;
            return JZBehaviorStatus::Success;
        }, "等一小会儿"));
        root->add(seq);
    }

    // 4) 顶住一段时间: 随机挪一步打散对称僵局 (再规划一次是出不来的)。
    {
        auto* seq = new JZBehaviorSequence("卡住绕行");
        seq->add(new JZBehaviorCondition([selfOf](JZBehaviorTree&) {
            const Mover* u = selfOf();
            return u && !u->arrived && u->stuckTimer >= kStuckDetourTime;
        }, "连续没真前进"));
        seq->add(new JZBehaviorAction([this, selfOf, mark](JZBehaviorTree& t, double) {
            Mover* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            mark(t, "unstuck");
            u->stuckTimer = 0;
            u->progressX = u->x;
            u->progressY = u->y;
            u->localPath.clear();
            u->localIndex = 0;
            u->localRepathCd = 0;
            ++u->stuckCount;
            randomWalk(*u);
            return JZBehaviorStatus::Success;
        }, "随机游走解僵局"));
        root->add(seq);
    }

    // 5) 附近有单位: 跑一次细网格局部规划, 得到几条连续微路径。
    {
        auto* seq = new JZBehaviorSequence("局部绕路");
        seq->add(new JZBehaviorCondition([this, selfOf](JZBehaviorTree&) {
            const Mover* u = selfOf();
            return u && !u->arrived && !(u->cell == u->goal) &&
                   u->localIndex >= u->localPath.size() &&
                   u->localRepathCd <= 0 &&
                   anyUnitNear(*u, kLocalNearRadius);
        }, "微路径用完 / 附近有单位"));
        seq->add(new JZBehaviorAction([this, selfOf, mark](JZBehaviorTree& t, double) {
            Mover* u = selfOf();
            if (!u)
                return JZBehaviorStatus::Failure;
            mark(t, "local");
            u->localRepathCd = kLocalRepathTime;
            if (!planLocal(*u)) {
                u->localPath.clear();
                u->localIndex = 0;
            }
            return JZBehaviorStatus::Success;
        }, "按拥挤度选左右候选"));
        root->add(seq);
    }

    // 6) 兜底: 沿当前路点走一步。卡住判定留在移动层, 下帧由分支 4 决策。
    root->add(new JZBehaviorAction([this, selfOf, mark](JZBehaviorTree& t, double dt) {
        Mover* u = selfOf();
        if (!u || u->arrived)
            return JZBehaviorStatus::Failure;
        mark(t, "move");
        moveTo(*u, dt);
        return JZBehaviorStatus::Success;
    }, "沿路前进"));

    tree->setRoot(root);
    unit.ai.reset(tree);
}

void CrossScene::pushLog(const std::string& s)
{
    m_lines.push_back(s);
    if (m_lines.size() > 6)
        m_lines.erase(m_lines.begin());
    std::printf("[cross] %s\n", s.c_str());
    std::fflush(stdout);
}

bool CrossScene::walkableAt(int c, int r) const
{
    if (c < 0 || r < 0 || c >= m_cols || r >= m_rows)
        return false;
    const int id = m_map.tileAt(c, r);
    return id < 0 || !m_map.isSolidId(id);
}

// 只查地形 (war 里还查城堡/金矿, 这里是空地所以省掉), 不含单位: 局部寻路的硬障碍口径
bool CrossScene::canStandTerrain(const Mover& u, double x, double y) const
{
    if (x < 0 || y < 0 || x >= m_cols * kTile || y >= m_rows * kTile)
        return false;
    const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const JZRectF area = JZRectF::fromCenter(x, y, r * 2.0, r * 2.0);
    const JZShape2D self = JZShape2D::circle(x, y, r);

    bool blocked = false;
    m_map.forEachSolid(area, [&](const JZRectF& b, int) {
        if (JZShape2D::rect(b).intersects(self))
            blocked = true;
    });
    return !blocked;
}

// 到达 = 单位圆与目标圆按同一碰撞半径相交 (中心距 <= 2*r)。
bool CrossScene::reachedGoal(const Mover& u) const
{
    const double gx = u.goalPos.first * kTile;
    const double gy = u.goalPos.second * kTile;
    const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
    return JZShape2D::circle(u.x, u.y, r)
        .intersects(JZShape2D::circle(gx, gy, r));
}

// 与 WarScene::canStand 同构: 地形 + 单位圆
bool CrossScene::canStand(const Mover& u, double x, double y) const
{
    if (!canStandTerrain(u, x, y))
        return false;

    const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const JZShape2D self = JZShape2D::circle(x, y, r);

    bool hitOther = false;
    for (const Mover& other : m_movers) {
        // 已经过河的单位离场, 不再挡后面的人 (人一多, 终点格会被"已到达"堵死)
        if (other.id == u.id || other.arrived)
            continue;
        const double orad = other.hitRadius > 0 ? other.hitRadius : 12.0;
        if (JZShape2D::circle(other.x, other.y, orad).intersects(self))
            hitOther = true;
    }
    return !hitOther;
}

void CrossScene::repathTo(Mover& u, Cell goal)
{
    JZTilePathFinder::Options opt;
    opt.rectDiagonal = true;
    opt.walkable = [this](int c, int r, int) { return walkableAt(c, r); };
    m_finder->setOptions(std::move(opt));

    std::vector<Cell> path;
    u.pathGoal = goal;
    u.repathCd = kRepathCd;
    if (!m_finder->find(u.cell.first, u.cell.second, goal.first, goal.second, path)) {
        u.path.clear();
        u.pathIndex = 0;
        u.repathCd = kRepathCdFail;
        return;
    }
    u.path = std::move(path);
    u.pathIndex = u.path.size() > 1 ? 1 : 0;
}

// 只负责"走一步": 何时重规划/等待/绕路/解僵局都由单位自己的树决定。
bool CrossScene::moveTo(Mover& u, double dt)
{
    // 脚下格每帧同步: 走在两格之间时 u.cell 是"身后"那格, 拿它当起点/圆心会倒退。
    int cc = 0, cr = 0;
    if (m_map.cellAtWorld(u.x, u.y, cc, cr))
        u.cell = Cell(cc, cr);

    if (reachedGoal(u)) {
        u.localPath.clear();
        u.localIndex = 0;
        u.arrived = true;
        return true;
    }

    const bool usingLocal = u.localIndex < u.localPath.size();
    if (!usingLocal && (u.path.empty() || u.pathIndex >= u.path.size())) {
        u.blocked = true;
        return false;
    }
    double tx = 0, ty = 0;
    if (usingLocal) {
        tx = u.localPath[u.localIndex].first;
        ty = u.localPath[u.localIndex].second;
    } else {
        m_map.tileCenter(u.path[u.pathIndex].first, u.path[u.pathIndex].second, tx, ty);
    }

    const double dx = tx - u.x, dy = ty - u.y;
    const double d = std::sqrt(dx * dx + dy * dy);
    const double step = u.speed * dt;
    // 微路径的点是连续坐标, 到点判定收紧 (否则会在点附近抖)
    const double snap = usingLocal ? 3.0 : step + 2.0;

    bool moved = false;
    if (d <= step + snap) {
        if (canStand(u, tx, ty)) {
            u.x = tx;
            u.y = ty;
            moved = true;
            if (usingLocal) {
                ++u.localIndex;
                if (u.localIndex >= u.localPath.size()) {
                    // 微路径走完: 人已偏离原线, 剩下的全局路点作废 -> 立刻重算一次
                    u.localPath.clear();
                    u.localIndex = 0;
                    u.repathCd = 0;
                }
            } else {
                // 路点用完只说明该重规划; 是否到达仍由 reachedGoal() 的碰撞重合决定。
                ++u.pathIndex;
            }
        }
    } else {
        const double nx = u.x + dx / d * step;
        const double ny = u.y + dy / d * step;
        if (canStand(u, nx, ny)) {
            u.x = nx;
            u.y = ny;
            moved = true;
        } else {
            // 分轴滑动: 大格路径不丢, 只绕过障碍边缘。
            // ⚠ 只有**真的产生位移**才算 moved: dy == 0 时 ny 就是当前位置,
            //   canStand(u, u.x, ny) 恒真(自己不会被自己挡住) → 每帧报"动了"却一步没走,
            //   blocked/stuckTimer 永远不涨 ⇒ 相向而行会永久卡死。
            if (std::abs(nx - u.x) > kMoveEps && canStand(u, nx, u.y)) {
                u.x = nx;
                moved = true;
            }
            if (std::abs(ny - u.y) > kMoveEps && canStand(u, u.x, ny)) {
                u.y = ny;
                moved = true;
            }
        }
    }

    u.blocked = !moved;
    // 卡住判定按"真的前进了多少"算, 不看 moved: 贴着对方圆边滑动时每帧位移会趋近 0
    // (dy -> 0), moved 却每帧为真 -> 永远判不出卡住, 双方能原地"蹭"好几秒。
    if (dist2(u.x, u.y, u.progressX, u.progressY) > kProgressEps * kProgressEps) {
        u.progressX = u.x;
        u.progressY = u.y;
        u.stuckTimer = 0;
    } else {
        u.stuckTimer += dt;
    }
    // 不在这里解僵局: 累计到阈值后, 下一帧由树里的"卡住绕行"分支决策。
    return false;
}

bool CrossScene::anyUnitNear(const Mover& u, double radius) const
{
    for (const Mover& other : m_movers) {
        if (other.id == u.id || other.arrived)
            continue;
        if (dist2(u.x, u.y, other.x, other.y) < radius * radius)
            return true;
    }
    return false;
}

void CrossScene::collectBlockers(const Mover& u,
                                 std::vector<UnitLocalPath::Blocker>& out) const
{
    out.clear();
    for (const Mover& other : m_movers) {
        if (other.id == u.id || other.arrived)
            continue;
        UnitLocalPath::Blocker b;
        b.x = other.x;
        b.y = other.y;
        b.r = other.hitRadius > 0 ? other.hitRadius : 12.0;
        out.push_back(b);
    }
}

// 局部寻路: 实现在 test/game/unit_local_path.cpp (与 war_scene 共用同一份),
// 这里只把 Mover 的情况翻译成它的输入。
void CrossScene::makeLocalInput(const Mover& u, UnitLocalPath::Input& in)
{
    collectBlockers(u, m_blockers);

    in.map = &m_map;
    in.x = u.x;
    in.y = u.y;
    in.radius = u.hitRadius > 0 ? u.hitRadius : 12.0;
    in.goalCell = u.pathGoal;
    in.path = &u.path;
    in.pathIndex = u.pathIndex;
    in.blockers = &m_blockers;
    in.rng = &m_rng;
    in.preferSide = u.localSide;
    in.terrainOk = [this, &u](double x, double y) { return canStandTerrain(u, x, y); };
}

bool CrossScene::planLocal(Mover& u)
{
    const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ++u.planCalls;

    UnitLocalPath::Input in;
    makeLocalInput(u, in);

    UnitLocalPath::Params params;
    params.sidePrior = m_sidePrior;

    UnitLocalPath::Result res;
    const bool ok = UnitLocalPath::plan(in, params, res);
    u.planMicros += std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - t0).count();
    if (!ok) {
        // 彻底没路: 原地等一小会儿再试 (以前是继续朝正前方硬顶 -> 全员僵死)
        if (res.outcome == UnitLocalPath::Result::NoRoute)
            u.localWait = kLocalWaitTime;
        return false;
    }

    u.localPath = std::move(res.path);
    u.localIndex = 0;
    u.localSide = res.picked == 0 ? 1 : -1;
    ++u.localPlans;
    if (res.picked == 1)
        ++u.altPicks;
    if (res.jitter)
        ++u.jitterCount;
    return !u.localPath.empty();
}

// 随机游走: 顶死了就随机挪一步 (打散对称僵局)。
// 只靠"再规划一次"是出不来的 —— 两侧代价一样, 每次都会选同一个僵局。
bool CrossScene::randomWalk(Mover& u)
{
    UnitLocalPath::Input in;
    makeLocalInput(u, in);

    UnitLocalPath::Params params;
    params.sidePrior = m_sidePrior;

    UnitLocalPath::Result res;
    if (!UnitLocalPath::randomStep(in, params, res)) {
        u.localWait = kLocalWaitTime;   // 附近连个能站的点都没有: 等一等
        return false;
    }
    u.localPath = std::move(res.path);
    u.localIndex = 0;
    ++u.jitterCount;
    return true;
}

bool CrossScene::unitDone(const Mover& u) const
{
    if (u.mode == UnitMode::Hold)
        return true;                  // 驻守单位天然完成
    if (u.mode == UnitMode::Patrol)
        return false;                 // 巡逻一直跑到超时
    return u.arrived;
}

void CrossScene::stepSim(double dt)
{
    if (m_finished)
        return;

    m_time += dt;
    double moved2 = 0.0;        // 本步全队的总位移平方 (判整体僵住)
    int blockedCount = 0;       // 本步被顶住的人数
    int arrivedCount = 0;
    for (Mover& u : m_movers) {
        const bool wasArrived = u.arrived;
        const double bx = u.x, by = u.y;
        // 两个冷却都在这里走表; 树里的条件只读, 动作只重置。
        u.repathCd -= dt;
        u.localRepathCd -= dt;
        // 每单位一棵树: 观察当前状态 -> 选一个一次性动作执行。
        if (u.ai)
            u.ai->tick(dt);

        if (u.arrived) {
            ++arrivedCount;
            if (!wasArrived) {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "t=%.2f %s#%d 到达 (%.2f,%.2f)",
                              m_time, sideName(u.side), u.id,
                              u.goalPos.first, u.goalPos.second);
                pushLog(buf);
            }
        }
        if (u.blocked)
            ++blockedCount;
        moved2 += dist2(bx, by, u.x, u.y);
        // 指标: 实走距离 + 到"起点->终点"直线的最大垂距
        u.travelled += std::sqrt(dist2(bx, by, u.x, u.y));
        if (u.baseline > 1.0) {
            const double cross = (u.endX - u.startX) * (u.y - u.startY) -
                                 (u.endY - u.startY) * (u.x - u.startX);
            u.maxDeviation = std::max(u.maxDeviation, std::fabs(cross) / u.baseline);
        }
        // 轨迹采样 (画出来就是真实走过的路线); 超长时丢掉前半段, 免得长跑无限涨
        if (u.trail.empty() ||
            dist2(u.trail.back().first, u.trail.back().second, u.x, u.y) > 1.0)
            u.trail.emplace_back(u.x, u.y);
        if (u.trail.size() > 1200)
            u.trail.erase(u.trail.begin(), u.trail.begin() + 600);
    }
    m_maxBlocked = std::max(m_maxBlocked, blockedCount);

    // 整体僵住: 一步里没有任何单位前进 > 1px (单看 blocked 会漏掉"蹭圆边")
    if (moved2 < 1.0)
        m_stillTime += dt;
    else
        m_stillTime = 0;
    if (blockedCount > 0)
        m_holdTime = std::max(m_holdTime, m_stillTime);

    if (m_time >= m_nextLog) {
        m_nextLog = m_time + 0.5;
        std::printf("[cross] t=%.2f  到达 %d/%d  被顶住 %d 人  僵住 %.2fs\n",
                    m_time, arrivedCount, (int)m_movers.size(),
                    blockedCount, m_stillTime);
        std::fflush(stdout);
    }

    bool allDone = true;
    for (const Mover& u : m_movers) {
        if (!unitDone(u)) {
            allDone = false;
            break;
        }
    }
    if (allDone) {
        finish(true);
        return;
    }
    if (m_time >= m_timeout) {
        bool moveFailed = false;
        for (const Mover& u : m_movers) {
            if (u.mode == UnitMode::Move && !u.arrived)
                moveFailed = true;
        }
        // JSON 模式下巡逻/驻守单位本来就不"到达", 超时只是结束时刻。
        finish(m_jsonMode ? !moveFailed : false);
        return;
    }
}

void CrossScene::finish(bool pass)
{
    if (m_finished)
        return;

    int arrivedBlue = 0, arrivedRed = 0, totalBlue = 0, totalRed = 0;
    int stuckTotal = 0, plansTotal = 0, callsTotal = 0, jitterTotal = 0;
    double devMax = 0, ratioMax = 0, ratioSum = 0, planUs = 0;
    for (const Mover& u : m_movers) {
        // 验收指标: 绕行率 = 实走距离 / 起终点直线距离; 侧偏峰值 = 轨迹到该直线的最大垂距
        const double ratio = u.baseline > 1.0 ? u.travelled / u.baseline : 1.0;
        if (u.side == Side::Blue) {
            ++totalBlue;
            if (u.arrived)
                ++arrivedBlue;
        } else {
            ++totalRed;
            if (u.arrived)
                ++arrivedRed;
        }
        jitterTotal += u.jitterCount;
        stuckTotal += u.stuckCount;
        plansTotal += u.localPlans;
        callsTotal += u.planCalls;
        planUs += u.planMicros;
        devMax = std::max(devMax, u.maxDeviation);
        ratioMax = std::max(ratioMax, ratio);
        ratioSum += ratio;
    }
    std::printf("[cross] ===== %s (t=%.2fs) =====\n",
                pass ? (m_jsonMode ? "PASS" : "PASS 全部走到终点") : "FAIL 超时未完成",
                m_time);
    std::printf("[cross]   到达 蓝 %d/%d, 红 %d/%d;  顶住重规划共 %d 次\n",
                arrivedBlue, totalBlue, arrivedRed, totalRed, stuckTotal);
    std::printf("[cross]   绕行率 平均 %.2fx / 最大 %.2fx;  侧偏峰值最大 %.0fpx\n",
                m_movers.empty() ? 1.0 : ratioSum / (double)m_movers.size(),
                ratioMax, devMax);
    std::printf("[cross]   局部规划 %d 条 (调用 %d 次, %.0f us/条);  随机游走 %d 次;  "
                "同帧被顶住峰值 %d 人;  最长僵住 %.2fs\n",
                plansTotal, callsTotal,
                plansTotal > 0 ? planUs / plansTotal : 0.0,
                jitterTotal, m_maxBlocked, m_stillTime);
    std::printf("[cross]   逻辑帧 平均 %.2fms / 最大 %.1fms (超 30ms 的 %d 帧);  "
                "最大拍间隔 %.0fms;  渲染最大 %.1fms (超 30ms 的 %d 帧);  落后告警 %d 次\n",
                m_frameCount > 0 ? m_frameSumMs / (double)m_frameCount : 0.0,
                m_maxFrameMs, m_slowFrames, m_maxGapMs, m_maxRenderMs, m_slowRenders,
                m_fallBehind);
    if (!pass) {
        int shown = 0;
        int failed = 0;
        for (const Mover& u : m_movers) {
            if (u.mode != UnitMode::Move || u.arrived)
                continue;
            if (shown++ >= 5) {      // 人多了别刷屏
                std::printf("[cross]   未到达: ...\n");
                break;
            }
            std::printf("[cross]   未到达: %s %s\n", sideName(u.side), stateText(u).c_str());
            ++failed;
        }
        (void)failed;
    }
    std::fflush(stdout);

    // --loop: 立刻开下一局 (压测/复现偶发卡帧), 帧耗时统计跨局累计
    if (m_loopLeft > 0) {
        --m_loopLeft;
        reset();
        return;
    }
    m_finished = true;
    m_pass = pass;
    if (!pass)
        g_exitCode = 1;
}

std::string CrossScene::stateText(const Mover& u) const
{
    char buf[320];
    const Cell next = u.pathIndex < u.path.size() ? u.path[u.pathIndex] : Cell(-1, -1);
    char local[32] = "-";
    if (u.localIndex < u.localPath.size()) {
        std::snprintf(local, sizeof(local), "(%.0f,%.0f)+%d",
                      u.localPath[u.localIndex].first,
                      u.localPath[u.localIndex].second,
                      (int)(u.localPath.size() - u.localIndex));
    }
    const std::string decision = u.ai
        ? u.ai->blackboard().stringValue("decision", "-") : std::string("-");
    std::snprintf(buf, sizeof(buf),
                  "%s mode=%s pos=(%.0f,%.0f) cell=(%d,%d) idx=%d/%d next=(%d,%d) "
                  "local=%s blocked=%d decision=%s",
                  sideName(u.side), modeName(u.mode),
                  u.x, u.y, u.cell.first, u.cell.second,
                  (int)u.pathIndex, (int)u.path.size(),
                  next.first, next.second, local, u.blocked ? 1 : 0,
                  decision.c_str());
    return std::string(buf);
}

void CrossScene::update(double dt)
{
    const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    // 逻辑拍间隔: 正常应 ≈ 16ms; 若某拍来得特别晚, 说明中间消息循环被占住了
    double gapMs = 0;
    if (m_lastTickWall.time_since_epoch().count() != 0) {
        gapMs = std::chrono::duration<double, std::milli>(t0 - m_lastTickWall).count();
        if (gapMs > m_maxGapMs)
            m_maxGapMs = gapMs;
        if (gapMs > 100.0) {
            std::printf("[cross] !!! 逻辑拍间隔 %.0fms (t=%.2f) —— 中间消息循环被占住了\n",
                        gapMs, m_time);
            std::fflush(stdout);
        }
    }
    m_lastTickWall = t0;
    int plans0 = 0, calls0 = 0;
    double us0 = 0;
    for (const Mover& u : m_movers) {
        plans0 += u.localPlans;
        calls0 += u.planCalls;
        us0 += u.planMicros;
    }

    // --block-ms: 人为把 UI 线程堵一次 (拖窗口/模态循环的等价物), 复现"落后太多"
    if (m_blockMs > 0 && !m_blockDone && m_time > 1.0) {
        m_blockDone = true;
        std::printf("[cross] 人为堵 UI 线程 %dms (模拟拖窗口/模态循环)\n", m_blockMs);
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(m_blockMs));
    }

    JZGameScene::update(dt);
    if (justPressed(JZKey::Key_R))
        reset();

    if (!m_finished)
        stepSim(dt);

    {
        // 这一帧到底花在哪: 逻辑总耗时 + 本帧新增的局部规划次数/耗时
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        ++m_frameCount;
        m_frameSumMs += ms;
        if (ms > m_maxFrameMs)
            m_maxFrameMs = ms;
        if (ms > 30.0) {
            ++m_slowFrames;
            int plans = 0, calls = 0;
            double us = 0;
            for (const Mover& u : m_movers) {
                plans += u.localPlans;
                calls += u.planCalls;
                us += u.planMicros;
            }
            std::printf("[cross] !!! 慢帧 %.1fms t=%.2f: 局部规划 +%d 条/+%d 次/+%.0fus"
                        " (本局累计 %.1fms/帧)\n",
                        ms, m_time, plans - plans0, calls - calls0, us - us0,
                        m_frameCount > 0 ? m_frameSumMs / (double)m_frameCount : 0.0);
            std::fflush(stdout);
        }
    }

    if (!m_shotPath.empty() && !m_shotDone && m_time >= m_shotTime) {
        JZImage img = grab();
        const bool ok = !img.isNull() && img.save(m_shotPath);
        std::printf("[cross] shot %s -> %s (%dx%d)\n", ok ? "ok" : "FAIL",
                    m_shotPath.c_str(), img.width(), img.height());
        std::fflush(stdout);
        m_shotDone = true;
        if (!m_auto)
            return;
    }
    if (m_auto && m_finished && (m_shotPath.empty() || m_shotDone)) {
        if (JZWindow* w = window())
            w->close();
    }
}

void CrossScene::renderBackground(JZPainter* p)
{
    p->fillRect(0, 0, width(), height(), JZColor(14, 18, 30));
}

void CrossScene::renderWorld(JZPainter* p)
{
    const std::chrono::steady_clock::time_point rt0 = std::chrono::steady_clock::now();
    struct RenderTimer {
        CrossScene* self;
        std::chrono::steady_clock::time_point t0;
        ~RenderTimer()
        {
            const double ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
            if (ms > self->m_maxRenderMs)
                self->m_maxRenderMs = ms;
            if (ms > 30.0) {
                ++self->m_slowRenders;
                if (self->m_slowRenders <= 5) {
                    std::printf("[cross] !!! 渲染 %.1fms (轨迹点太多/画得太碎)\n", ms);
                    std::fflush(stdout);
                }
            }
        }
    } renderTimer{this, rt0};

    const int mapW = m_cols * kTile, mapH = m_rows * kTile;
    // 缩放必须在"已经布局好"的时候算 (构造时 width() 还是 0), 所以放在渲染里
    {
        const double availW = std::max(120.0, (double)width() - kMapLeft * 2.0);
        const double availH = std::max(120.0, (double)height() - 190.0);
        m_viewScale = std::min(1.0, std::min(availW / (double)mapW,
                                             availH / (double)mapH));
    }
    p->save();
    p->translate(kMapLeft, kMapTop);   // 只是把场地摆到窗口中间, 世界坐标不变
    if (m_viewScale < 0.999)
        p->scale(m_viewScale, m_viewScale);   // 大场地整体画小 (world 坐标不变)
    p->fillRect(0, 0, mapW, mapH, JZColor(30, 38, 52));

    // JSON 配置里的障碍格
    for (int r = 0; r < m_rows; ++r) {
        for (int c = 0; c < m_cols; ++c) {
            if (m_tiles[(size_t)r * m_cols + c] == kBlockedTile)
                p->fillRect(c * kTile, r * kTile, kTile, kTile, JZColor(78, 84, 102));
        }
    }

    // 格线 + 列/行号
    JZFont tiny(10);
    p->setFont(tiny);
    for (int c = 0; c <= m_cols; ++c) {
        p->setPen(JZPen(JZColor(48, 60, 80), 1));
        p->drawLine(c * kTile, 0, c * kTile, mapH);
    }
    for (int r = 0; r <= m_rows; ++r) {
        p->setPen(JZPen(JZColor(48, 60, 80), 1));
        p->drawLine(0, r * kTile, mapW, r * kTile);
    }
    p->setPen(JZPen(JZColor(90, 105, 130)));
    for (int c = 0; c < m_cols; ++c)
        p->drawText(c * kTile + 4, 4, std::to_string(c).c_str());
    for (int r = 0; r < m_rows; ++r)
        p->drawText(4, r * kTile + 4, std::to_string(r).c_str());

    // 每个单位: 走过的轨迹 + 当前路径 + 位置
    for (const Mover& u : m_movers) {
        // 已经过河的单位离场 (与碰撞口径一致), 不然 100 个人会糊成一片
        if (u.arrived)
            continue;
        const JZColor col = sideColor(u.side);

        // 巡逻路线: 按配置顺序连起来, 看得出来在绕哪几个点。
        if (u.mode == UnitMode::Patrol && u.patrolPos.size() > 1) {
            p->setPen(JZPen(JZColor(col.red(), col.green(), col.blue(), 80), 1));
            for (size_t i = 1; i < u.patrolPos.size(); ++i) {
                const double ax = u.patrolPos[i - 1].first * kTile;
                const double ay = u.patrolPos[i - 1].second * kTile;
                const double bx = u.patrolPos[i].first * kTile;
                const double by = u.patrolPos[i].second * kTile;
                p->drawLine((int)ax, (int)ay, (int)bx, (int)by);
            }
        }

        // 轨迹隔几个点画一段: 人一多就是几万个点, 逐点画能把渲染吃掉几十 ms
        // (渲染一慢, 逻辑拍就排队, 正是"固定定时器追不上"的来源之一)
        p->setPen(JZPen(JZColor(col.red(), col.green(), col.blue(), 90), 2));
        for (size_t i = 2; i < u.trail.size(); i += 2) {
            p->drawLine((int)u.trail[i - 2].first, (int)u.trail[i - 2].second,
                        (int)u.trail[i].first, (int)u.trail[i].second);
        }

        if (u.pathIndex < u.path.size()) {
            p->setPen(JZPen(JZColor(col.red(), col.green(), col.blue(), 140), 1));
            double px = u.x, py = u.y;
            for (size_t i = u.pathIndex; i < u.path.size(); ++i) {
                double cx = 0, cy = 0;
                m_map.tileCenter(u.path[i].first, u.path[i].second, cx, cy);
                p->drawLine((int)px, (int)py, (int)cx, (int)cy);
                px = cx;
                py = cy;
            }
        }

        // 局部微路径 (黄线 + 点): 就是实际要走的几格连续折线
        if (u.localIndex < u.localPath.size()) {
            p->setPen(JZPen(JZColor(255, 220, 90), 2));
            double px = u.x, py = u.y;
            for (size_t i = u.localIndex; i < u.localPath.size(); ++i) {
                p->drawLine((int)px, (int)py,
                            (int)u.localPath[i].first, (int)u.localPath[i].second);
                px = u.localPath[i].first;
                py = u.localPath[i].second;
                p->drawRect((int)(px - 3), (int)(py - 3), 6, 6);
            }
        }

        // 目标 (支持小数格坐标)
        const double gx = u.goalPos.first * kTile;
        const double gy = u.goalPos.second * kTile;
        p->setPen(JZPen(JZColor(col.red(), col.green(), col.blue(), 160), 2));
        p->drawRect((int)(gx - 24), (int)(gy - 24), 48, 48);

        p->fillEllipse((int)(u.x - u.hitRadius), (int)(u.y - u.hitRadius),
                       (int)(u.hitRadius * 2), (int)(u.hitRadius * 2), col);
        p->setPen(JZPen(u.blocked ? JZColor(255, 240, 120) : JZColor(20, 24, 32),
                        u.blocked ? 2 : 1));
        p->drawEllipse((int)(u.x - u.hitRadius), (int)(u.y - u.hitRadius),
                       (int)(u.hitRadius * 2), (int)(u.hitRadius * 2));

        // 人多了就没法每人都写一行字: 圆里只写编号, 被顶住时描黄圈 (上面已画)
        JZFont label(10);
        p->setFont(label);
        p->setPen(JZPen(JZColor(10, 14, 22)));
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%d", u.id);
        p->drawText((int)(u.x - 3), (int)(u.y - 6), buf);
    }
    p->restore();
}

void CrossScene::renderHud(JZPainter* p)
{
    const int top = kMapTop + (int)(m_rows * kTile * m_viewScale) + 8;
    JZFont head(14);
    p->setFont(head);
    p->setPen(JZPen(JZColor(220, 232, 250)));
    int arrived = 0, blocked = 0;
    for (const Mover& u : m_movers) {
        if (u.arrived)
            ++arrived;
        if (u.blocked)
            ++blocked;
    }
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "t=%.2fs   到达 %d/%d   被顶住 %d   僵住 %.2fs   %s",
                  m_time, arrived, (int)m_movers.size(), blocked, m_stillTime,
                  m_finished ? (m_pass ? "PASS" : "FAIL(超时)") : "running");
    p->drawText(12, top, buf);

    JZFont small(12);
    p->setFont(small);
    p->setPen(JZPen(JZColor(150, 170, 200)));
    p->drawText(12, top + 20, m_jsonMode
        ? "JSON 模式: hold 不动 / move 到目标 / patrol 循环    R 重开    (灰块=障碍, 方框=目标格)"
        : "蓝: 左 -> 右    红: 右 -> 左    R 重开    (轨迹=实际走过, 方框=目标格, 黄线=局部微路径)");

    int y = top + 44;
    for (const std::string& line : m_lines) {
        p->drawText(12, y, line.c_str());
        y += 18;
    }
}

std::string CrossScene::debugText() const
{
    return std::string("cross: ") + (m_finished ? (m_pass ? "PASS" : "FAIL") : "running");
}

// ============================================================================
// 入口
// ============================================================================
int main(int argc, char* argv[])
{
    std::string shot;
    std::string jsonPath;
    double shotTime = 2.0;
    double stagger = 0;
    double prior = 0;
    int perSide = 5;
    int maxPerCol = 10;
    int sizeCols = kDefaultCols;
    int sizeRows = kDefaultRows;
    double timeout = 0;     // <=0: 按人数自动算
    int loops = 1;
    int blockMs = 0;
    uint32_t seed = 12345u;
    bool autoQuit = false;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc)
            jsonPath = argv[++i];
        else if (std::strcmp(argv[i], "--shot") == 0 && i + 1 < argc)
            shot = argv[++i];
        else if (std::strcmp(argv[i], "--shot-time") == 0 && i + 1 < argc)
            shotTime = std::atof(argv[++i]);
        else if (std::strcmp(argv[i], "--stagger") == 0 && i + 1 < argc)
            stagger = std::atof(argv[++i]);
        else if (std::strcmp(argv[i], "--block-ms") == 0 && i + 1 < argc)
            blockMs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--loop") == 0 && i + 1 < argc)
            loops = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--per-side") == 0 && i + 1 < argc)
            perSide = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--max-per-col") == 0 && i + 1 < argc)
            maxPerCol = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            const char* s = argv[++i];
            const char* x = std::strchr(s, 'x');
            if (!x)
                x = std::strchr(s, 'X');
            if (x) {
                sizeCols = std::atoi(s);
                sizeRows = std::atoi(x + 1);
            }
        }
        else if (std::strcmp(argv[i], "--timeout") == 0 && i + 1 < argc)
            timeout = std::atof(argv[++i]);
        else if (std::strcmp(argv[i], "--prior") == 0 && i + 1 < argc)
            prior = std::atof(argv[++i]);
        else if (std::strcmp(argv[i], "--seed") == 0 && i + 1 < argc)
            seed = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--auto") == 0)
            autoQuit = true;
    }

    JZApplication app;
    JZWindow window(960, 620, "war local path: BLUE -> | <- RED");
    window.setFixedSize(window.width(), window.height());
    // 宿主跟 test/game/mini_games 的 CollectionView 一样, 自己吃 Esc (popScene)。
    // 用来验证"报错页抢焦点后, Esc 不会再被宿主吃掉、也不会把报错页弹回去"。
    class HostView : public JZGameView
    {
    public:
        explicit HostView(JZWidget* parent = nullptr) : JZGameView(parent) {}

    protected:
        void keyPressEvent(JZKeyEvent* event) override
        {
            if (event->key() == JZKey::Key_Escape) {
                std::printf("[cross] 宿主收到 Esc (会 popScene)\n");
                std::fflush(stdout);
                if (canPopScene())
                    popScene();
                event->accept();
                return;
            }
            JZGameView::keyPressEvent(event);
        }
    };
    HostView view(&window);
    view.setGeometry(0, 0, window.width(), window.height());

    CrossScene* scene = new CrossScene();
    if (!jsonPath.empty()) {
        std::string err;
        if (!scene->loadJson(jsonPath, err)) {
            std::printf("[cross] JSON 配置错误: %s\n", err.c_str());
            std::fflush(stdout);
            delete scene;
            return 2;
        }
    } else {
        scene->setSize(sizeCols, sizeRows);
    }
    scene->setShotPath(shot);
    scene->setShotTime(shotTime);
    scene->setStagger(stagger);
    scene->setSeed(seed);
    scene->setSidePrior(prior);
    scene->setPerSide(perSide);
    scene->setMaxPerCol(maxPerCol);
    scene->setTimeout(timeout);
    scene->setLoops(loops);
    scene->setBlockMs(blockMs);
    scene->setAuto(autoQuit);
    view.setErrorExitCode(2);   // 2 = 场景报错退出 (区别于 1 = 没走到终点)
    view.addScene(scene);
    window.show();
    view.show();
    view.pushScene(scene);
    const int rc = app.exec();
    return g_exitCode != 0 ? g_exitCode : rc;
}
