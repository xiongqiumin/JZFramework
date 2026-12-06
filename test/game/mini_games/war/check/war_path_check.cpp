#include "war_path_check.h"

#include "../war_scene.h"
#include "../war_unit.h"
#include "JZCore/JZStd.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

std::string trim(const std::string& s)
{
    std::size_t b = 0, e = s.size();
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
    std::size_t pos = 0;
    while (pos <= filter.size()) {
        const std::size_t comma = filter.find(',', pos);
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
    const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    Json::Reader reader;
    return reader.parse(std::string(buf), out) && out.isObject();
}

bool parseTarget(const Json::Value& v, WarPathCheck::CheckTarget& t, std::string& err)
{
    if (!v.isObject() || !v.isMember("mover") || !v["mover"].isInt()) {
        err = "check entry needs mover";
        return false;
    }
    t.moverId = v["mover"].asInt();
    if (v.isMember("expect") && v["expect"].isString())
        t.expect = v["expect"].asString();
    if (t.expect != "arrive" && t.expect != "pass" && t.expect != "stuck" &&
        t.expect != "dead" && t.expect != "alive") {
        err = "expect must be arrive, pass, stuck, dead or alive";
        return false;
    }
    if (t.expect == "dead" || t.expect == "alive") {
        // 存活/死亡检查不需要目标格; 给个哨兵值便于统一打印。
        t.goal = WarCell(-1, -1);
    } else {
        if (!v.isMember("goal") || !v["goal"].isArray() || v["goal"].size() < 2 ||
            !v["goal"][0].isNumeric() || !v["goal"][1].isNumeric()) {
            err = "check entry needs numeric goal";
            return false;
        }
        t.goal = WarCell((int)std::floor(v["goal"][0].asDouble()),
                         (int)std::floor(v["goal"][1].asDouble()));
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

WarPathCheck::WarPathCheck(WarScene* scene, const std::string& dataDir,
                           const std::string& caseFilter)
    : m_scene(scene), m_dataDir(dataDir), m_caseFilter(caseFilter)
{
}

void WarPathCheck::check(bool ok, const char* what)
{
    ++m_checks;
    if (!ok) {
        ++m_failed;
        std::printf("  FAIL: %s\n", what);
    }
}

bool WarPathCheck::loadCases()
{
    m_cases.clear();
    m_caseIndex = 0;
    const std::string listPath = m_dataDir + "/check/cases.jsonl";
    FILE* f = std::fopen(listPath.c_str(), "rb");
    if (!f) {
        check(false, "cannot read cases.jsonl");
        return false;
    }
    char line[1024];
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
        // 建图前就按 name 过滤, 不匹配的用例文件根本不打开。
        if (!matchesFilter(entry["name"].asString(), m_caseFilter))
            continue;
        CaseEntry e;
        e.name = entry["name"].asString();
        e.file = entry["file"].asString();
        m_cases.push_back(e);
    }
    std::fclose(f);
    if (m_cases.empty())
        check(false, "no case matched --case filter");
    return !m_cases.empty();
}

bool WarPathCheck::loadCurrentCase(WarMapConfig& cfg)
{
    if (m_caseIndex >= m_cases.size())
        return false;
    const CaseEntry& entry = m_cases[m_caseIndex];
    m_currentCaseName = entry.name;
    const std::string path = m_dataDir + "/check/" + entry.file;
    std::printf("[check] case %s (%s)\n", entry.name.c_str(), path.c_str());
    if (!readJsonFile(path, m_caseRoot)) {
        check(false, "cannot read case JSON");
        return false;
    }
    if (!m_caseRoot.isMember("base") || !m_caseRoot["base"].isString()) {
        check(false, "case needs 'base'");
        return false;
    }
    if (!m_caseRoot.isMember("check") || !m_caseRoot["check"].isArray()) {
        check(false, "case needs 'check' array");
        return false;
    }

    const std::size_t slash = path.find_last_of("/\\");
    const std::string dir = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
    Json::Value baseRoot;
    if (!readJsonFile(dir + m_caseRoot["base"].asString(), baseRoot)) {
        check(false, "cannot read base JSON");
        return false;
    }
    for (const char* key : {"name", "players", "ai", "fog", "fogVision",
                            "units", "commands", "victory"}) {
        if (m_caseRoot.isMember(key))
            baseRoot[key] = m_caseRoot[key];
    }
    Json::Value blocked(Json::arrayValue);
    if (baseRoot.isMember("blocked") && baseRoot["blocked"].isArray()) {
        const Json::Value& src = baseRoot["blocked"];
        for (Json::ArrayIndex i = 0; i < src.size(); ++i)
            blocked.append(src[i]);
    }
    if (m_caseRoot.isMember("block")) {
        const Json::Value& block = m_caseRoot["block"];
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
    std::string err;
    if (!parseWarMapConfig(writer.write(baseRoot), cfg, err)) {
        check(false, err.c_str());
        return false;
    }

    // 命令抽到内部调度表, 出生时不下发, 由 step() 按 step 号执行。
    m_commands.clear();
    for (const WarMapUnitConfig& u : cfg.units) {
        for (const WarMapUnitCommand& cmd : u.commands) {
            if (cmd.type == WarMapUnitCommand::Type::None && cmd.step == 0)
                continue;
            CommandEntry e;
            e.moverId = u.id;
            e.step = cmd.step;
            e.cmd = cmd;
            m_commands.push_back(e);
        }
    }
    for (const WarMapUnitCommand& cmd : cfg.commands) {
        if (cmd.type == WarMapUnitCommand::Type::None && cmd.step == 0)
            continue;
        CommandEntry e;
        e.moverId = cmd.unit;
        e.step = cmd.step;
        e.cmd = cmd;
        m_commands.push_back(e);
    }
    for (WarMapUnitConfig& u : cfg.units) {
        u.command = WarMapUnitCommand();
        u.commands.clear();
    }
    m_currentCaseName = entry.name;
    return true;
}

void WarPathCheck::beginCase(const WarMapConfig& cfg)
{
    m_caseActive = false;
    m_caseReported = false;
    m_targets.clear();
    m_spawned.clear();
    m_step = 0;
    m_globalMax = 0;
    const Json::Value& checks = m_caseRoot["check"];
    for (Json::ArrayIndex i = 0; i < checks.size(); ++i) {
        CheckTarget t;
        std::string err;
        if (!parseTarget(checks[i], t, err)) {
            check(false, err.c_str());
            return;
        }
        // 同一个 mover 可以有多条 check: 各自按 fromStep/maxSteps 观察不同阶段。
        m_targets.push_back(t);
    }
    if (m_targets.empty()) {
        check(false, "check array is empty");
        return;
    }
    m_spawned.resize(cfg.units.size(), nullptr);
    for (std::size_t i = 0; i < cfg.units.size(); ++i)
        m_spawned[i] = m_scene->findUnit(cfg.units[i].id);
    for (CheckTarget& t : m_targets) {
        t.unit = m_scene->findUnit(t.moverId);
        if (!t.unit) {
            check(false, "mover was not spawned");
            return;
        }
        m_globalMax = std::max(m_globalMax, t.fromStep + t.maxSteps);
    }
    for (const CommandEntry& e : m_commands)
        m_globalMax = std::max(m_globalMax, e.step + 1);
    m_caseActive = true;
}

void WarPathCheck::finishCaseTargets()
{
    for (CheckTarget& t : m_targets) {
        if (t.done)
            continue;
        t.done = true;
        t.ok = (t.expect == "stuck") ||
               (t.expect == "alive" && t.unit && !t.unit->dead);
        if (t.unit) {
            t.doneX = t.unit->x;
            t.doneY = t.unit->y;
        }
    }
}

bool WarPathCheck::caseFinished() const
{
    if (!m_caseActive)
        return true;
    for (const CheckTarget& t : m_targets)
        if (!t.done)
            return false;
    return true;
}

void WarPathCheck::beginStep()
{
    if (!m_caseActive || caseFinished())
        return;
    // 只下发到点的命令; 单位移动交给 WarScene 的正常 updateUnits。
    for (CommandEntry& e : m_commands) {
        if (e.applied || e.step != m_step)
            continue;
        if (WarUnit* u = m_scene->findUnit(e.moverId)) {
            m_scene->applyUnitCommand(*u, e.cmd, m_spawned);
            e.applied = true;
        }
    }
}

void WarPathCheck::observe()
{
    if (!m_caseActive || caseFinished())
        return;
    for (CheckTarget& t : m_targets) {
        if (t.done || m_step < t.fromStep)
            continue;
        // 单位死亡后会被移出精灵层, 每帧重新取, 别用可能失效的旧指针。
        WarUnit* live = m_scene->findUnit(t.moverId);
        if (!live) {
            // 单位已被移除: dead 成立, 也不可能是"走到了终点"。
            t.done = true;
            t.ok = (t.expect == "dead" || t.expect == "stuck");
            continue;
        }
        t.unit = live;
        t.doneX = t.unit->x;
        t.doneY = t.unit->y;
        if (t.expect == "dead") {
            ++t.steps;
            if (t.unit->dead) {
                t.done = true;
                t.ok = true;
            }
            continue;
        }
        if (t.steps >= t.maxSteps) {
            t.done = true;
            t.ok = (t.expect == "stuck") ||
                   (t.expect == "alive" && !t.unit->dead);
            continue;
        }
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
            }
        } else if (t.expect == "arrive" &&
                   m_scene->reachedMoveTarget(*t.unit, t.goal) &&
                   t.unit->pathIndex >= t.unit->path.size()) {
            t.done = true;
            t.ok = true;
        }
    }
    ++m_step;
    if (m_step >= m_globalMax)
        finishCaseTargets();
}

void WarPathCheck::reportCase()
{
    if (m_caseReported)
        return;
    m_caseReported = true;
    finishCaseTargets();
    for (const CheckTarget& t : m_targets) {
        check(!t.offTerrain, "never steps onto blocked terrain");
        check(t.ok, t.expect == "pass" ? "passes waypoint"
             : t.expect == "stuck" ? "stays stuck as expected"
             : t.expect == "dead" ? "unit dies"
             : t.expect == "alive" ? "unit stays alive"
             : "reaches goal after stopping");
        std::printf("  mover %d  steps %d  at (%.1f,%.1f)  goal (%d,%d)  expect=%s  fromStep=%d  %s\n",
                    t.moverId, t.steps, t.doneX, t.doneY,
                    t.goal.first, t.goal.second,
                    t.expect.c_str(), t.fromStep, t.ok ? "PASS" : "FAIL");
    }
    std::printf("[check] case %s %s\n", m_currentCaseName.c_str(),
                m_failed == 0 ? "done" : "has failures");
    std::fflush(stdout);
}

bool WarPathCheck::nextCase()
{
    ++m_caseIndex;
    m_caseActive = false;
    m_caseReported = false;
    m_targets.clear();
    m_commands.clear();
    m_spawned.clear();
    m_caseRoot = Json::Value();
    return m_caseIndex < m_cases.size();
}

void WarPathCheck::reportAll() const
{
    std::printf("[check] %d checks, %d failed\n", m_checks, m_failed);
    std::fflush(stdout);
}

std::string WarPathCheck::currentCaseName() const
{
    return m_currentCaseName;
}
