#include "war_map_config.h"

#include "JZJson/JZJson.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>

namespace {

const int Grass = WarMapTile::Grass;
const int Road = WarMapTile::Road;
const int Sea = WarMapTile::Sea;

std::string lowerAscii(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
    }
    return out;
}

bool parseCell(const Json::Value& v, WarCell& out)
{
    if (!v.isArray() || v.size() < 2 || !v[0].isInt() || !v[1].isInt())
        return false;
    out = WarCell(v[0].asInt(), v[1].asInt());
    return true;
}

bool parsePos(const Json::Value& v, WarWorldPoint& out)
{
    if (!v.isArray() || v.size() < 2 ||
        !v[0].isNumeric() || !v[1].isNumeric())
        return false;
    out = WarWorldPoint(v[0].asDouble(), v[1].asDouble());
    return true;
}

bool parseTeam(const Json::Value& v, WarTeam& out)
{
    if (v.isInt()) {
        const int n = v.asInt();
        if (n == 0 || n == 1) {
            out = (WarTeam)n;
            return true;
        }
        return false;
    }
    if (!v.isString())
        return false;
    const std::string s = lowerAscii(v.asString());
    if (s == "blue") {
        out = WarTeam::Blue;
        return true;
    }
    if (s == "red") {
        out = WarTeam::Red;
        return true;
    }
    return false;
}

bool parseKind(const Json::Value& v, WarUnitKind& out)
{
    if (v.isInt()) {
        const int n = v.asInt();
        if (n >= 0 && n < (int)WarUnitKind::Count) {
            out = (WarUnitKind)n;
            return true;
        }
        return false;
    }
    if (!v.isString())
        return false;
    const std::string s = lowerAscii(v.asString());
    if (s == "sword") out = WarUnitKind::Sword;
    else if (s == "archer") out = WarUnitKind::Archer;
    else if (s == "knight") out = WarUnitKind::Knight;
    else if (s == "mage") out = WarUnitKind::Mage;
    else if (s == "priest") out = WarUnitKind::Priest;
    else if (s == "hero") out = WarUnitKind::Hero;
    else return false;
    return true;
}

bool isCastleKind(const Json::Value& v)
{
    return v.isString() && lowerAscii(v.asString()) == "castle";
}

bool parseCommandType(const Json::Value& v, WarMapUnitCommand::Type& out)
{
    if (!v.isString())
        return false;
    const std::string s = lowerAscii(v.asString());
    if (s == "none") out = WarMapUnitCommand::Type::None;
    else if (s == "guard") out = WarMapUnitCommand::Type::Guard;
    else if (s == "hold") out = WarMapUnitCommand::Type::Hold;
    else if (s == "move") out = WarMapUnitCommand::Type::Move;
    else if (s == "attack_move" || s == "attackmove") out = WarMapUnitCommand::Type::AttackMove;
    else if (s == "patrol") out = WarMapUnitCommand::Type::Patrol;
    else if (s == "attack_unit" || s == "attackunit") out = WarMapUnitCommand::Type::AttackUnit;
    else if (s == "follow") out = WarMapUnitCommand::Type::Follow;
    else if (s == "gather") out = WarMapUnitCommand::Type::Gather;
    else if (s == "attack_castle" || s == "attackcastle") out = WarMapUnitCommand::Type::AttackCastle;
    else return false;
    return true;
}

bool parseVictoryType(const Json::Value& v, WarMapVictoryConfig::Type& out)
{
    if (!v.isString())
        return false;
    const std::string s = lowerAscii(v.asString());
    if (s == "destroy_building" || s == "destroybuilding" ||
        s == "destroy_castle" || s == "destroycastle" || s == "building")
        out = WarMapVictoryConfig::Type::DestroyBuilding;
    else if (s == "eliminate_all" || s == "eliminateall" || s == "eliminate")
        out = WarMapVictoryConfig::Type::EliminateAll;
    else if (s == "reach_point" || s == "reachpoint" || s == "reach" || s == "arrive")
        out = WarMapVictoryConfig::Type::ReachPoint;
    else if (s == "survive_time" || s == "survivetime" || s == "survive" || s == "hold_time")
        out = WarMapVictoryConfig::Type::SurviveTime;
    else
        return false;
    return true;
}

bool inMap(const WarMapConfig& cfg, int c, int r)
{
    return c >= 0 && r >= 0 && c < cfg.cols && r < cfg.rows;
}

bool readCellList(const Json::Value& array, const WarMapConfig& cfg,
                  std::vector<WarCell>& out, std::string& err, const char* field)
{
    if (!array.isArray()) {
        err = std::string("'") + field + "' must be an array of [col,row]";
        return false;
    }
    for (Json::ArrayIndex i = 0; i < array.size(); ++i) {
        WarCell cell(-1, -1);
        if (!parseCell(array[i], cell) || !inMap(cfg, cell.first, cell.second)) {
            err = std::string("bad cell at ") + field + "[" + std::to_string(i) + "]";
            return false;
        }
        out.push_back(cell);
    }
    return true;
}

bool readCommand(const Json::Value& src, WarMapUnitCommand& cmd,
                 const WarMapConfig& cfg, std::string& err)
{
    const Json::Value& v = src.isMember("command") ? src["command"] : src;
    if (!v.isMember("type") && !v.isMember("mode")) {
        // 没写 type = Guard; 但 step 仍可单独写 (延迟到某步执行)。
        if (v.isMember("step") && v["step"].isInt())
            cmd.step = std::max(0, v["step"].asInt());
        return true;
    }
    if (v.isMember("step") && v["step"].isInt())
        cmd.step = std::max(0, v["step"].asInt());

    const Json::Value& typeValue = v.isMember("type") ? v["type"] : v["mode"];
    if (!parseCommandType(typeValue, cmd.type)) {
        err = "unknown unit command type";
        return false;
    }
    if (cmd.type == WarMapUnitCommand::Type::None ||
        cmd.type == WarMapUnitCommand::Type::Guard ||
        cmd.type == WarMapUnitCommand::Type::Hold)
        return true;

    if (cmd.type == WarMapUnitCommand::Type::Move ||
        cmd.type == WarMapUnitCommand::Type::AttackMove) {
        if (!v.isMember("goal") || !parsePos(v["goal"], cmd.goal) ||
            cmd.goal.first < 0 || cmd.goal.second < 0 ||
            cmd.goal.first > cfg.cols || cmd.goal.second > cfg.rows) {
            err = "move/attack_move needs valid 'goal'";
            return false;
        }
        return true;
    }
    if (cmd.type == WarMapUnitCommand::Type::Patrol) {
        const Json::Value& points = v["points"];
        if (!points.isArray() || points.size() < 2) {
            err = "patrol needs at least two 'points'";
            return false;
        }
        for (Json::ArrayIndex i = 0; i < points.size(); ++i) {
            WarWorldPoint p(0.0, 0.0);
            if (!parsePos(points[i], p) ||
                p.first < 0 || p.second < 0 ||
                p.first > cfg.cols || p.second > cfg.rows) {
                err = "bad patrol point";
                return false;
            }
            cmd.points.push_back(p);
        }
        return true;
    }
    if (cmd.type == WarMapUnitCommand::Type::AttackUnit ||
        cmd.type == WarMapUnitCommand::Type::Follow) {
        if (!v.isMember("target") || !v["target"].isInt() ||
            v["target"].asInt() < 0) {
            err = "attack_unit/follow needs 'target' unit id";
            return false;
        }
        cmd.targetId = v["target"].asInt();
        return true;
    }
    if (cmd.type == WarMapUnitCommand::Type::Gather) {
        if (!v.isMember("mine") || !v["mine"].isInt() || v["mine"].asInt() < 0) {
            err = "gather needs 'mine' index";
            return false;
        }
        cmd.mine = v["mine"].asInt();
        return true;
    }
    if (cmd.type == WarMapUnitCommand::Type::AttackCastle) {
        cmd.castle = v.isMember("castle") && v["castle"].isInt() ? v["castle"].asInt() : 1;
        if (cmd.castle < 0) {
            err = "attack_castle needs 'castle' index";
            return false;
        }
        return true;
    }
    return false;
}

} // namespace

bool parseWarMapConfig(const std::string& text, WarMapConfig& out, std::string& err)
{
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(text, root) || !root.isObject()) {
        err = "invalid JSON root";
        return false;
    }

    WarMapConfig cfg;
    if (root.isMember("name") && root["name"].isString())
        cfg.name = root["name"].asString();
    if (root.isMember("players") && root["players"].isInt()) {
        cfg.players = root["players"].asInt();
        if (cfg.players < 1 || cfg.players > 2) {
            err = "'players' must be 1 or 2";
            return false;
        }
    }

    if (!root.isMember("size") || !root["size"].isObject()) {
        err = "'size' must be an object";
        return false;
    }
    const Json::Value& size = root["size"];
    if (!size.isMember("cols") || !size["cols"].isInt() ||
        !size.isMember("rows") || !size["rows"].isInt()) {
        err = "'size.cols/rows' must be integers";
        return false;
    }
    cfg.cols = size["cols"].asInt();
    cfg.rows = size["rows"].asInt();
    if (cfg.cols < 4 || cfg.rows < 3 || cfg.cols > 256 || cfg.rows > 256) {
        err = "map size out of range (cols>=4 rows>=3, max 256)";
        return false;
    }

    if (root.isMember("ai") && root["ai"].isArray()) {
        const Json::Value& ai = root["ai"];
        for (Json::ArrayIndex i = 0; i < ai.size(); ++i) {
            if (!ai[i].isBool()) {
                err = "'ai' entries must be booleans";
                return false;
            }
            cfg.playerAi.push_back(ai[i].asBool());
        }
    }
    if (root.isMember("fog") && root["fog"].isBool())
        cfg.fog = root["fog"].asBool();
    if (root.isMember("fogVision") && root["fogVision"].isInt()) {
        cfg.fogVision = root["fogVision"].asInt();
        if (cfg.fogVision < 1) {
            err = "'fogVision' must be positive";
            return false;
        }
    }
    if (root.isMember("seed") && root["seed"].isInt())
        cfg.seed = (unsigned int)root["seed"].asInt();
    cfg.tiles.assign((size_t)cfg.cols * cfg.rows, Grass);
    if (root.isMember("road")) {
        std::vector<WarCell> cells;
        if (!readCellList(root["road"], cfg, cells, err, "road"))
            return false;
        for (const WarCell& c : cells)
            cfg.tiles[(size_t)c.second * cfg.cols + c.first] = Road;
    }
    if (root.isMember("blocked")) {
        std::vector<WarCell> cells;
        if (!readCellList(root["blocked"], cfg, cells, err, "blocked"))
            return false;
        for (const WarCell& c : cells)
            cfg.tiles[(size_t)c.second * cfg.cols + c.first] = Sea;
    }

    if (root.isMember("mines")) {
        if (!readCellList(root["mines"], cfg, cfg.mines, err, "mines"))
            return false;
    }

    const Json::Value& units = root["units"];
    if (!units.isNull() && !units.isArray()) {
        err = "'units' must be an array";
        return false;
    }
    for (Json::ArrayIndex i = 0; i < units.size(); ++i) {
        const Json::Value& value = units[i];
        if (!value.isObject()) {
            err = "unit " + std::to_string(i) + " must be an object";
            return false;
        }
        const Json::Value& teamValue = value.isMember("team") ? value["team"] : value["side"];
        WarTeam team = WarTeam::Blue;
        if (teamValue.isNull() || !parseTeam(teamValue, team)) {
            err = "unit " + std::to_string(i) + " needs team blue/red";
            return false;
        }
        if (!value.isMember("id") || !value["id"].isInt() || value["id"].asInt() < 0) {
            err = "unit " + std::to_string(i) + " needs a non-negative integer id";
            return false;
        }
        const int id = value["id"].asInt();
        if (!value.isMember("kind")) {
            err = "unit " + std::to_string(i) + " needs kind";
            return false;
        }
        WarWorldPoint at(0.0, 0.0);
        if (!parsePos(value["at"], at) ||
            at.first < 0 || at.second < 0 ||
            at.first >= cfg.cols || at.second >= cfg.rows) {
            err = "unit " + std::to_string(i) + " needs valid 'at'";
            return false;
        }
        if (isCastleKind(value["kind"])) {
            // 城堡也是 unit, 只有一个位置; 占地由城堡自身规则决定。
            WarMapCastleConfig castle;
            castle.id = id;
            castle.team = team;
            castle.at = at;
            if (value.isMember("hp") && value["hp"].isInt()) {
                castle.hasHp = true;
                castle.hp = value["hp"].asInt();
                if (castle.hp <= 0) {
                    err = "castle hp must be positive";
                    return false;
                }
            }
            cfg.castles.push_back(castle);
            continue;
        }
        WarMapUnitConfig unit;
        unit.id = id;
        unit.team = team;
        if (value.isMember("hero") && value["hero"].isString())
            unit.heroId = value["hero"].asString();
        if (!parseKind(value["kind"], unit.kind)) {
            err = "unit " + std::to_string(i) + " needs valid kind";
            return false;
        }
        unit.at = at;
        if (value.isMember("commands") && value["commands"].isArray()) {
            const Json::Value& list = value["commands"];
            for (Json::ArrayIndex k = 0; k < list.size(); ++k) {
                WarMapUnitCommand cmd;
                if (!readCommand(list[k], cmd, cfg, err)) {
                    err = "unit " + std::to_string(i) + " command " + std::to_string(k) + ": " + err;
                    return false;
                }
                unit.commands.push_back(cmd);
            }
            if (!unit.commands.empty())
                unit.command = unit.commands.front();
        } else {
            if (!readCommand(value, unit.command, cfg, err)) {
                err = "unit " + std::to_string(i) + ": " + err;
                return false;
            }
            unit.commands.push_back(unit.command);
        }
        cfg.units.push_back(unit);
    }
    // 顶层 commands 与 units 并列: unit 指执行者 id, target 指目标单位 id。
    if (root.isMember("commands") && root["commands"].isArray()) {
        const Json::Value& list = root["commands"];
        for (Json::ArrayIndex i = 0; i < list.size(); ++i) {
            const Json::Value& v = list[i];
            if (!v.isObject() || !v.isMember("unit") || !v["unit"].isInt()) {
                err = "command needs integer 'unit' id";
                return false;
            }
            WarMapUnitCommand cmd;
            cmd.unit = v["unit"].asInt();
            if (!readCommand(v, cmd, cfg, err)) {
                err = "command " + std::to_string(i) + ": " + err;
                return false;
            }
            cfg.commands.push_back(cmd);
        }
    }
    // targetId -> units 下标, 并校验所有命令 (unit 内嵌 + 顶层)。
    const auto validCommand = [&](WarMapUnitCommand& c) -> bool {
        if (c.targetId >= 0) {
            c.target = -1;
            for (size_t k = 0; k < cfg.units.size(); ++k) {
                if (cfg.units[k].id == c.targetId) {
                    c.target = (int)k;
                    break;
                }
            }
            if (c.target < 0) {
                err = "command target unit id not found";
                return false;
            }
        }
        if (c.target >= (int)cfg.units.size()) {
            err = "unit command target out of range";
            return false;
        }
        if (c.mine >= (int)cfg.mines.size()) {
            err = "unit command mine out of range";
            return false;
        }
        if (c.castle >= (int)cfg.castles.size()) {
            err = "unit command castle out of range";
            return false;
        }
        return true;
    };
    for (WarMapUnitConfig& u : cfg.units) {
        for (WarMapUnitCommand& c : u.commands)
            if (!validCommand(c))
                return false;
    }
    for (WarMapUnitCommand& c : cfg.commands)
        if (!validCommand(c))
            return false;
    // 纯地形基础图 (check 的 base): 没有单位也没有城堡, 不做胜负校验。
    if (cfg.units.empty() && cfg.castles.empty()) {
        out = std::move(cfg);
        err.clear();
        return true;
    }

    bool victorySpecified = root.isMember("victory");
    bool victoryTeamSpecified = false;
    if (victorySpecified) {
        const Json::Value& v = root["victory"];
        if (!v.isObject()) {
            err = "'victory' must be an object";
            return false;
        }
        const Json::Value& typeValue = v.isMember("type") ? v["type"] : v["mode"];
        if (!parseVictoryType(typeValue, cfg.victory.type)) {
            err = "unknown victory type";
            return false;
        }
        const Json::Value& teamValue = v.isMember("team") ? v["team"] : v["side"];
        if (!teamValue.isNull()) {
            if (!parseTeam(teamValue, cfg.victory.team)) {
                err = "victory team must be blue/red";
                return false;
            }
            victoryTeamSpecified = true;
        }
        const Json::Value& castleValue = v.isMember("castle") ? v["castle"] : v["building"];
        if (!castleValue.isNull()) {
            if (!castleValue.isInt()) {
                err = "victory castle must be an index";
                return false;
            }
            cfg.victory.building = castleValue.asInt();
        }
        if (v.isMember("goal") && !parsePos(v["goal"], cfg.victory.goal)) {
            err = "victory goal must be [col,row]";
            return false;
        }
        if (v.isMember("radius") && v["radius"].isNumeric())
            cfg.victory.radius = v["radius"].asDouble();
        if (v.isMember("seconds") && v["seconds"].isNumeric())
            cfg.victory.seconds = v["seconds"].asDouble();
    }

    // 未指定胜利方时: 单阵营地图用唯一阵营, 双阵营默认蓝方。
    if (!victoryTeamSpecified) {
        bool hasBlue = false, hasRed = false;
        for (const WarMapCastleConfig& c : cfg.castles) {
            if (c.team == WarTeam::Blue) hasBlue = true;
            else hasRed = true;
        }
        for (const WarMapUnitConfig& u : cfg.units) {
            if (u.team == WarTeam::Blue) hasBlue = true;
            else hasRed = true;
        }
        if (hasBlue && !hasRed) cfg.victory.team = WarTeam::Blue;
        else if (hasRed && !hasBlue) cfg.victory.team = WarTeam::Red;
    }

    // 未写 victory 时给一个可用默认值:
    // 有敌城堡 -> 摧毁它; 只有敌单位 -> 消灭所有敌人; 单阵营 -> 坚持 60 秒。
    if (!victorySpecified) {
        bool enemyCastle = false, enemyUnits = false, ownUnits = false;
        for (const WarMapCastleConfig& c : cfg.castles) {
            if (c.team != cfg.victory.team)
                enemyCastle = true;
        }
        for (const WarMapUnitConfig& u : cfg.units) {
            if (u.team == cfg.victory.team) ownUnits = true;
            else enemyUnits = true;
        }
        if (enemyCastle) {
            cfg.victory.type = WarMapVictoryConfig::Type::DestroyBuilding;
        } else if (enemyUnits) {
            cfg.victory.type = WarMapVictoryConfig::Type::EliminateAll;
        } else if (ownUnits) {
            cfg.victory.type = WarMapVictoryConfig::Type::SurviveTime;
            cfg.victory.seconds = 60.0;
        } else {
            err = "fixed map needs units or an enemy castle";
            return false;
        }
    }

    switch (cfg.victory.type) {
    case WarMapVictoryConfig::Type::DestroyBuilding:
        if (cfg.victory.building >= 0) {
            if (cfg.victory.building >= (int)cfg.castles.size() ||
                cfg.castles[cfg.victory.building].team == cfg.victory.team) {
                err = "victory castle index out of range or friendly";
                return false;
            }
        } else {
            for (size_t i = 0; i < cfg.castles.size(); ++i) {
                if (cfg.castles[i].team != cfg.victory.team) {
                    cfg.victory.building = (int)i;
                    break;
                }
            }
        }
        if (cfg.victory.building < 0) {
            err = "destroy_building needs an enemy castle";
            return false;
        }
        break;
    case WarMapVictoryConfig::Type::ReachPoint:
        if (cfg.victory.goal.first < 0 || cfg.victory.goal.second < 0 ||
            cfg.victory.goal.first >= cfg.cols || cfg.victory.goal.second >= cfg.rows) {
            err = "reach_point needs a valid goal";
            return false;
        }
        if (cfg.victory.radius <= 0) {
            err = "reach_point radius must be positive";
            return false;
        }
        break;
    case WarMapVictoryConfig::Type::SurviveTime:
        if (cfg.victory.seconds <= 0) {
            err = "survive_time needs positive seconds";
            return false;
        }
        break;
    case WarMapVictoryConfig::Type::EliminateAll:
        break;
    }

    // 单阵营地图不能设置"消灭所有敌人": 没有敌人可消灭。
    if (cfg.victory.type == WarMapVictoryConfig::Type::EliminateAll) {
        bool hasEnemy = false;
        for (const WarMapUnitConfig& u : cfg.units) {
            if (u.team != cfg.victory.team) {
                hasEnemy = true;
                break;
            }
        }
        for (const WarMapCastleConfig& c : cfg.castles) {
            if (c.team != cfg.victory.team) {
                hasEnemy = true;
                break;
            }
        }
        if (!hasEnemy) {
            err = "eliminate_all needs an opposing team; use reach_point/survive_time";
            return false;
        }
    }

    out = std::move(cfg);
    err.clear();
    return true;
}

bool loadWarMapConfig(const std::string& file, WarMapConfig& out, std::string& err)
{
    std::ifstream in(file.c_str(), std::ios::binary);
    if (!in) {
        err = "cannot open " + file;
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return parseWarMapConfig(ss.str(), out, err);
}
