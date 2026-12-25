// JZAgentModule 实现 —— 见 JZAgentModule.h。
#include "JZAgentModule.h"

#include "JZTaskService.h"

#include "JZAgentHttpServer.h"  // m_srv->task()/stream(): 跨模块调用

#include "JZAgentAuth.h"          // jzAuthRandomToken(给 inproc cli 摇 token)
#include "JZAgentCliServer.h"     // 在线表 / 任务记录(只读)
#include "JZHttpUtil.h"
#include "JZHubJson.h"            // hubNodesJson
#include "JZInprocCli.h"          // inproc 模式: cli 跑在同进程的独立线程里(源码引用)
#include "JZHttpServer.h"
#include "JZPlatform.h"
#include "JZDateTime.h"
#include "JZDebug.h"
#include "JZMutex.h"

#include <algorithm>
#include <deque>
#include <fstream>
#include <sstream>

#ifndef _WIN32
#include <sys/stat.h>    // chmod: agents.json 里是各台 cli 的接入 token, 只给本用户读
#endif

using namespace std;

static const char *kOriginUser = "user";

static const char *stateString(JZCliAgentState s)
{
    switch (s)
    {
        case JZCliAgent_Running:  return "running";
        case JZCliAgent_Starting: return "starting";
        default:                  return "stopped";
    }
}

static Json::Value agentToJson(JZCliServerAgentInstance *inst)
{
    Json::Value j;
    j["name"] = inst->cfg.name;
    j["enabled"] = inst->cfg.enabled;
    j["args"] = Json::arrayValue;
    for (const auto &a : inst->cfg.args)
        j["args"].append(a);
    j["running"] = (inst->state == JZCliAgent_Running);
    j["state"] = stateString(inst->state);
    j["startTime"] = inst->startTime;
    j["stopTime"] = inst->stopTime;
    {
        JZMutexLocker lock(&inst->mutex);
        j["logLines"] = (int)inst->logs.size();
    }
    return j;
}

// inproc 模式: 从 args 里取配置文件(-c/--config), 相对路径按 dir(或 exeDir)展开。
// 为什么要自己解析: inproc 的 cli 没有独立进程的 cwd(它就跑在 server 进程里),
// 直接拿相对路径会按 server 的 cwd 找, 与 process 模式的语义不一致。
static string resolveAgentConfigPath(const JZCliServerAgentConfig &cfg)
{
    string path;
    for (size_t i = 0; i < cfg.args.size(); i++)
    {
        if ((cfg.args[i] == "-c" || cfg.args[i] == "--config") && i + 1 < cfg.args.size())
        {
            path = cfg.args[i + 1];
            break;
        }
    }
    if (path.empty())
        path = "cli.json";

    const bool isAbs = path[0] == '/' || path[0] == '\\' ||
                       (path.size() > 1 && path[1] == ':');
    if (isAbs)
        return path;
    const string base = cfg.dir.empty() ? JZPlatform::applicationDirPath() : cfg.dir;
    return base + "/" + path;
}

// cli id 会进 json / 日志 / API / 页面: 限死安全字符, 免得一个怪名字把别处搞脏
static bool cliIdOk(const std::string &id)
{
    if (id.empty() || id.size() > 64)
        return false;
    for (size_t i = 0; i < id.size(); ++i)
    {
        const char c = id[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                        || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

// token 由**调用方**给(管理台页面随机生成 / 手工填): server 自己不再摇随机数。
// token 是这台 cli 的身份凭据(hello 里核对), 不要求某种编码;
// 只限"8~256 位可见 ASCII": 能塞进 JSON/配置/日志而不用操心转义与编码。
static bool cliTokenOk(const std::string &token)
{
    if (token.size() < 8 || token.size() > 256)
        return false;
    for (size_t i = 0; i < token.size(); ++i)
    {
        const unsigned char c = (unsigned char)token[i];
        if (c < 0x21 || c > 0x7E)          // 空格/控制字符/中文一律不收
            return false;
    }
    return true;
}

JZAgentModule::JZAgentModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent)
    : JZServerModule(ctx, srv, parent)
{
}

JZAgentModule::~JZAgentModule()
{
    shutdownInstances();
}

// ---------------------------------------------------------------------------
// 本机 inproc agent
// ---------------------------------------------------------------------------
void JZAgentModule::registerAgentInstances()
{
    // 为每个 agent 配置登记实例。真正的 cli 线程由 spawnAgent 在 hub 起来之后再起
    // (cli 一启动就接管控制面, hub 没起会白报一轮连接失败)。
    for (const auto &ac : m_ctx->config.agents)
    {
        auto *inst = new JZCliServerAgentInstance();
        inst->cfg = ac;
        m_agents[ac.name] = inst;
    }
}

void JZAgentModule::startEnabledAgents()
{
    for (const auto &kv : m_agents)
        if (kv.second->cfg.enabled)
            spawnAgent(kv.first);
}

void JZAgentModule::shutdownInstances()
{
    for (auto &kv : m_agents)
    {
        // inproc: 先让线程退出(join 之后才安全 delete, 否则线程还在跑对象就没了)
        if (kv.second->inproc)
        {
            kv.second->inproc->stop();
            delete kv.second->inproc;
            kv.second->inproc = nullptr;
        }
        delete kv.second;
    }
    m_agents.clear();
}

bool JZAgentModule::spawnAgent(const string &name)
{
    auto it = m_agents.find(name);
    if (it == m_agents.end())
        return false;
    JZCliServerAgentInstance *inst = it->second;
    if (inst->state == JZCliAgent_Running || inst->state == JZCliAgent_Starting)
        return false;   // 已在跑

    // 配置文件: args 里的 -c <path>(与独立 exe 同一套); 缺省 = <dir 或 exeDir>/config.json
    const string cfgPath = resolveAgentConfigPath(inst->cfg);

    // 每次启动用新对象: JZThread 跑过一轮就 join 掉了, 复用容易踩状态残留
    if (inst->inproc)
    {
        inst->inproc->stop();
        delete inst->inproc;
        inst->inproc = nullptr;
    }
    inst->inproc = new JZInprocCli();

    inst->state = JZCliAgent_Starting;
    string err;
    // 进程内的 cli 由**本机配置** agents[] 声明 = 视为已注册: 注册表里没有就现补一条
    // (远端 cli 必须人工在管理台注册, 这条只管 server 自己拉起来的)。
    auto tokenFor = [this](const std::string &agentId) -> std::string
    {
        std::string token = cliTokenFor(agentId);
        if (!token.empty())
            return token;
        std::string regErr;
        token = registerCli(agentId, agentId, newCliToken(), regErr);
        if (token.empty())
            jzWarning() << "inproc cli 上线失败(注册表里没有可用 token):" << regErr.c_str();
        else
            jzInfo().noquote().nospace() << "inproc cli 自动注册: " << agentId
                                         << " (配置里 agents[] 声明的本机 cli)";
        return token;
    };
    if (!inst->inproc->startCli(cfgPath, inst->cfg.name,
                                "127.0.0.1", m_ctx->config.hub.port, m_ctx->config.hub.token,
                                tokenFor, inst->cfg.tools, err))
    {
        inst->state = JZCliAgent_Stopped;
        appendLog(inst, "[error] 启动失败: " + err);
        jzWarning() << "agent 启动失败:" << name.c_str() << err.c_str();
        return false;
    }

    // 线程起来 = Running(它自己会去连控制面, 连上后才会出现在 hub 的在线列表里)
    inst->state = JZCliAgent_Running;
    inst->startTime = JZDateTime::currentMSecsSinceEpoch();
    inst->stopTime = 0;
    jzInfo() << "agent 启动:" << name.c_str() << "  cfg=" << cfgPath.c_str();
    return true;
}

bool JZAgentModule::stopAgent(const string &name)
{
    auto it = m_agents.find(name);
    if (it == m_agents.end())
        return false;
    JZCliServerAgentInstance *inst = it->second;
    if (inst->state != JZCliAgent_Running && inst->state != JZCliAgent_Starting)
        return false;

    // 退出 cli 的事件循环并 join: 内部会析构 JZAgentCli, 控制面连接随之断开
    if (inst->inproc)
        inst->inproc->stop();
    {
        JZMutexLocker lock(&inst->mutex);
        inst->state = JZCliAgent_Stopped;
        inst->stopTime = JZDateTime::currentMSecsSinceEpoch();
    }
    jzInfo() << "agent 停止:" << name;
    return true;
}

bool JZAgentModule::restartAgent(const string &name)
{
    auto it = m_agents.find(name);
    if (it == m_agents.end())
        return false;
    JZCliServerAgentInstance *inst = it->second;
    if (inst->state == JZCliAgent_Running || inst->state == JZCliAgent_Starting)
    {
        if (inst->inproc)
            inst->inproc->stop();
    }
    {
        JZMutexLocker lock(&inst->mutex);
        inst->state = JZCliAgent_Stopped;
    }
    return spawnAgent(name);
}

// ---------------------------------------------------------------------------
// 日志收集(读线程调用): 拆行入环形缓冲
// ---------------------------------------------------------------------------
void JZAgentModule::appendLog(JZCliServerAgentInstance *inst, const string &chunk)
{
    // 只用于启停阶段的少量记录(运行日志走 JZLog 的 Agent 模块 -> Agent.log)
    size_t pos = 0;
    while (pos <= chunk.size())
    {
        size_t nl = chunk.find('\n', pos);
        string line = (nl == string::npos) ? chunk.substr(pos) : chunk.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty())
        {
            JZMutexLocker lock(&inst->mutex);
            inst->logs.push_back(line);
            while (inst->logs.size() > inst->logMax)
                inst->logs.pop_front();
        }
        if (nl == string::npos)
            break;
        pos = nl + 1;
    }
}

bool JZAgentModule::agentKnown(const string &id) const
{
    if (id.empty())
        return false;
    if (m_ctx->cliLink->connOf(id) != 0)
        return true;
    if (m_ctx->known.find(id) != m_ctx->known.end())
        return true;
    return m_agents.find(id) != m_agents.end();
}

// ---------------------------------------------------------------------------
// cli 接入注册表: 只有这里登记过的 cli 才被控制面接受(表里没有 = hi 也上不了线)。
//   控制面在**应用层 hello** 里要 token(cliTokenFor), 管理台在**网页上**增删改。
// ---------------------------------------------------------------------------
// 唯一的"server 自己摇 token"的地方: inproc cli(server 自己拉起、没有页面参与)。
std::string JZAgentModule::newCliToken()
{
    return jzAuthRandomToken(32);     // 32 字节随机 -> 64 位 hex
}

string JZAgentModule::cliTokenFor(const std::string &agentId) const
{
    if (agentId.empty())
        return std::string();
    auto it = m_ctx->known.find(agentId);
    if (it == m_ctx->known.end())
        return std::string();     // 没注册: hello 里没有可核对的 token, 上线直接拒
    const JZKnownAgent &a = it->second;
    if (!a.enabled)
        return std::string();     // 已停用: 同上
    return a.token;
}

string JZAgentModule::registerCli(const std::string &agentId, const std::string &name,
                                  const std::string &token, string &error)
{
    error.clear();
    if (agentId.empty())
    {
        error = "cli id 不能为空(就是 cli 配置里的 server.agentId)";
        return std::string();
    }
    if (!cliIdOk(agentId))
    {
        error = "cli id 只能用字母/数字/.-_ 且不超过 64 字符: " + agentId;
        return std::string();
    }
    if (!cliTokenOk(token))
    {
        error = "token 必传, 8~256 位可见 ASCII 字符(不含空格/中文; 管理台页面会随机生成一个)";
        return std::string();
    }

    auto it = m_ctx->known.find(agentId);
    if (it != m_ctx->known.end())
    {
        error = it->second.enabled
            ? "这台 cli 已经注册过(要换 token 用「重置」)"
            : "这台 cli 已注册但被停用(先在「CLI」页启用, 或用「重置」)";
        return std::string();
    }

    JZKnownAgent &a = m_ctx->known[agentId];
    a.agentId = agentId;
    if (!name.empty())
        a.name = name;
    a.token = token;
    a.enabled = true;
    if (a.lastSeen == 0)
        a.lastSeen = JZDateTime::currentMSecsSinceEpoch();
    saveAgentStore();
    jzInfo().noquote().nospace() << "cli 注册: " << agentId
                                 << (a.name.empty() ? "" : (" (" + a.name + ")").c_str());
    return a.token;
}

string JZAgentModule::resetCliToken(const std::string &agentId, const std::string &token,
                                    string &error)
{
    error.clear();
    auto it = m_ctx->known.find(agentId);
    if (it == m_ctx->known.end())
    {
        error = "这台 cli 还没注册: " + agentId;
        return std::string();
    }
    if (!cliTokenOk(token))
    {
        error = "token 必传, 8~256 位可见 ASCII 字符(不含空格/中文; 管理台页面会随机生成一个)";
        return std::string();
    }
    it->second.token = token;
    it->second.enabled = true;
    saveAgentStore();
    // 旧 token 立刻失效: 在线的那条连接拿到的是旧密钥, 直接断掉让它带新 token 重连
    const uint64_t conn = m_ctx->cliLink->connOf(agentId);
    if (conn != 0)
    {
        jzInfo().noquote().nospace() << "cli 重置 token: " << agentId << " 断开旧连接 conn=" << conn;
        m_ctx->cliLink->closeConnection(conn);
    }
    return it->second.token;
}

bool JZAgentModule::setCliEnabled(const std::string &agentId, bool enabled, string &error)
{
    error.clear();
    auto it = m_ctx->known.find(agentId);
    if (it == m_ctx->known.end())
    {
        error = "这台 cli 还没注册: " + agentId;
        return false;
    }
    it->second.enabled = enabled;
    saveAgentStore();
    if (!enabled)
    {
        const uint64_t conn = m_ctx->cliLink->connOf(agentId);
        if (conn != 0)
        {
            jzInfo().noquote().nospace() << "cli 停用: " << agentId << " 断开在线连接 conn=" << conn;
            m_ctx->cliLink->closeConnection(conn);
        }
    }
    return true;
}

bool JZAgentModule::removeCli(const std::string &agentId, string &error)
{
    error.clear();
    auto it = m_ctx->known.find(agentId);
    if (it == m_ctx->known.end())
    {
        error = "没有这条记录: " + agentId;
        return false;
    }
    // 在线就先断开: 断了它重连时 hello 会被拒(注册表里已经没有这条)
    const uint64_t conn = m_ctx->cliLink->connOf(agentId);
    if (conn != 0)
        m_ctx->cliLink->closeConnection(conn);
    m_ctx->known.erase(it);
    saveAgentStore();
    jzInfo().noquote().nospace() << "cli 注销: " << agentId;
    return true;
}

void JZAgentModule::touchKnown(const JZKnownAgent &info)
{
    auto it = m_ctx->known.find(info.agentId);
    if (it == m_ctx->known.end())
    {
        jzWarning().noquote().nospace() << "hello 的 cli 不在注册表里, 不建档案: " << info.agentId;
        return;
    }
    JZKnownAgent &a = it->second;
    if (a.firstSeen == 0)
        a.firstSeen = info.firstSeen ? info.firstSeen : a.lastSeen;
    if (!info.name.empty())
        a.name = info.name;
    if (!info.version.empty())
        a.version = info.version;
    if (!info.rootDir.empty())
        a.rootDir = info.rootDir;
    if (!info.project.empty())
        a.project = info.project;
    if (!info.modelName.empty())
        a.modelName = info.modelName;
    if (!info.modelWindows.empty())
        a.modelWindows = info.modelWindows;
    a.lastSeen = info.lastSeen;
    a.connects = a.connects + 1;
    saveAgentStore();
}

// ---------------------------------------------------------------------------
// cli 注册表: agents.json(整文件重写, 数量很小)
//   一条记录 = 一台**已注册**的 cli: 展示信息(hello 抄回来的) + 节点清单 + 接入凭据。
//   没有"未注册档案"这种状态: 表里没有这台 = 它连不上, 也不会因为连过一次就多出一条。
//   ⚠ token 必须可逆存(控制面要拿它派生密钥), 所以是明文 + 文件 600; API 从不回 token。
// ---------------------------------------------------------------------------
void JZAgentModule::loadAgentStore()
{
    m_ctx->agentFile = m_ctx->dataDir() + "/agents.json";

    ifstream ifs(m_ctx->agentFile, ios::binary);
    if (!ifs)
        return;

    stringstream ss;
    ss << ifs.rdbuf();
    Json::Value root;
    if (!parseJsonText(ss.str(), root) || !root.isArray())
    {
        jzWarning() << "agents.json 解析失败, 先忽略:" << m_ctx->agentFile;
        return;
    }

    for (Json::ArrayIndex i = 0; i < root.size(); ++i)
    {
        const Json::Value &j = root[i];
        JZKnownAgent a;
        a.agentId = j.get("agentId", "").asString();
        if (a.agentId.empty())
            continue;
        // 注册凭据: 没有 token 的记录没有任何意义(连不上、也不该存在), 直接丢掉不载入
        a.token = j.get("token", "").asString();
        if (a.token.empty())
            continue;
        a.enabled = j.get("enabled", false).asBool();
        a.name = j.get("name", "").asString();
        a.version = j.get("version", "").asString();
        a.rootDir = j.get("rootDir", "").asString();
        a.project = j.get("project", "").asString();
        a.modelName = j.get("modelName", "").asString();
        if (j["modelWindows"].isObject())
        {
            const Json::Value &mw = j["modelWindows"];
            for (auto it = mw.begin(); it != mw.end(); ++it)
                a.modelWindows[it.key().asString()] = (*it).asInt();
        }
        a.firstSeen = (long long)j.get("firstSeen", 0).asInt64();
        a.lastSeen = (long long)j.get("lastSeen", 0).asInt64();
        a.connects = j.get("connects", 0).asInt();
        // 远端节点清单(后台「CLI」页维护): 与任务/在线状态无关, 离线也要留着
        if (j["nodes"].isArray())
        {
            for (Json::ArrayIndex n = 0; n < j["nodes"].size(); ++n)
            {
                const Json::Value &jn = j["nodes"][n];
                jz_hub::CliNode node;
                node.name = jn.get("name", "").asString();
                node.host = jn.get("host", "").asString();
                node.port = jn.get("port", 7500).asInt();
                node.token = jn.get("token", "").asString();
                if (!node.name.empty() && !node.host.empty())
                    a.nodes.push_back(node);
            }
        }
        m_ctx->known[a.agentId] = a;
    }
    size_t off = 0;
    for (const auto &kv : m_ctx->known)
        if (!kv.second.enabled)
            ++off;
    jzInfo().noquote().nospace() << "cli 注册表: " << m_ctx->known.size() << " 台已注册"
                                 << (off ? (" (" + to_string(off) + " 台停用)").c_str() : "");
}

void JZAgentModule::saveAgentStore()
{
    if (m_ctx->agentFile.empty())
        return;
    Json::Value arr(Json::arrayValue);
    for (const auto &kv : m_ctx->known)
    {
        const JZKnownAgent &a = kv.second;
        Json::Value j(Json::objectValue);
        j["agentId"] = a.agentId;
        j["name"] = a.name;
        j["version"] = a.version;
        j["rootDir"] = a.rootDir;
        j["project"] = a.project;
        j["modelName"] = a.modelName;
        j["firstSeen"] = (Json::Int64)a.firstSeen;
        j["lastSeen"] = (Json::Int64)a.lastSeen;
        j["connects"] = a.connects;
        // 远端节点清单: 这里是唯一真源(cli 配置里没有), 必须随档案一起落盘
        Json::Value nodes(Json::arrayValue);
        for (const jz_hub::CliNode &n : a.nodes)
        {
            Json::Value jn(Json::objectValue);
            jn["name"] = n.name;
            jn["host"] = n.host;
            jn["port"] = n.port;
            jn["token"] = n.token;
            nodes.append(jn);
        }
        j["nodes"] = nodes;
        // 模型集合: 离线时控制台的模型下拉也要完整(否则只剩默认一个)
        if (!a.modelWindows.empty())
        {
            Json::Value mw(Json::objectValue);
            for (const auto &m : a.modelWindows)
                mw[m.first] = m.second;
            j["modelWindows"] = mw;
        }
        // 接入凭据(明文 token, 见 loadAgentStore 的说明)
        j["token"] = a.token;
        j["enabled"] = a.enabled;
        arr.append(j);
    }
    ofstream ofs(m_ctx->agentFile, ios::binary | ios::trunc);
    if (!ofs)
    {
        jzWarning() << "agent 记录写不进去:" << m_ctx->agentFile;
        return;
    }
    ofs << arr.toStyledString();
    ofs.close();
#ifndef _WIN32
    // 里面是各台 cli 的接入 token(可逆, 控制面要拿它派生密钥): 只给本用户读
    ::chmod(m_ctx->agentFile.c_str(), 0600);
#endif
}

// 列表页要的: 全部见过的 agent, 在线/离线都在里面(在线优先, 其次按最近一次在线排序)
Json::Value JZAgentModule::knownAgentsJson() const
{
    // Json::Value 的迭代器不是随机访问的, 不能直接 std::sort -> 先攒进 vector
    std::vector<Json::Value> items;
    items.reserve(m_ctx->known.size() + 1);

    for (const auto &kv : m_ctx->known)
    {
        const JZKnownAgent &a = kv.second;
        Json::Value j(Json::objectValue);
        j["agentId"] = a.agentId;
        j["name"] = a.name;
        j["version"] = a.version;
        j["rootDir"] = a.rootDir;
        j["project"] = a.project;
        j["modelName"] = a.modelName;
        j["firstSeen"] = (Json::Int64)a.firstSeen;
        j["connects"] = a.connects;
        j["builtin"] = false;
        j["enabled"] = a.enabled;      // 已注册 = 恒真(表里没有它连不上), 只有停用与否

        const uint64_t conn = m_ctx->cliLink->connOf(a.agentId);
        const bool online = (conn != 0);
        j["online"] = online;
        j["lastSeen"] = (Json::Int64)a.lastSeen;
        j["busy"] = false;
        j["taskId"] = "";
        j["round"] = 0;
        j["lastEventType"] = "";
        j["nodes"] = Json::Value(Json::arrayValue);

        if (online)
        {
            const JZCliServerOnlineAgent *o = m_ctx->cliLink->agentOf(conn);
            if (o)
            {
                j["busy"] = o->busy;
                j["taskId"] = o->taskId;
                j["round"] = o->round;
                j["lastSeen"] = (Json::Int64)o->lastSeen;
                j["lastEventType"] = o->lastEventType;
                j["nodes"] = hubNodesJson(o->nodes);
            }
        }
        items.push_back(j);
    }

    std::sort(items.begin(), items.end(), [](const Json::Value &x, const Json::Value &y)
    {
        const bool xo = x.get("online", false).asBool();
        const bool yo = y.get("online", false).asBool();
        if (xo != yo)
            return xo;   // 在线的排前面
        return x.get("lastSeen", (Json::Int64)0).asInt64() > y.get("lastSeen", (Json::Int64)0).asInt64();
    });

    Json::Value arr(Json::arrayValue);
    for (const auto &v : items)
        arr.append(v);
    return arr;
}

// ---------------------------------------------------------------------------
// 路由处理器
// ---------------------------------------------------------------------------
void JZAgentModule::onApiStatus(JZHttpServerClient *client, const JZHttpRequest &req)
{
    Json::Value j;
    j["http"]["bind"] = m_ctx->config.http.bind;
    j["http"]["port"] = m_ctx->config.http.port;
    j["hub"]["bind"] = m_ctx->config.hub.bind;
    j["hub"]["port"] = m_ctx->config.hub.port;
    j["hub"]["listening"] = m_ctx->cliLink->isListening();
    j["uptimeMs"] = (int)(JZDateTime::currentMSecsSinceEpoch() - m_ctx->startTime);
    Json::Value arr = Json::arrayValue;
    for (auto &kv : m_agents)
        arr.append(agentToJson(kv.second));
    j["agents"] = arr;
    // 控制面已上线的 cli(托管模式): 与"本机子进程"是两个来源, 分开列
    j["online"] = m_ctx->cliLink->onlineAgentsJson();
    // 曾经连过的全部(含离线): 列表页要能回答"这台以前在不在"
    j["known"] = knownAgentsJson();
    respondJson(client, req, 200, j);
}

void JZAgentModule::onApiAgents(JZHttpServerClient *client, const JZHttpRequest &req)
{
    Json::Value j;
    Json::Value arr = Json::arrayValue;
    for (auto &kv : m_agents)
        arr.append(agentToJson(kv.second));
    j["agents"] = arr;
    j["online"] = m_ctx->cliLink->onlineAgentsJson();
    respondJson(client, req, 200, j);
}

void JZAgentModule::onApiAgentLogs(JZHttpServerClient *client, const JZHttpRequest &req)
{
    string name = req.queryParam("name");
    auto it = m_agents.find(name);
    if (it == m_agents.end())
    {
        respondJson(client, req, 404, Json::Value("no such agent"));
        return;
    }
    int lines = atoi(req.queryParam("lines").c_str());
    if (lines <= 0) lines = 200;
    if (lines > 5000) lines = 5000;

    string out;
    {
        // 启停阶段的少量记录(启动失败原因等)
        JZMutexLocker lock(&it->second->mutex);
        auto &logs = it->second->logs;
        size_t start = logs.size() > (size_t)lines ? logs.size() - lines : 0;
        for (size_t i = start; i < logs.size(); ++i)
        {
            out += logs[i];
            out += "\n";
        }
    }

    // 运行日志: cli 跑在本进程里, 回合诊断走 JZLog 的 Agent 模块(Agent-<日期>.log)。
    {
        const string logDir = jzLogDirOf(m_ctx->config.logFile,
                                         JZPlatform::applicationDirPath() + "/data/logs");
        const string today = JZDateTime::currentDateTime().toString("yyyyMMdd");
        string text;
        if (!readTextFile(logDir + "/Agent-" + today + ".log", text))
            readTextFile(logDir + "/Agent.log", text);

        if (!text.empty())
        {
            // 只取末尾 lines 行
            std::vector<size_t> starts;
            size_t p = 0;
            while (p < text.size() && starts.size() <= (size_t)lines)
            {
                starts.push_back(p);
                size_t nl = text.find('\n', p);
                if (nl == string::npos)
                    break;
                p = nl + 1;
            }
            size_t from = starts.size() > (size_t)lines ? starts[starts.size() - lines] : 0;
            out += text.substr(from);
            if (!out.empty() && out.back() != '\n')
                out += "\n";
        }
    }
    respondText(client, req, 200, out);   // text/plain 直接给前端展示
}

void JZAgentModule::onApiAgentAction(JZHttpServerClient *client, const JZHttpRequest &req,
                                     const string &action)
{
    if (!requirePost(client, req))
        return;

    string name = req.queryParam("name");
    bool ok = false;
    string msg;
    if (name.empty())
        msg = "缺少 name";
    else if (action == "start")
    {
        ok = spawnAgent(name);
        msg = ok ? "已启动" : "启动失败/已在运行";
    }
    else if (action == "stop")
    {
        ok = stopAgent(name);
        msg = ok ? "已停止" : "未在运行";
    }
    else if (action == "restart")
    {
        ok = restartAgent(name);
        msg = ok ? "已重启" : "重启失败";
    }
    else
        msg = "未知动作: " + action;

    Json::Value j;
    j["ok"] = ok;
    j["msg"] = msg;
    respondJson(client, req, ok ? 200 : 400, j);
}

// 单个 agent 的详情: 内置 agent / 在线 cli / 本机 inproc, 三选一
void JZAgentModule::onApiAgentDetail(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const string id = req.queryParam("id");
    if (id.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 id"));
        return;
    }

    Json::Value out(Json::objectValue);
    Json::Value all = m_ctx->cliLink->onlineAgentsJson();
    for (Json::ArrayIndex i = 0; i < all.size(); ++i)
    {
        if (all[i].get("agentId", "").asString() != id)
            continue;
        out["kind"] = all[i].get("builtin", false).asBool() ? "builtin" : "hub";
        out["info"] = all[i];
        break;
    }

    // 离线但有档案: 仍然给详情(列表页允许点进一台已经掉线的 agent)
    if (!out.isMember("info"))
    {
        auto ki = m_ctx->known.find(id);
        if (ki != m_ctx->known.end())
        {
            const JZKnownAgent &a = ki->second;
            Json::Value j(Json::objectValue);
            j["agentId"] = a.agentId;
            j["name"] = a.name;
            j["version"] = a.version;
            j["rootDir"] = a.rootDir;
            j["modelName"] = a.modelName;
            j["online"] = false;
            j["busy"] = false;
            j["taskId"] = "";
            j["round"] = 0;
            j["lastSeen"] = (Json::Int64)a.lastSeen;
            j["firstSeen"] = (Json::Int64)a.firstSeen;
            j["connects"] = a.connects;
            j["lastEventType"] = "";
            j["nodes"] = Json::Value(Json::arrayValue);
            // 模型集合: 控制台的"切换模型"下拉靠 modelList(没有就退回 modelWindows 的键);
            // 离线时也必须给全, 否则只剩默认那一个。
            if (!a.modelWindows.empty())
            {
                Json::Value mw(Json::objectValue);
                Json::Value list(Json::arrayValue);
                for (const auto &m : a.modelWindows)
                {
                    mw[m.first] = m.second;
                    list.append(m.first);
                }
                j["modelWindows"] = mw;
                j["modelList"] = list;
            }
            out["kind"] = "offline";
            out["info"] = j;
        }
    }

    if (!out.isMember("info"))
    {
        auto it = m_agents.find(id);
        if (it == m_agents.end())
        {
            Json::Value e(Json::objectValue);
            e["error"] = "没有这个 agent: " + id + "(既不在线, 也不是本地子进程)";
            Json::Value ids(Json::arrayValue);
            for (Json::ArrayIndex i = 0; i < all.size(); ++i)
                ids.append(all[i].get("agentId", ""));
            for (const auto &kv : m_agents)
                ids.append(kv.first);
            e["known"] = ids;
            respondJson(client, req, 404, e);
            return;
        }
        JZCliServerAgentInstance *inst = it->second;
        Json::Value j(Json::objectValue);
        j["agentId"] = id;
        j["name"] = id;
        j["kind"] = "inproc";
        j["state"] = (int)inst->state;
        j["startTime"] = (Json::Int64)inst->startTime;
        j["nodes"] = Json::Value(Json::arrayValue);
        out["kind"] = "inproc";
        out["info"] = j;
    }

    out["tasks"] = m_ctx->cliLink->tasksJson(id, "", 20, "", kOriginUser);   // 台账只列人下发的任务
    out["card"] = m_srv->task()->agentCardJson(id);   // A2A: 能力自述, 详情页直接渲染

    // 记住"最后打开的是哪台 agent": 单页壳启动时用它决定 /agent 默认看哪台,
    // 不用等 JS 先拉一遍 projects 再猜(首屏也不会闪一下别的 agent)。
    // 只影响"打开哪页", 不是身份凭据 —— 真正的鉴权在 /api/* 的会话 token。
    JZHttpCookie last("jz_agent", id);
    last.path = "/";
    last.httpOnly = true;
    last.sameSite = "Lax";
    last.secure = isClientHttps(req, m_ctx->config.http.sslEnabled);
    last.maxAge = 30 * 24 * 3600;         // 30 天
    respondJson(client, req, 200, out, &last);
}

// 删除一台 agent 的档案(只删"曾经连过"的记录; 默认保留历史任务)
void JZAgentModule::onApiAgentForget(JZHttpServerClient *client, const JZHttpRequest &req)
{
    // 删除档案(还可能带 withTasks=1 连任务记录一起删): 不可逆, 必须 POST
    if (!requirePost(client, req))
        return;

    string id = req.queryParam("agentId");
    if (id.empty())
        id = req.queryParam("id");
    if (id.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 agentId"));
        return;
    }
    if (m_ctx->cliLink->connOf(id) != 0)
    {
        // 在线就删会导致"列表没了但连接还在", 下一次心跳又冒出来
        Json::Value e(Json::objectValue);
        e["error"] = "这台 agent 还在线, 先停掉它(或等它掉线)再删";
        e["online"] = true;
        respondJson(client, req, 409, e);
        return;
    }

    auto it = m_ctx->known.find(id);
    if (it == m_ctx->known.end())
    {
        Json::Value e(Json::objectValue);
        e["error"] = "列表里没有这台 agent";
        respondJson(client, req, 404, e);
        return;
    }
    m_ctx->known.erase(it);
    saveAgentStore();

    int removedTasks = 0;
    if (req.queryParam("withTasks") == "1")
    {
        // 任务记录的删除/排序/落盘都由 cli 通信类负责
        removedTasks = m_ctx->cliLink->deleteTasksOfAgent(id);
    }

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["agentId"] = id;
    j["removedTasks"] = removedTasks;
    j["note"] = removedTasks ? "已删除 agent 及其任务记录"
                             : "只从列表移除; 任务记录保留(加 withTasks=1 可一并删除)";
    jzInfo().noquote().nospace() << "agent 档案删除: " << id << "  tasks=" << removedTasks;
    respondJson(client, req, 200, j);
}

Json::Value JZAgentModule::projectsJson() const
{
    struct Agg
    {
        std::string rootDir;
        bool online = false;
        std::map<std::string, std::pair<long long, int>> dirs;   // path -> (最近使用, 次数)
    };
    std::map<std::string, Agg> aggs;

    for (const auto &kv : m_ctx->cliLink->onlineByConn())
    {
        const JZCliServerOnlineAgent &a = kv.second;
        Agg &g = aggs[a.agentId];
        g.online = true;
        g.rootDir = a.rootDir.empty() ? a.project : a.rootDir;
    }
    for (const auto &kv : m_ctx->cliLink->tasks())
    {
        const JZAgentCliServer::TaskRecord &r = kv.second;
        if (r.project.empty())
            continue;
        Agg &g = aggs[r.agentId];
        auto it = g.dirs.find(r.project);
        if (it == g.dirs.end())
            g.dirs[r.project] = std::make_pair(r.startMs, 1);
        else
        {
            it->second.first = std::max(it->second.first, r.startMs);
            ++it->second.second;
        }
    }

    Json::Value arr(Json::arrayValue);
    for (const auto &kv : aggs)
    {
        Json::Value j(Json::objectValue);
        j["agentId"] = kv.first;
        j["online"] = kv.second.online;
        j["rootDir"] = kv.second.rootDir;
        Json::Value ps(Json::arrayValue);
        for (const auto &d : kv.second.dirs)
        {
            Json::Value p(Json::objectValue);
            p["path"] = d.first;
            p["lastMs"] = (Json::Int64)d.second.first;
            p["count"] = d.second.second;
            ps.append(p);
        }
        j["projects"] = ps;
        arr.append(j);
    }
    return arr;
}

void JZAgentModule::onApiProjects(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/projects");
    respondJson(client, req, 200, projectsJson());
}

void JZAgentModule::broadcastProjectsEvent()
{
    Json::Value v(Json::objectValue);
    v["kind"] = "projects";
    v["projects"] = projectsJson();
    m_srv->stream()->broadcastPageEvent("projects", v);
}