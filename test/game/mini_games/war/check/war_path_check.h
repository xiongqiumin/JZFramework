#ifndef WAR_PATH_CHECK_H_
#define WAR_PATH_CHECK_H_

#include "../war_map_config.h"
#include "JZJson/JZJson.h"

#include <cstddef>
#include <string>
#include <vector>

class WarScene;
struct WarUnit;

// --test 模式: 由场景生命周期驱动, 建图时按 name 筛选用例, 检查结束切下一张。
class WarPathCheck
{
public:
    struct CaseEntry {
        std::string name;
        std::string file;                 // 相对 <exe>/check/ 的路径
    };

    struct CheckTarget {
        int moverId = -1;
        std::vector<WarCell> passes;
        std::string expect = "arrive";
        int fromStep = 0;
        int maxSteps = 3600;
        WarUnit* unit = nullptr;
        WarCell goal{-1, -1};
        bool done = false;
        bool ok = false;
        bool offTerrain = false;
        int steps = 0;
        double doneX = 0.0;            // 完成时的位置, 便于看各阶段结果
        double doneY = 0.0;
    };

    struct CommandEntry {
        int moverId = -1;
        int step = 0;
        WarMapUnitCommand cmd;
        bool applied = false;
    };

    WarPathCheck(WarScene* scene, const std::string& dataDir,
                 const std::string& caseFilter = std::string());

    // 一次性读列表并按 name 过滤; 此后只打开命中的用例文件。
    bool loadCases();
    bool hasCases() const { return !m_cases.empty(); }

    // 把当前用例叠加到基础图, 产出可直接建图的配置; 命令被抽出到内部调度表。
    bool loadCurrentCase(WarMapConfig& cfg);
    // 地图已建好后调用: 解析 check 目标并绑定单位。
    void beginCase(const WarMapConfig& cfg);

    void beginStep();                     // 所有逻辑推进前: 按 step 下发命令
    void observe();                       // 所有逻辑推进后: 检查本帧结果
    bool caseFinished() const;
    void reportCase();
    bool nextCase();                      // false = 全部用例跑完
    void reportAll() const;
    int failedCount() const { return m_failed; }
    std::string currentCaseName() const;

private:
    void check(bool ok, const char* what);
    void finishCaseTargets();

    WarScene* m_scene;
    std::string m_dataDir;
    std::string m_caseFilter;
    std::vector<CaseEntry> m_cases;
    std::size_t m_caseIndex = 0;

    Json::Value m_caseRoot;                   // 当前用例 JSON, check 数组借它存活
    std::string m_currentCaseName;
    std::vector<CommandEntry> m_commands;
    std::vector<CheckTarget> m_targets;
    std::vector<WarUnit*> m_spawned;
    int m_step = 0;
    int m_globalMax = 0;
    bool m_caseActive = false;
    bool m_caseReported = false;
    int m_checks = 0;
    int m_failed = 0;
};

#endif // WAR_PATH_CHECK_H_
