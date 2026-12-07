#include "war_env_server.h"

#include "war_scene.h"
#include "war_unit_behavior.h"

#include "JZDebug.h"
#include "JZApplication.h"
#include "JZNet/JZWebSocket.h"
#include "JZNet/JZWebSocketServer.h"

#include <future>

JZ_OBJECT_IMPL(WarEnvServer, JZObject)


namespace {

Json::Value cellJson(const std::pair<int, int>& c)
{
    Json::Value v(Json::arrayValue);
    v.append(c.first);
    v.append(c.second);
    return v;
}

} // namespace

// ---------------------------------------------------------------------------
// 网络线程: 解析消息 -> 分发事件; 不碰 WarScene 状态。
// ---------------------------------------------------------------------------
class WarEnvServer::NetWorker : public JZObject
{
public:
    explicit NetWorker(WarEnvServer* owner)
        : JZObject(nullptr), m_owner(owner), m_server(new JZWebSocketServer(this))
    {
        connect(&m_server->sigAccept, this, &NetWorker::onAccept);
    }

    bool listen(int port)
    {
        return m_server->listen("127.0.0.1", port);
    }

    void sendText(const std::string& text)
    {
        if (m_clientGuard && m_client)
            m_client->sendTextMessage(text);
    }

protected:
    void onAccept()
    {
        JZWebSocket* socket = m_server->nextPendingConnection();
        if (!socket)
            return;
        // 只允许一个客户端: 后来者回错误包并立即断开, 不影响已连接的控制方。
        if (m_client && m_client != socket) {
            Json::Value bad(Json::objectValue);
            bad["ok"] = false;
            bad["cmd"] = "reject";
            bad["error"] = "client already connected";
            Json::FastWriter writer;
            socket->sendTextMessage(writer.write(bad));
            socket->disconnectFromHost();
            socket->deleteLater();
            jzInfo() << "WarEnvServer rejected extra client (already connected)";
            return;
        }
        m_client = socket;
        m_clientGuard = socket->guardPointer();
        connect(&socket->sigDisconnected, this, &NetWorker::onDisconnected);
        connect(&socket->sigTextMessageReceived, this, &NetWorker::onMessage);
        m_owner->setClientConnected(true);
        jzInfo() << "WarEnvServer client connected";
    }

    void onDisconnected()
    {
        if (sender() != m_client)
            return;
        m_client = nullptr;
        m_clientGuard = JZObjectPointer();
        m_owner->setClientConnected(false);
        m_owner->cancelClient();
        m_owner->postEnd();             // 只结束本局, 不退出进程
        jzInfo() << "WarEnvServer client disconnected";
    }

    void onMessage(const std::string& text)
    {
        Json::Reader reader;
        Json::Value req(Json::objectValue);
        if (!reader.parse(text, req) || !req.isObject()) {
            Json::Value bad(Json::objectValue);
            bad["ok"] = false;
            bad["error"] = "invalid json";
            reply(bad);
            return;
        }

        const int seq = req.get("seq", 0).asInt();
        const std::string cmd = req.get("cmd", "").asString();

        // 纯协议命令: 网络线程直接回, 不打扰游戏线程
        if (cmd == "ping" || cmd == "hello") {
            Json::Value ack(Json::objectValue);
            ack["cmd"] = cmd == "ping" ? "pong" : "hello_ack";
            ack["seq"] = seq;
            ack["ok"] = true;
            if (cmd == "hello") {
                ack["protocol"] = 9;
                ack["flow"] = "connect -> start(seed) -> round_begin -> round_policy (no actions = no policy)";
            }
            reply(ack);
            return;
        }

        // 游戏状态命令: 统一同步投递到游戏线程, 用游戏线程生成的回包统一回复
        Json::Value result(Json::objectValue);
        if (cmd == "start") {
            result = m_owner->postStart(req.get("seed", 0).asUInt(), seq);
        } else if (cmd == "reset") {
            result = m_owner->postReset(req.get("seed", 0).asUInt(), seq);
        } else if (cmd == "get_state") {
            result = m_owner->postState(seq);
        } else if (cmd == "round_policy") {
            Json::Value actions(Json::arrayValue);
            if (req.isMember("actions") && req["actions"].isArray())
                actions = req["actions"];
            result = m_owner->postPolicy(actions, seq);
        } else {
            result["ok"] = false;
            result["error"] = "unknown cmd: " + cmd;
            result["seq"] = seq;
        }
        reply(result);
    }

private:
    void reply(const Json::Value& v)
    {
        Json::FastWriter writer;
        sendText(writer.write(v));
    }

    WarEnvServer* m_owner = nullptr;
    JZWebSocketServer* m_server = nullptr;
    JZWebSocket* m_client = nullptr;
    JZObjectPointer m_clientGuard;
};

// ---------------------------------------------------------------------------
WarEnvServer::WarEnvServer(WarScene* scene, JZObject* parent)
    : JZObject(parent), m_scene(scene)
{
}

WarEnvServer::~WarEnvServer()
{
    m_stopping = true;
    if (m_netThread) {
        m_netThread->quit();
        m_netThread->wait();
        delete m_netThread;
        m_netThread = nullptr;
    }
}

bool WarEnvServer::start(int port)
{
    m_netThread = new JZThread();
    m_worker = new NetWorker(this);
    m_worker->moveToThread(m_netThread);
    m_netThread->start();

    std::promise<bool> started;
    std::future<bool> result = started.get_future();
    NetWorker* worker = m_worker;
    runOnObject(worker, [worker, port, &started]() {
        started.set_value(worker->listen(port));
    });
    const bool ok = result.get();
    if (!ok)
        jzError() << "WarEnvServer listen failed on port" << port;
    else
        jzInfo() << "WarEnvServer listening ws://127.0.0.1:" << port;
    return ok;
}

Json::Value WarEnvServer::postEvent(WarEnvEvent::Kind kind, int seq, unsigned int seed,
                                    const Json::Value& data)
{
    // sendEvent: 跨线程 → postEventAndWait, 阻塞到游戏线程 customEvent 处理完并回填 result。
    // 同线程 → 直接 notify。事件用栈对象, 框架不 delete (e.sem 非空分支)。
    Json::Value result(Json::objectValue);
    if (!jzApp || !m_scene)
        return result;
    WarEnvEvent e(kind, seq, seed);
    e.setData(data);
    e.result = &result;
    jzApp->sendEvent(m_scene, &e);
    return result;
}

Json::Value WarEnvServer::postStart(unsigned int seed, int seq)
{
    return postEvent(WarEnvEvent::Start, seq, seed);
}

Json::Value WarEnvServer::postPolicy(const Json::Value& actions, int seq)
{
    return postEvent(WarEnvEvent::Policy, seq, 0, actions);
}

Json::Value WarEnvServer::postReset(unsigned int seed, int seq)
{
    return postEvent(WarEnvEvent::Reset, seq, seed);
}

Json::Value WarEnvServer::postState(int seq)
{
    return postEvent(WarEnvEvent::State, seq);
}

Json::Value WarEnvServer::postEnd()
{
    return postEvent(WarEnvEvent::End, 0);
}

void WarEnvServer::setClientConnected(bool connected)
{
    m_hasClient = connected;
}

void WarEnvServer::cancelClient()
{
}

void WarEnvServer::sendReply(const Json::Value& v)
{
    if (!m_worker)
        return;
    Json::FastWriter writer;
    const std::string text = writer.write(v);
    NetWorker* worker = m_worker;
    runOnObject(worker, [worker, text]() {
        worker->sendText(text);
    });
}

void WarEnvServer::resetEvents()
{
    m_scene->m_envDamageEnemyCastle = 0;
    m_scene->m_envDamageOwnCastle = 0;
    m_scene->m_envKills = 0;
    m_scene->m_envDeaths = 0;
    m_scene->m_envMinesGained = 0;
    m_scene->m_envMinesLost = 0;
}

Json::Value WarEnvServer::buildState(const char* cmd, int seq) const
{
    Json::Value root(Json::objectValue);
    if (!m_scene) {
        root["ok"] = false;
        root["error"] = "no scene";
        return root;
    }

    root["ok"] = true;
    root["cmd"] = cmd;
    root["seq"] = seq;
    root["protocol"] = 9;
    root["seed"] = m_scene->m_seed;
    root["elapsed"] = m_scene->m_elapsed;
    root["finished"] = m_scene->m_finished;
    root["winner"] = (int)m_scene->m_winner;
    root["tick"] = m_scene->m_envTick;
    root["autopilot"] = m_scene->m_autoPilot;

    const int cols = m_scene->m_terrain.columns();
    const int rows = m_scene->m_terrain.rows();
    root["cols"] = cols;
    root["rows"] = rows;
    // 地形只在 reset 换种子时变, 缓存起来避免每轮重建 40x26 数组。
    if (m_cachedTerrainSeed != m_scene->m_seed || m_cachedTerrain.empty()) {
        Json::Value terrain(Json::arrayValue);
        for (int r = 0; r < rows; ++r) {
            Json::Value row(Json::arrayValue);
            for (int c = 0; c < cols; ++c)
                row.append(m_scene->m_terrain.tileAt(c, r));
            terrain.append(row);
        }
        m_cachedTerrain = terrain;
        m_cachedTerrainSeed = m_scene->m_seed;
    }
    root["terrain"] = m_cachedTerrain;

    Json::Value castles(Json::arrayValue);
    for (size_t i = 0; i < m_scene->m_castles.size(); ++i) {
        const WarCastle& c = m_scene->m_castles[i];
        Json::Value o(Json::objectValue);
        o["team"] = (int)c.team;
        o["hp"] = c.hp;
        o["max_hp"] = c.maxHp;
        Json::Value cells(Json::arrayValue);
        for (const WarCell& cell : c.cells)
            cells.append(cellJson(cell));
        o["cells"] = cells;
        castles.append(o);
    }
    root["castles"] = castles;

    Json::Value players(Json::arrayValue);
    for (const WarPlayer& p : m_scene->m_players) {
        Json::Value o(Json::objectValue);
        o["id"] = p.id;
        o["team"] = (int)p.team;
        o["human"] = p.human;
        o["gold"] = p.gold;
        o["strategy"] = p.strategyChoice;
        o["strategy_score"] = p.strategyScore;
        players.append(o);
    }
    root["players"] = players;

    Json::Value mines(Json::arrayValue);
    for (const WarScene::Mine& m : m_scene->m_mines) {
        Json::Value o(Json::objectValue);
        o["cell"] = cellJson(m.cell);
        o["owner"] = m.owner;
        o["capture"] = m.capture;
        mines.append(o);
    }
    root["mines"] = mines;

    const int kinds = (int)WarUnitKind::Count;
    int blueCount[8] = {0}, redCount[8] = {0};
    Json::Value units(Json::arrayValue);
    m_scene->m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        const int k = (int)u.kind;
        if (!u.dead) {
            if (u.team == WarTeam::Blue && k < 8) ++blueCount[k];
            if (u.team == WarTeam::Red && k < 8) ++redCount[k];
        }
        Json::Value o(Json::objectValue);
        o["id"] = u.id;
        o["team"] = (int)u.team;
        o["kind"] = k;
        o["hp"] = u.hp;
        o["max_hp"] = u.maxHp;
        o["count"] = u.count;
        o["total_hp"] = WarUnitBehavior::totalHp(u);
        o["x"] = u.x;
        o["y"] = u.y;
        o["cell"] = cellJson(u.cell);
        o["guard_cell"] = cellJson(u.guardCell);
        o["move_target"] = cellJson(u.moveTarget);
        // Order::AttackCastle 只保留历史编号, 不再作为有效命令下发。
        o["order"] = (int)(u.order == WarOrder::AttackCastle
                           ? WarOrder::AttackMove : u.order);
        o["chase_id"] = u.chaseId;
        o["follow_id"] = u.followId;
        o["gather_mine"] = u.gatherMine;
        o["target_castle"] = u.targetCastle;
        o["hold"] = u.hold;
        Json::Value commandPath(Json::arrayValue);
        for (const auto& cell : u.commandPath)
            commandPath.append(cellJson(cell));
        o["command_path"] = commandPath;
        o["command_index"] = (int)u.commandIndex;
        o["dead"] = u.dead;
        o["star"] = u.star;
        o["xp"] = u.xp;
        o["buffs"] = (int)u.buffs.size();
        units.append(o);
    });
    root["units"] = units;

    Json::Value blue(Json::arrayValue), red(Json::arrayValue);
    for (int i = 0; i < kinds; ++i) {
        blue.append(blueCount[i]);
        red.append(redCount[i]);
    }
    Json::Value counts(Json::objectValue);
    counts["blue"] = blue;
    counts["red"] = red;
    root["unit_counts"] = counts;

    Json::Value legal(Json::objectValue);
    Json::Value recruitable(Json::arrayValue);
    const WarPlayer* bluePlayer = m_scene->playerForTeam(WarTeam::Blue);
    const double gold = bluePlayer ? bluePlayer->gold : 0;
    for (int i = 0; i < kinds; ++i) {
        const int cost = WarUnitType::cost((WarUnitKind)i);
        if (m_scene->unitCount(WarTeam::Blue) < 20 && gold >= cost)
            recruitable.append(i);
    }
    legal["recruit"] = recruitable;
    // unit 命令必须显式带 unit/units; 状态不再暴露 selectable。
    root["legal"] = legal;

    return root;
}

void WarEnvServer::forEachUnit(const Json::Value& action, Json::Value& errors,
                               const std::function<void(WarUnit*)>& fn)
{
    auto one = [&](int id) {
        WarUnit* u = m_scene ? m_scene->findUnit(id) : nullptr;
        if (!u || u->dead || u->team != WarTeam::Blue) {
            errors.append("invalid or dead blue unit id");
            return;
        }
        fn(u);
    };

    // 命令必须显式指定执行单位: unit=单个 id, units=id 数组。
    // 不再使用当前 GUI 选择, A/M/H/P 等都是单位级命令而非全局命令。
    if (action.isMember("units") && action["units"].isArray()) {
        const Json::Value& ids = action["units"];
        if (ids.empty())
            errors.append("units is empty");
        for (Json::ArrayIndex i = 0; i < ids.size(); ++i)
            one(ids[i].asInt());
    } else if (action.isMember("unit")) {
        one(action["unit"].asInt());
    } else {
        errors.append("unit command needs unit or units");
    }
}

void WarEnvServer::applyAction(const Json::Value& action, Json::Value& errors)
{
    if (!m_scene || !action.isObject()) {
        errors.append("invalid action");
        return;
    }
    const std::string type = action.get("type", "").asString();
    const double tile = (double)WarCastleRules::tileSize();
    const auto worldOfCell = [tile](int col, int row) {
        return WarWorldPoint(col * tile, row * tile);
    };
    auto submit = [&](WarCommand& cmd) {
        std::string err;
        if (!m_scene->executeCommand(cmd, &err))
            errors.append(err.empty() ? std::string("command failed") : err);
    };
    auto unitsOf = [&](std::vector<int>& out) {
        forEachUnit(action, errors, [&](WarUnit* u) { out.push_back(u->id); });
        return !out.empty();
    };

    if (type == "recruit") {
        const int kind = action.get("kind", -1).asInt();
        if (kind < 0 || kind >= (int)WarUnitKind::Count)
            errors.append("kind out of range");
        else {
            WarRecruitCommand c;
            c.source = WarCommandSource::Env;
            c.team = WarTeam::Blue;
            c.kind = (WarUnitKind)kind;
            submit(c);
        }
    } else if (type == "move" || type == "attack_move") {
        if (!action.isMember("cell") || !action["cell"].isArray() || action["cell"].size() < 2)
            errors.append(type + " needs cell [col,row]");
        else {
            const int col = action["cell"][0u].asInt();
            const int row = action["cell"][1u].asInt();
            if (!m_scene->walkableAt(col, row))
                errors.append("cell not walkable");
            else {
                std::vector<int> ids;
                if (unitsOf(ids)) {
                    if (type == "move") {
                        WarMoveCommand c;
                        c.source = WarCommandSource::Env;
                        c.units = ids;
                        c.hasPoint = true;
                        c.point = worldOfCell(col, row);
                        submit(c);
                    } else {
                        WarAttackMoveCommand c;
                        c.source = WarCommandSource::Env;
                        c.units = ids;
                        c.hasPoint = true;
                        c.point = worldOfCell(col, row);
                        submit(c);
                    }
                }
            }
        }
    } else if (type == "attack_unit" || type == "follow") {
        const int targetId = action.get("target", -1).asInt();
        const WarUnit* target = m_scene->findUnit(targetId);
        const bool enemy = type == "attack_unit";
        if (!target || target->dead || target->team != (enemy ? WarTeam::Red : WarTeam::Blue))
            errors.append(enemy ? "invalid red target id" : "invalid blue target id");
        else {
            std::vector<int> ids;
            if (unitsOf(ids)) {
                if (enemy) {
                    WarAttackUnitCommand c;
                    c.source = WarCommandSource::Env;
                    c.units = ids;
                    c.targetId = targetId;
                    submit(c);
                } else {
                    WarFollowCommand c;
                    c.source = WarCommandSource::Env;
                    c.targetId = targetId;
                    for (int id : ids) {
                        if (id != targetId)
                            c.units.push_back(id);
                    }
                    if (!c.units.empty())
                        submit(c);
                }
            }
        }
    } else if (type == "gather") {
        if (!action.isMember("cell") || !action["cell"].isArray() || action["cell"].size() < 2)
            errors.append("gather needs cell [col,row]");
        else {
            const int col = action["cell"][0u].asInt();
            const int row = action["cell"][1u].asInt();
            const int mine = m_scene->mineIndexAt(col, row);
            if (mine < 0)
                errors.append("cell is not a mine");
            else {
                std::vector<int> ids;
                if (unitsOf(ids)) {
                    WarGatherCommand c;
                    c.source = WarCommandSource::Env;
                    c.units = ids;
                    c.mine = mine;
                    submit(c);
                }
            }
        }
    } else if (type == "patrol") {
        if (!action.isMember("points") || !action["points"].isArray() || action["points"].empty())
            errors.append("patrol needs points [[col,row],...]");
        else {
            WarPatrolCommand c;
            c.source = WarCommandSource::Env;
            bool ok = true;
            for (unsigned int i = 0; i < action["points"].size(); ++i) {
                const Json::Value& p = action["points"][i];
                if (!p.isArray() || p.size() < 2) {
                    ok = false;
                    break;
                }
                const int col = p[0u].asInt(), row = p[1u].asInt();
                if (!m_scene->walkableAt(col, row)) {
                    ok = false;
                    break;
                }
                c.points.push_back(worldOfCell(col, row));
            }
            if (!ok)
                errors.append("patrol point not walkable");
            else {
                if (c.points.size() == 1)
                    c.points.push_back(c.points.front());
                if (unitsOf(c.units))
                    submit(c);
            }
        }
    } else if (type == "hold") {
        std::vector<int> ids;
        if (unitsOf(ids)) {
            WarHoldCommand c;
            c.source = WarCommandSource::Env;
            c.units = ids;
            submit(c);
        }
    } else if (type == "guard") {
        std::vector<int> ids;
        if (unitsOf(ids)) {
            WarGuardCommand c;
            c.source = WarCommandSource::Env;
            c.units = ids;
            submit(c);
        }
    } else if (type == "attack_castle") {
        // 协议保留旧动作名, 实际下发 AttackMove 到敌城格。
        const int castle = action.get("castle", 1).asInt();
        if (castle != 1 || castle >= (int)m_scene->m_castles.size() ||
            m_scene->m_castles[castle].cells.empty())
            errors.append("castle must be 1 (red)");
        else {
            std::vector<int> ids;
            if (unitsOf(ids)) {
                WarAttackCastleCommand c;
                c.source = WarCommandSource::Env;
                c.units = ids;
                c.castle = castle;
                submit(c);
            }
        }
    } else {
        errors.append("unknown action type: " + type);
    }
}

Json::Value WarEnvServer::handleCommand(const WarEnvEvent& e)
{
    Json::Value ack(Json::objectValue);
    ack["seq"] = e.seq;
    ack["ok"] = true;
    switch (e.kind) {
    case WarEnvEvent::Start:
        ack["cmd"] = "start_ack";
        ack["seed"] = e.seed;
        ack["note"] = "applied at next round_begin";
        break;
    case WarEnvEvent::Reset:
        ack["cmd"] = "reset_ack";
        ack["seed"] = e.seed;
        ack["tick"] = 0;
        ack["elapsed"] = 0.0;
        ack["note"] = "applied at next round_begin";
        break;
    case WarEnvEvent::State:
        return buildState("state", e.seq);
    case WarEnvEvent::Policy: {
        ack["cmd"] = "round_ack";
        Json::Value errors(Json::arrayValue);
        if (e.data.isArray())
            for (Json::ArrayIndex i = 0; i < e.data.size(); ++i)
                applyAction(e.data[i], errors);
        ack["ok"] = errors.empty();
        ack["errors"] = errors;
        Json::Value evSum(Json::objectValue);
        evSum["damage_enemy_castle"] = m_scene->m_envDamageEnemyCastle;
        evSum["damage_own_castle"] = m_scene->m_envDamageOwnCastle;
        evSum["kills"] = m_scene->m_envKills;
        evSum["deaths"] = m_scene->m_envDeaths;
        evSum["mines_gained"] = m_scene->m_envMinesGained;
        evSum["mines_lost"] = m_scene->m_envMinesLost;
        ack["events"] = evSum;
        resetEvents();
        break;
    }
    case WarEnvEvent::End:
        ack["cmd"] = "end_ack";
        break;
    }
    return ack;
}

