#ifndef WAR_PATH_CHECK_H_
#define WAR_PATH_CHECK_H_

#include <string>

class WarScene;
struct WarMapConfig;
namespace Json { class Value; }

// --test 模式: 从 test 下的固定地图用例驱动 WarScene 的寻路/移动, 检查能否到达目标。
// 实现单独放在 war/check/, 通过 WarScene 的 friend 入口调用私有寻路 API。
class WarPathCheck
{
public:
    WarPathCheck(WarScene* scene, const std::string& caseFilter = std::string())
        : m_scene(scene), m_caseFilter(caseFilter) {}

    // mapDir 为运行时数据目录 (构建时由 check/maps 拷过去); 全部通过返回 true。
    bool runAll(const std::string& mapDir);

private:
    bool runCase(const std::string& path);
    void runTargets(const Json::Value& checks, const WarMapConfig& cfg);
    void check(bool ok, const char* what);

    WarScene* m_scene;
    std::string m_caseFilter;          // 逗号分隔通配符
    int m_checks = 0;
    int m_failed = 0;
};

#endif // WAR_PATH_CHECK_H_
