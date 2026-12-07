#include "war_command.h"

#include "JZJson/JZJson.h"

#include <algorithm>
#include <cctype>

namespace {

std::string lowerAscii(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
    }
    return out;
}

// 历史写法/连写别名统一成规范名 (环境服务与固定图都用过这些)。
void normalizeTypeName(std::string& name)
{
    name = lowerAscii(name);
    if (name == "attackmove") name = "attack_move";
    else if (name == "attackunit") name = "attack_unit";
    else if (name == "attackcastle" || name == "siege") name = "attack_castle";
    else if (name == "build_unit_building" || name == "buildunitbuilding") name = "build";
    else if (name == "merge_stacks" || name == "mergestacks") name = "merge";
    else if (name == "split_stack" || name == "splitstack") name = "split";
    else if (name == "toggle_autopilot" || name == "auto_pilot") name = "autopilot";
}

const char* const kTypeNames[] = {
    "guard", "hold", "move", "attack_move", "patrol", "attack_unit",
    "attack_castle", "follow", "gather", "recruit", "build", "merge",
    "split", "autopilot"
};

struct SourceName
{
    WarCommandSource source;
    const char* name;
};

const SourceName kSourceNames[] = {
    { WarCommandSource::Player, "player" },
    { WarCommandSource::Ai, "ai" },
    { WarCommandSource::Script, "script" },
    { WarCommandSource::Env, "env" },
    { WarCommandSource::Replay, "replay" }
};

const char* teamName(WarTeam team)
{
    return team == WarTeam::Blue ? "blue" : "red";
}

// 兵种 id 与 war_map_config 的 parseKind 同一套, 不复用 WarUnitType::name()
// (那是 units.csv 的显示名, CSV 未加载时会断言)。
bool kindFromName(const std::string& name, WarUnitKind& out)
{
    const std::string s = lowerAscii(name);
    if (s == "sword") out = WarUnitKind::Sword;
    else if (s == "archer") out = WarUnitKind::Archer;
    else if (s == "knight") out = WarUnitKind::Knight;
    else if (s == "mage") out = WarUnitKind::Mage;
    else if (s == "priest") out = WarUnitKind::Priest;
    else if (s == "hero") out = WarUnitKind::Hero;
    else return false;
    return true;
}

const char* kindName(WarUnitKind kind)
{
    switch (kind) {
    case WarUnitKind::Sword:  return "sword";
    case WarUnitKind::Archer: return "archer";
    case WarUnitKind::Knight: return "knight";
    case WarUnitKind::Mage:   return "mage";
    case WarUnitKind::Priest: return "priest";
    case WarUnitKind::Hero:   return "hero";
    default:                  return "sword";
    }
}

std::vector<double> pointJson(const WarWorldPoint& p)
{
    std::vector<double> v;
    v.push_back(p.first);
    v.push_back(p.second);
    return v;
}

// ---- 读: 先判成员是否存在, 再交给 JZJsonStream, 缺字段不误报类型错 ----

bool readPointMember(JZJsonStream& s, const char* name, bool& has, WarWorldPoint& point)
{
    has = false;
    Json::Value* obj = s.curValue();
    if (!obj->isMember(name))
        return true;

    std::vector<double> v;
    if (!s.readMember(name, v))
        return false;
    if (v.size() < 2) {
        s.setErrorString(std::string(name) + " needs [x,y]");
        return false;
    }
    point = WarWorldPoint(v[0], v[1]);
    has = true;
    return true;
}

bool readPointsMember(JZJsonStream& s, const char* name, std::vector<WarWorldPoint>& out)
{
    Json::Value* obj = s.curValue();
    if (!obj->isMember(name))
        return true;

    std::vector<std::vector<double>> raw;
    if (!s.readMember(name, raw))
        return false;
    for (const std::vector<double>& v : raw) {
        if (v.size() < 2) {
            s.setErrorString(std::string(name) + " entries need [x,y]");
            return false;
        }
        out.push_back(WarWorldPoint(v[0], v[1]));
    }
    return true;
}

bool readUnitsMember(JZJsonStream& s, std::vector<int>& units)
{
    Json::Value* obj = s.curValue();
    if (obj->isMember("units"))
        return s.readMember("units", units);

    // 旧协议单条命令用 "unit": id。
    if (obj->isMember("unit")) {
        int id = -1;
        if (!s.readMember("unit", id))
            return false;
        units.push_back(id);
    }
    return true;
}

// team/kind 兼容名字 ("blue"/"archer") 与下标 (0/1, 兵种枚举值)。
bool readTeamMember(JZJsonStream& s, WarTeam& team)
{
    Json::Value* obj = s.curValue();
    if (!obj->isMember("team"))
        return true;

    if ((*obj)["team"].isInt()) {
        int n = 0;
        if (!s.readMember("team", n))
            return false;
        if (n != 0 && n != 1) {
            s.setErrorString("team must be blue/red");
            return false;
        }
        team = (WarTeam)n;
        return true;
    }

    std::string name;
    if (!s.readMember("team", name))
        return false;
    const std::string t = lowerAscii(name);
    if (t == "blue") team = WarTeam::Blue;
    else if (t == "red") team = WarTeam::Red;
    else {
        s.setErrorString("unknown team: " + name);
        return false;
    }
    return true;
}

bool readKindMember(JZJsonStream& s, WarUnitKind& kind)
{
    Json::Value* obj = s.curValue();
    if (!obj->isMember("kind"))
        return true;

    if ((*obj)["kind"].isInt()) {
        int n = 0;
        if (!s.readMember("kind", n))
            return false;
        if (n < 0 || n >= (int)WarUnitKind::Count) {
            s.setErrorString("kind out of range");
            return false;
        }
        kind = (WarUnitKind)n;
        return true;
    }

    std::string name;
    if (!s.readMember("kind", name))
        return false;
    if (!kindFromName(name, kind)) {
        s.setErrorString("unknown unit kind: " + name);
        return false;
    }
    return true;
}

bool isRegularKind(WarUnitKind kind)
{
    return kind != WarUnitKind::Hero && (int)kind < (int)WarUnitKind::Count;
}

} // namespace

// ============================================================================
// 基类
// ============================================================================

const char* warCommandSourceName(WarCommandSource source)
{
    for (const SourceName& e : kSourceNames) {
        if (e.source == source)
            return e.name;
    }
    return "player";
}

bool warCommandSourceFromName(const std::string& name, WarCommandSource& out)
{
    const std::string s = lowerAscii(name);
    for (const SourceName& e : kSourceNames) {
        if (s == e.name) {
            out = e.source;
            return true;
        }
    }
    return false;
}

void WarCommand::writeJson(JZJsonStream& s) const
{
    s.writeMember("type", std::string(typeName()));
    s.writeMember("tick", tick);
    if (seq >= 0)
        s.writeMember("seq", seq);
    s.writeMember("source", std::string(warCommandSourceName(source)));
    writeBody(s);
}

void WarCommand::readJson(JZJsonStream& s)
{
    Json::Value* obj = s.curValue();
    if (obj->type() != Json::objectValue) {
        s.setErrorString("command is not an object");
        return;
    }

    std::string name;
    if (!s.readMember("type", name))
        return;
    normalizeTypeName(name);
    if (name != typeName()) {
        s.setErrorString("command type mismatch: " + name);
        return;
    }

    if (!s.readMemberDefault("tick", tick, -1))
        return;
    if (!s.readMemberDefault("seq", seq, -1))
        return;

    if (obj->isMember("source")) {
        std::string sourceName;
        if (!s.readMember("source", sourceName))
            return;
        if (!warCommandSourceFromName(sourceName, source)) {
            s.setErrorString("unknown command source: " + sourceName);
            return;
        }
    }

    if (!readBody(s))
        return;
    if (s.isError())
        return;

    std::string error;
    if (!validate(error))
        s.setErrorString(error);
}

// ============================================================================
// 单位命令
// ============================================================================

bool WarUnitOrderCommand::validate(std::string& error) const
{
    if (units.empty()) {
        error = std::string(typeName()) + " needs units";
        return false;
    }
    return true;
}

void WarUnitOrderCommand::writeBody(JZJsonStream& s) const
{
    if (!units.empty())
        s.writeMember("units", units);
}

bool WarUnitOrderCommand::readBody(JZJsonStream& s)
{
    return readUnitsMember(s, units);
}

bool WarPointCommand::validate(std::string& error) const
{
    if (!WarUnitOrderCommand::validate(error))
        return false;
    if (!hasPoint) {
        error = std::string(typeName()) + " needs point";
        return false;
    }
    return true;
}

void WarPointCommand::writeBody(JZJsonStream& s) const
{
    WarUnitOrderCommand::writeBody(s);
    if (hasPoint)
        s.writeMember("point", pointJson(point));
}

bool WarPointCommand::readBody(JZJsonStream& s)
{
    if (!WarUnitOrderCommand::readBody(s))
        return false;
    return readPointMember(s, "point", hasPoint, point);
}

bool WarPatrolCommand::validate(std::string& error) const
{
    if (!WarUnitOrderCommand::validate(error))
        return false;
    if (points.size() < 2) {
        error = "patrol needs at least two points";
        return false;
    }
    return true;
}

void WarPatrolCommand::writeBody(JZJsonStream& s) const
{
    WarUnitOrderCommand::writeBody(s);
    std::vector<std::vector<double>> raw;
    for (const WarWorldPoint& p : points)
        raw.push_back(pointJson(p));
    s.writeMember("points", raw);
}

bool WarPatrolCommand::readBody(JZJsonStream& s)
{
    if (!WarUnitOrderCommand::readBody(s))
        return false;
    return readPointsMember(s, "points", points);
}

bool WarAttackUnitCommand::validate(std::string& error) const
{
    if (!WarUnitOrderCommand::validate(error))
        return false;
    if (targetId < 0) {
        error = "attack_unit needs target unit id";
        return false;
    }
    return true;
}

void WarAttackUnitCommand::writeBody(JZJsonStream& s) const
{
    WarUnitOrderCommand::writeBody(s);
    s.writeMember("target", targetId);
}

bool WarAttackUnitCommand::readBody(JZJsonStream& s)
{
    if (!WarUnitOrderCommand::readBody(s))
        return false;
    return s.readMemberDefault("target", targetId, -1);
}

bool WarAttackCastleCommand::validate(std::string& error) const
{
    if (!WarUnitOrderCommand::validate(error))
        return false;
    if (castle < 0) {
        error = "attack_castle needs castle index";
        return false;
    }
    return true;
}

void WarAttackCastleCommand::writeBody(JZJsonStream& s) const
{
    WarUnitOrderCommand::writeBody(s);
    s.writeMember("castle", castle);
}

bool WarAttackCastleCommand::readBody(JZJsonStream& s)
{
    if (!WarUnitOrderCommand::readBody(s))
        return false;
    return s.readMemberDefault("castle", castle, -1);
}

bool WarFollowCommand::validate(std::string& error) const
{
    if (!WarUnitOrderCommand::validate(error))
        return false;
    if (targetId < 0) {
        error = "follow needs target unit id";
        return false;
    }
    return true;
}

void WarFollowCommand::writeBody(JZJsonStream& s) const
{
    WarUnitOrderCommand::writeBody(s);
    s.writeMember("target", targetId);
}

bool WarFollowCommand::readBody(JZJsonStream& s)
{
    if (!WarUnitOrderCommand::readBody(s))
        return false;
    return s.readMemberDefault("target", targetId, -1);
}

bool WarGatherCommand::validate(std::string& error) const
{
    if (!WarUnitOrderCommand::validate(error))
        return false;
    if (mine < 0) {
        error = "gather needs mine index";
        return false;
    }
    return true;
}

void WarGatherCommand::writeBody(JZJsonStream& s) const
{
    WarUnitOrderCommand::writeBody(s);
    s.writeMember("mine", mine);
}

bool WarGatherCommand::readBody(JZJsonStream& s)
{
    if (!WarUnitOrderCommand::readBody(s))
        return false;
    return s.readMemberDefault("mine", mine, -1);
}

// ============================================================================
// 城堡命令
// ============================================================================

bool WarCastleCommand::validate(std::string& error) const
{
    if (!isRegularKind(kind)) {
        error = std::string(typeName()) + " needs a regular unit kind";
        return false;
    }
    return true;
}

void WarCastleCommand::writeBody(JZJsonStream& s) const
{
    s.writeMember("team", std::string(teamName(team)));
    s.writeMember("kind", std::string(kindName(kind)));
}

bool WarCastleCommand::readBody(JZJsonStream& s)
{
    if (!readTeamMember(s, team))
        return false;
    return readKindMember(s, kind);
}

// ============================================================================
// 其余
// ============================================================================

bool WarMergeCommand::validate(std::string& error) const
{
    if (targetId < 0 || sourceId < 0 || targetId == sourceId) {
        error = "merge needs distinct target and source ids";
        return false;
    }
    return true;
}

void WarMergeCommand::writeBody(JZJsonStream& s) const
{
    s.writeMember("target", targetId);
    s.writeMember("source", sourceId);
}

bool WarMergeCommand::readBody(JZJsonStream& s)
{
    if (!s.readMemberDefault("target", targetId, -1))
        return false;
    return s.readMemberDefault("source", sourceId, -1);
}

bool WarSplitCommand::validate(std::string& error) const
{
    if (!WarUnitOrderCommand::validate(error))
        return false;
    if (units.size() != 1) {
        error = "split needs exactly one unit";
        return false;
    }
    return true;
}

void WarAutoPilotCommand::writeBody(JZJsonStream& s) const
{
    s.writeMember("on", on);
}

bool WarAutoPilotCommand::readBody(JZJsonStream& s)
{
    return s.readMemberDefault("on", on, false);
}

// ============================================================================
// 工厂 + JSON
// ============================================================================

WarCommandPtr createWarCommand(const std::string& typeName)
{
    std::string name = typeName;
    normalizeTypeName(name);

    if (name == "guard") return std::make_shared<WarGuardCommand>();
    if (name == "hold") return std::make_shared<WarHoldCommand>();
    if (name == "move") return std::make_shared<WarMoveCommand>();
    if (name == "attack_move") return std::make_shared<WarAttackMoveCommand>();
    if (name == "patrol") return std::make_shared<WarPatrolCommand>();
    if (name == "attack_unit") return std::make_shared<WarAttackUnitCommand>();
    if (name == "attack_castle") return std::make_shared<WarAttackCastleCommand>();
    if (name == "follow") return std::make_shared<WarFollowCommand>();
    if (name == "gather") return std::make_shared<WarGatherCommand>();
    if (name == "recruit") return std::make_shared<WarRecruitCommand>();
    if (name == "build") return std::make_shared<WarBuildCommand>();
    if (name == "merge") return std::make_shared<WarMergeCommand>();
    if (name == "split") return std::make_shared<WarSplitCommand>();
    if (name == "autopilot") return std::make_shared<WarAutoPilotCommand>();
    return nullptr;
}

bool isWarCommandType(const std::string& typeName)
{
    std::string name = typeName;
    normalizeTypeName(name);
    for (const char* known : kTypeNames) {
        if (name == known)
            return true;
    }
    return false;
}

const char* warCommandTypeName(const WarCommand& cmd)
{
    return cmd.typeName();
}

void operator<<(JZJsonStream& s, const WarCommand& cmd)
{
    cmd.writeJson(s);
}

void operator>>(JZJsonStream& s, WarCommand& cmd)
{
    cmd.readJson(s);
}

Json::Value warCommandToJson(const WarCommand& cmd)
{
    Json::Value root(Json::objectValue);
    JZJsonStream s;
    s.open(&root);
    s << cmd;
    return root;
}

bool parseWarCommand(const Json::Value& value, WarCommandPtr& out, std::string& error)
{
    out.reset();
    if (!value.isObject()) {
        error = "command must be an object";
        return false;
    }
    if (!value.isMember("type") || !value["type"].isString()) {
        error = "command needs string 'type'";
        return false;
    }

    const std::string type = value["type"].asString();
    WarCommandPtr cmd = createWarCommand(type);
    if (!cmd) {
        error = "unknown command type: " + type;
        return false;
    }

    JZJsonStream s;
    s.open(&value);
    s >> *cmd;
    if (s.isError()) {
        error = s.errorString();
        return false;
    }
    out = cmd;
    error.clear();
    return true;
}

Json::Value warCommandsToJson(const WarCommandList& list)
{
    Json::Value root(Json::arrayValue);
    for (const WarCommandPtr& cmd : list) {
        if (cmd)
            root.append(warCommandToJson(*cmd));
        else
            root.append(Json::Value(Json::nullValue));
    }
    return root;
}

bool warCommandsFromJson(const Json::Value& value, WarCommandList& out, std::string& error)
{
    out.clear();
    if (!value.isArray()) {
        error = "commands must be an array";
        return false;
    }

    for (Json::ArrayIndex i = 0; i < value.size(); ++i) {
        WarCommandPtr cmd;
        if (!parseWarCommand(value[i], cmd, error)) {
            error = "commands[" + std::to_string(i) + "]: " + error;
            out.clear();
            return false;
        }
        out.push_back(cmd);
    }
    error.clear();
    return true;
}

bool parseWarCommandsText(const std::string& text, WarCommandList& out, std::string& error)
{
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(text, root)) {
        error = "invalid JSON";
        return false;
    }
    return warCommandsFromJson(root, out, error);
}

// ============================================================================
// 回放
// ============================================================================

void WarCommandLog::clear()
{
    m_commands.clear();
    m_nextSeq = 0;
}

void WarCommandLog::append(const WarCommandPtr& cmd)
{
    if (!cmd)
        return;
    if (cmd->seq < 0)
        cmd->seq = m_nextSeq;
    if (cmd->seq >= m_nextSeq)
        m_nextSeq = cmd->seq + 1;
    m_commands.push_back(cmd);
}

Json::Value WarCommandLog::toJson() const
{
    return warCommandsToJson(m_commands);
}

bool WarCommandLog::fromJson(const Json::Value& value, std::string& error)
{
    clear();

    WarCommandList list;
    if (!warCommandsFromJson(value, list, error))
        return false;

    int lastTick = -1;
    int lastSeq = -1;
    for (const WarCommandPtr& cmd : list) {
        if (!cmd) {
            error = "command log contains null command";
            clear();
            return false;
        }
        if (cmd->tick < lastTick) {
            error = "command log is not ordered by tick (seq " +
                    std::to_string(cmd->seq) + ")";
            clear();
            return false;
        }
        if (cmd->seq < lastSeq) {
            error = "command log is not ordered by seq";
            clear();
            return false;
        }
        lastTick = cmd->tick;
        lastSeq = cmd->seq;
        m_commands.push_back(cmd);
        m_nextSeq = lastSeq + 1;
    }
    error.clear();
    return true;
}

int WarCommandReplayer::nextTick() const
{
    if (finished() || !m_log[m_index])
        return -1;
    return m_log[m_index]->tick;
}

void WarCommandReplayer::takeDue(int tick, WarCommandList& out)
{
    while (!finished()) {
        const WarCommandPtr& cmd = m_log[m_index];
        if (cmd && cmd->tick > tick)
            break;
        if (cmd)
            out.push_back(cmd);
        ++m_index;
    }
}


