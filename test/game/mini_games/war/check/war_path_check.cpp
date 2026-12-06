#include "war_path_check.h"

#include "../war_map_config.h"
#include "../war_scene.h"
#include "../war_unit.h"
#include "JZCore/JZStd.h"
#include "JZJson/JZJson.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

std::string trim(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' ||
                     s[e - 1] == '\r' || s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

bool matchesFilter(const std::string& name, const std::string& filter)
{
    if (filter.empty())
        return true;
    size_t pos = 0;
    while (pos <= filter.size()) {
        const size_t comma = filter.find(',', pos);
        const std::string pattern = trim(filter.substr(
            pos, comma == std::string::npos ? std::string::npos : comma - pos));
        if (!pattern.empty() && str_matchWildcard(name, pattern, true))
            return true;
        if (comma == std::string::npos)
            break;
        pos = comma + 1;
    }
    return false;
}

struct CheckTarget {
    int moverId = -1;
    std::vector<WarCell> passes;
    std::string expect = "arrive";
    int fromStep = 0;                  // 起始帧号, 之前不检查
    int maxSteps = 3600;               // 未写时用 3600 步 (60 秒)
    WarUnit* unit = nullptr;
    WarCell goal{-1, -1};              // check 显式写的目标
    bool done = false;
    bool ok = false;
    bool offTerrain = false;
    int steps = 0;
};

struct CommandEntry {
    int moverId = -1;
    int step = 0;
    WarMapUnitCommand cmd;
    bool applied = false;
};

bool readCell(const Json::Value& v, int& c, int& r)
{
    if (!v.isArray() || v.size() < 2 || !v[0].isInt() || !v[1].isInt())
        return false;
    c = v[0].asInt();
    r = v[1].asInt();
    return true;
}

bool readJsonFile(const std::string& path, Json::Value& out)
{
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    char buf[8192];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    Json::Reader reader;
    return reader.parse(std::string(buf), out) && out.isObject();
}

bool parseTarget(const Json::Value& v, CheckTarget& t, std::string& err)
{
    if (!v.isObject() || !v.isMember("mover") || !v["mover"].isInt()) {
        err = "check entry needs mover";
        return false;
    }
    t.moverId = v["mover"].asInt();
    if (!v.isMember("goal") || !v["goal"].isArray() || v["goal"].size() < 2 ||
        !v["goal"][0].isNumeric() || !v["goal"][1].isNumeric()) {
        err = "check entry needs numeric goal";
        return false;
    }
    t.goal = WarCell((int)std::floor(v["goal"][0].asDouble()),
                     (int)std::floor(v["goal"][1].asDouble()));
    if (v.isMember("expect") && v["expect"].isString())
        t.expect = v["expect"].asString();
    if (t.expect != "arrive" && t.expect != "pass" && t.expect != "stuck") {
        err = "expect must be arrive, pass or stuck";
        return false;
    }
    if (v.isMember("fromStep") && v["fromStep"].isInt()) {
        t.fromStep = v["fromStep"].asInt();
        if (t.fromStep < 0) {
            err = "fromStep must be non-negative";
            return false;
        }
    }
    if (v.isMember("maxSteps") && v["maxSteps"].isInt())
        t.maxSteps = v["maxSteps"].asInt();
    if (t.maxSteps <= 0) {
        err = "maxSteps must be positive";
        return false;
    }
    if (v.isMember("pass") && v["pass"].isArray()) {
        const Json::Value& passValue = v["pass"];
        for (Json::ArrayIndex i = 0; i < passValue.size(); ++i) {
            int c = 0, r = 0;
            if (!readCell(passValue[i], c, r)) {
                err = "bad check.pass cell";
                return false;
            }
            t.passes.push_back(WarCell(c, r));
        }
    }
    return true;
}

} // namespace

void WarPathCheck::check(bool ok, const char* what)
{
    ++m_checks;
    if (!ok) {
        ++m_failed;
        std::printf("  FAIL: %s\n", what);
    }
}

void WarPathCheck::runTargets(const Json::Value& checks, const WarMapConfig& cfg)
{
    std::vector<CheckTarget> targets;
    for (Json::ArrayIndex i = 0; i < checks.size(); ++i) {
        CheckTarget t;
        std::string err;
        if (!parseTarget(checks[i], t, err)) {
            check(false, err.c_str());
            return;
        }
        for (const CheckTarget& prev : targets) {
            if (prev.moverId == t.moverId) {
                check(false, "same mover used by multiple check entries");
                return;
            }
        }
        targets.push_back(t);
    }
    if (targets.empty()) {
        check(false, "check array is empty");
        return;
    }

    // 命令从 units[].command 收集, 出生时不下发, 全部按 step 在循环里执行。
    std::vector<CommandEntry> commands;
    for (const WarMapUnitConfig& u : cfg.units) {
        if (u.command.type == WarMapUnitCommand::Type::None &&
            u.command.step == 0)
            continue;
        CommandEntry e;
        e.moverId = u.id;
        e.step = u.command.step;
        e.cmd = u.command;
        commands.push_back(e);
    }
    WarMapConfig spawnCfg = cfg;
    for (WarMapUnitConfig& u : spawnCfg.units)
        u.command = WarMapUnitCommand();
    m_scene->prepareCheckMap(spawnCfg);

    std::vector<WarUnit*> spawned(cfg.units.size(), nullptr);
    for (size_t i = 0; i < cfg.units.size(); ++i)
        spawned[i] = m_scene->findUnit(cfg.units[i].id);
    for (CheckTarget& t : targets) {
        t.unit = m_scene->findUnit(t.moverId);
        if (!t.unit) {
            check(false, "mover was not spawned");
            return;
        }
    }

    int globalMax = 0;
    for (const CheckTarget& t : targets)
        globalMax = std::max(globalMax, t.fromStep + t.maxSteps);
    for (const CommandEntry& e : commands)
        globalMax = std::max(globalMax, e.step + 1);
    const double dt = 1.0 / 60.0;

    for (int step = 0; step < globalMax; ++step) {
        // 到点下发命令
        for (CommandEntry& e : commands) {
            if (e.applied || e.step != step)
                continue;
            WarUnit* u = m_scene->findUnit(e.moverId);
            if (u) {
                m_scene->applyUnitCommand(*u, e.cmd, spawned);
                e.applied = true;
            }
        }
        // 所有单位按自己的命令一起推进
        for (WarUnit* u : spawned) {
            if (u && !u->dead && u->order == WarOrder::Move)
                m_scene->moveTo(*u, u->moveTarget, dt);
        }

        bool allDone = true;
        for (CheckTarget& t : targets) {
            if (t.done)
                continue;
            if (step < t.fromStep) {
                allDone = false;
                continue;
            }
            if (t.steps >= t.maxSteps) {
                t.done = true;
                t.ok = (t.expect == "stuck");
                continue;
            }
            allDone = false;
            ++t.steps;

            if (!m_scene->walkableAt(t.unit->cell.first, t.unit->cell.second)) {
                t.done = true;
                t.offTerrain = true;
                continue;
            }
            if (t.expect == "pass") {
                bool passed = false;
                if (t.passes.empty())
                    passed = m_scene->reachedMoveTarget(*t.unit, t.goal);
                for (const WarCell& p : t.passes)
                    passed = passed || m_scene->reachedMoveTarget(*t.unit, p);
                if (passed) {
                    t.done = true;
                    t.ok = true;
                    continue;
                }
            } else if (t.expect == "arrive") {
                const bool arrived = m_scene->reachedMoveTarget(*t.unit, t.goal);
                if (arrived && t.unit->pathIndex >= t.unit->path.size()) {
                    t.done = true;
                    t.ok = true;
                }
            }
        }
        if (allDone)
            break;
    }

    for (CheckTarget& t : targets) {
        if (!t.done) {
            t.done = true;
            t.ok = (t.expect == "stuck");
        }
        check(!t.offTerrain, "never steps onto blocked terrain");
        check(t.ok, t.expect == "pass" ? "passes waypoint"
             : t.expect == "stuck" ? "stays stuck as expected"
             : "reaches goal after stopping");
        std::printf("  mover %d  steps %d  at (%.1f,%.1f)  expect=%s  fromStep=%d  %s\n",
                    t.moverId, t.steps, t.unit->x, t.unit->y,
                    t.expect.c_str(), t.fromStep, t.ok ? "PASS" : "FAIL");
    }
    std::fflush(stdout);
}

bool WarPathCheck::runCase(const std::string& path)
{
    std::printf("[check] case %s\n", path.c_str());

    Json::Value caseRoot;
    if (!readJsonFile(path, caseRoot)) {
        check(false, "cannot read case JSON");
        return false;
    }
    if (!caseRoot.isMember("base") || !caseRoot["base"].isString()) {
        check(false, "case needs 'base'");
        return false;
    }
    if (!caseRoot.isMember("check") || !caseRoot["check"].isArray()) {
        check(false, "case needs 'check' array");
        return false;
    }

    const size_t slash = path.find_last_of("/\\");
    const std::string dir = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
    Json::Value baseRoot;
    if (!readJsonFile(dir + caseRoot["base"].asString(), baseRoot)) {
        check(false, "cannot read base JSON");
        return false;
    }

    for (const char* key : {"name", "units", "victory"}) {
        if (caseRoot.isMember(key))
            baseRoot[key] = caseRoot[key];
    }
    Json::Value blocked(Json::arrayValue);
    if (baseRoot.isMember("blocked") && baseRoot["blocked"].isArray()) {
        const Json::Value& src = baseRoot["blocked"];
        for (Json::ArrayIndex i = 0; i < src.size(); ++i)
            blocked.append(src[i]);
    }
    if (caseRoot.isMember("block")) {
        const Json::Value& block = caseRoot["block"];
        for (Json::ArrayIndex i = 0; i < block.size(); ++i) {
            int c = 0, r = 0;
            if (!readCell(block[i], c, r)) {
                check(false, "bad block cell");
                return false;
            }
            Json::Value cell(Json::arrayValue);
            cell.append(c);
            cell.append(r);
            blocked.append(cell);
        }
    }
    baseRoot["blocked"] = blocked;

    Json::FastWriter writer;
    WarMapConfig cfg;
    std::string err;
    if (!parseWarMapConfig(writer.write(baseRoot), cfg, err)) {
        check(false, err.c_str());
        return false;
    }
    runTargets(caseRoot["check"], cfg);
    return true;
}

bool WarPathCheck::runAll(const std::string& mapDir)
{
    // mapDir 是 exe 目录; file 字段是相对 check/ 的路径 (如 maps/straight.json)。
    const std::string listPath = mapDir + "/check/cases.jsonl";
    FILE* f = std::fopen(listPath.c_str(), "rb");
    if (!f) {
        check(false, "cannot read cases.jsonl");
        std::printf("[check] %d checks, %d failed\n", m_checks, m_failed);
        return false;
    }
    char line[1024];
    std::vector<std::string> files;
    while (std::fgets(line, (int)sizeof(line), f)) {
        const std::string text = trim(line);
        if (text.empty())
            continue;
        Json::Value entry;
        Json::Reader reader;
        if (!reader.parse(text, entry) || !entry.isObject() ||
            !entry.isMember("name") || !entry["name"].isString() ||
            !entry.isMember("file") || !entry["file"].isString()) {
            check(false, "bad cases.jsonl line");
            continue;
        }
        // 先按列表里的 name 过滤, 不匹配的用例文件根本不打开。
        if (!matchesFilter(entry["name"].asString(), m_caseFilter))
            continue;
        files.push_back(entry["file"].asString());
    }
    std::fclose(f);

    if (files.empty()) {
        check(false, "no case matched --case filter");
    } else {
        for (const std::string& file : files)
            runCase(mapDir + "/check/" + file);
    }
    std::printf("[check] %d checks, %d failed\n", m_checks, m_failed);
    return m_failed == 0;
}
