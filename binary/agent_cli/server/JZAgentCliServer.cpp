// JZAgentCliServer —— 与远端 agent_cli 通信的控制面(cli 域业务实现)

#include "JZAgentCliServer.h"

#include "JZDateTime.h"          // currentMSecsSinceEpoch
#include "JZDebug.h"
#include "JZDir.h"               // mkpath(data/ctx)
#include "JZJsonStream.h"        // 落盘 JSON 的字段读取统一走它: 类型不符只记错, 不抛异常
#include "JZHubJson.h"           // 结构 -> JSON(只在 HTTP 出口用)
#include "JZPlatform.h"          // getTickCountMs
#include "JZServerContext.h"     // kChatPublicSpaceId
#include "JZStd.h"               // str_toLower / str_trimmed
#include "JZTaskService.h"       // JZChildSpec(setChildSubmitter 的回调参数)
#include "JZNet/JZNetServer.h"

#include <algorithm>
#include <cstdio>        // remove/rename: ctx 整档重写
#include <cstring>       // memcpy/memcmp: ctx 二进制头

#include <fstream>
#include <sstream>

using namespace std;
using namespace jz_hub;          // 控制面载荷 + ctx 结构

// ---- 任务记录本地 helper(与 http 域共用口径, 各自编译单元内 static) ----
static bool parseJsonText(const string &text, Json::Value &out)
{
    Json::Reader reader;
    return reader.parse(text, out) && !out.isNull();
}

// 任务事件里的字段读取走 JZJsonStream: 类型不符只记错, 不抛异常。
static string jsonStringField(const Json::Value &v, const char *name)
{
    JZJsonStream s(&v);
    string out;
    s.readMemberDefault(name, out, string());
    return out;
}

static Json::Int64 jsonIntField(const Json::Value &v, const char *name)
{
    JZJsonStream s(&v);
    Json::Int64 out = 0;
    s.readMemberDefault(name, out, (Json::Int64)0);
    return out;
}

// 把请求里的 images 归一成数组写进 user_msg 事件(会话区据此把 [图N] 渲染回缩略图)。
// 与 submitTask/extractImages 口径一致: 数组或单张字符串都收; 空就不写该字段。
static void setUserMsgImages(Json::Value &um, const Json::Value &images)
{
    if (images.isArray() && images.size() > 0)
        um["images"] = images;
    else if (images.isString() && !images.asString().empty())
    {
        Json::Value arr(Json::arrayValue);
        arr.append(images.asString());
        um["images"] = arr;
    }
}

// skills/tools 在存档里按 JSON 数组文本保真(出参时再 parse 回 Json::Value)
static string jsonArrayText(const Json::Value &v)
{
    return v.isArray() ? Json::FastWriter().write(v) : string("[]");
}

// 名字清单 -> JSON 数组文本(存档格式不变: CtxSystem 里那两个字段仍是数组文本)
static string jsonArrayText(const std::vector<string> &items)
{
    Json::Value arr(Json::arrayValue);
    for (const auto &s : items)
        arr.append(s);
    return Json::FastWriter().write(arr);
}

static Json::Value textToJsonArray(const string &text)
{
    Json::Value parsed;
    if (parseJsonText(text, parsed) && parsed.isArray())
        return parsed;
    return Json::Value(Json::arrayValue);
}

Json::Value taskContextToJson(const TaskContext &ctx)
{
    Json::Value out(Json::objectValue);
    JZJsonStream s(&out);
    s << ctx;
    return out;
}

Json::Value systemPromptToJson(const SystemPrompt &sp)
{
    Json::Value out(Json::objectValue);
    JZJsonStream s(&out);
    s << sp;
    // 存档里 skills/tools 以 JSON 数组文本保真; 出参还原成数组(与旧 API 形状一致)
    out.removeMember("skillsJson");
    out.removeMember("toolsJson");
    out["skills"] = textToJsonArray(sp.skillsJson);
    out["tools"] = textToJsonArray(sp.toolsJson);
    return out;
}

// ---------------------------------------------------------------------------
// A2A v1.0 在管理台侧的落地辅助
//   - 内部状态词(running/success/...)一个不改, 只在输出时映射成 TaskState;
//   - events / artifacts / history 在内存里存的是"一行 JSON 字符串", 落盘时组装成数组;
//   - SSE 用 chunked 分块(与 agent_cli 的 /events 同口径), 浏览器与非浏览器客户端都能逐帧读。
// ---------------------------------------------------------------------------
// 只有一套状态: A2A TaskState。cli 上报的 success/failed/cancelled 只在边界映射一次。
static const char *kStateSubmitted = "TASK_STATE_SUBMITTED";
static const char *kStateWorking = "TASK_STATE_WORKING";
static const char *kStateCompleted = "TASK_STATE_COMPLETED";
static const char *kStateFailed = "TASK_STATE_FAILED";
static const char *kStateCanceled = "TASK_STATE_CANCELED";
static const char *kStateRejected = "TASK_STATE_REJECTED";
static const char *kStateUnknown = "TASK_STATE_UNSPECIFIED";

// 任务来源: 管理台的"任务日志"只列 user, agent 内部派活(内置 agent 的工具)不算一条用户任务。
static const char *kOriginUser = "user";
static const char *kOriginAgent = "agent";

static bool isWorkingState(const string &s)
{
    return s == kStateSubmitted || s == kStateWorking ||
           s == "TASK_STATE_INPUT_REQUIRED" || s == "TASK_STATE_AUTH_REQUIRED";
}

static string stateFromResult(const string &status)
{
    if (status == "success")   return kStateCompleted;
    if (status == "cancelled") return kStateCanceled;
    if (status == "rejected")  return kStateRejected;
    if (status == "failed" || status == "timeout") return kStateFailed;
    return kStateUnknown;      // lost / 未知: 结果不确定, 不能当成 completed
}

// ISO 8601("2026-12-30T14:05:33Z") —— A2A/任务快照给外部看的时间戳。
// 走 JZDateTime 的 UTC 时区档, 不再自己写 gmtime_s/gmtime_r + strftime。
static string isoTime(int64_t ms)
{
    if (ms <= 0)
        return string();
    return JZDateTime::fromMSecsSinceEpoch(ms, JZTimeZone::utc())
               .toString("yyyy-MM-ddTHH:mm:ss") + "Z";
}

// A2A SendMessage 的 Message -> cli /task 需要的纯文本指令(只在这里转换一次)
static string messageText(const Json::Value &body)
{
    const Json::Value &msg = body.get("message", Json::Value::null);
    if (msg.isObject())
    {
        const Json::Value &parts = msg.get("parts", Json::Value::null);
        if (parts.isArray())
        {
            string text;
            for (Json::ArrayIndex i = 0; i < parts.size(); ++i)
            {
                const string one = parts[i].get("text", "").asString();
                if (!text.empty() && !one.empty()) text += "\n";
                text += one;
            }
            return text;
        }
    }
    return string();
}

static string toJsonLine(const Json::Value &v)
{
    string s = Json::FastWriter().write(v);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

static Json::Value jsonStringArray(const vector<string> &items)
{
    Json::Value arr(Json::arrayValue);
    for (const auto &s : items)
    {
        Json::Value v;
        arr.append(parseJsonText(s, v) ? v : Json::Value(s));
    }
    return arr;
}

// 只取 [begin, end) 这一段
static Json::Value jsonStringArrayFrom(const vector<string> &items, size_t begin, size_t end)
{
    Json::Value arr(Json::arrayValue);
    if (end > items.size())
        end = items.size();
    for (size_t i = begin; i < end; ++i)
    {
        Json::Value v;
        arr.append(parseJsonText(items[i], v) ? v : Json::Value(items[i]));
    }
    return arr;
}

// 一页事件的起点: 末端 limit 条, 不再往前对齐到 user_msg。
// 对齐会把分页线切在超长单轮的 tool_call/tool_result 中间(页首出现孤立结果块),
// 现在详情与翻页统一按条数分页: 首屏 200 条, 上拉每次额外 100 条。
static size_t eventPageBegin(const vector<string> &/*items*/, size_t end, size_t limit)
{
    if (end <= limit)
        return 0;
    return end - limit;
}

static vector<string> stringsFromJson(const Json::Value &arr)
{
    vector<string> out;
    if (!arr.isArray())
        return out;
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i)
    {
        const Json::Value &v = arr[i];
        out.push_back(v.isString() ? v.asString() : toJsonLine(v));
    }
    return out;
}

// 计费高峰系数: 周末 1.0, 工作日 9-12 / 14-18 点 2.0, 其余 1.0。
// 走 JZDateTime 取"今天星期几 + 几点"(dayOfWeek 是 Qt 口径 1=周一…7=周日,
// 所以周末 = 6|7), 不再自己 localtime_s/localtime_r。
static double chatPeakFactor()
{
    const JZDateTime now = JZDateTime::currentDateTime();
    const int wday = now.dayOfWeek();                  // 1=周一 … 7=周日
    if (wday == 6 || wday == 7)
        return 1.0;
    const int hour = now.hour();
    const bool peak = (hour >= 9 && hour < 12) || (hour >= 14 && hour < 18);
    return peak ? 2.0 : 1.0;
}

// deepseek 计价(每百万 token 元): 输入未命中 0.50 / 命中 0.01 / 输出 2.00, 再乘高峰系数。
static double chatCostCny(int64_t prompt, int64_t cached, int64_t completion, double factor)
{
    const double kInputUncached = 0.50, kInputCached = 0.01, kOutput = 2.00;
    if (cached > prompt)
        cached = prompt;
    const int64_t uncached = prompt - cached;
    return ((uncached * kInputUncached + cached * kInputCached + completion * kOutput) / 1e6) * factor;
}

// 单任务 token 总量 = 终态 usage 快照 + 历次 context_compress 事件(与脚本 usage_totals 同口径)。
static void chatUsageTotals(const JZAgentTaskRecord &rec, int64_t &prompt, int64_t &cached,
                            int64_t &completion)
{
    prompt = cached = completion = 0;
    if (rec.usage.isObject())
    {
        prompt = (int64_t)rec.usage.get("prompt_tokens", 0).asInt64();
        cached = (int64_t)rec.usage.get("cached_tokens", 0).asInt64();
        completion = (int64_t)rec.usage.get("completion_tokens", 0).asInt64();
    }
    for (size_t i = 0; i < rec.events.size(); ++i)
    {
        Json::Value ev;
        if (!parseJsonText(rec.events[i], ev) || !ev.isObject())
            continue;
        if (ev.get("type", "").asString() != "context_compress")
            continue;
        Json::Value data;
        const Json::Value &raw = ev.get("data", Json::Value::null);
        if (raw.isObject())
            data = raw;
        else if (raw.isString() && !parseJsonText(raw.asString(), data))
            continue;
        if (!data.isObject())
            continue;
        prompt += (int64_t)data.get("prompt_tokens", 0).asInt64();
        cached += (int64_t)data.get("cached_tokens", 0).asInt64();
        completion += (int64_t)data.get("completion_tokens", 0).asInt64();
    }
}

JZAgentCliServer::JZAgentCliServer(JZObject *parent)
    : JZObject(parent),
      sigEvent(this),
      m_fileTrans(this),
      m_taskStore(std::string())
{
    m_taskStore.setPayloadBuilder([this](TaskRecord &r) {
        ensureTaskDetail(r);
        Json::Value j = taskJson(r, -1);
        // events 不落盘: 唯一真源是会话上下文(ctx 存档, 增量写), 读的时候用
        // eventsFromContext() 重建。内存里那份只做 SSE/增量接口的序号载体。
        if (j["metadata"].isObject())
        {
            j["metadata"].removeMember("events");
            j["metadata"].removeMember("eventsTotal");
            j["metadata"].removeMember("eventsOffset");
        }
        return Json::FastWriter().write(j);
    });
}

JZAgentCliServer::~JZAgentCliServer()
{
    stopHub();
}

bool JZAgentCliServer::startHub(const std::string &bind, int port, const std::string &token,
                                std::string &error)
{
    JZAgentHubPacketInit();

    m_hub = new JZNetServer(this);
    // 传输层只有这一份口令(与所有 cli 的 server.hubToken 一致), 只用来派生 ChaCha20 密钥;
    // "谁能上线"在应用层 hello 里按注册表核对(见 handlePacket 的 HubPack_hello 分支)。
    m_hub->setToken(token);

    // 文件同步与任务控制面共用同一条 TCP: server 侧 FileTrans 代表群空间端点(kSpaceEndpointId)。
    m_fileTrans.setId(JZNetFileTrans::kSpaceEndpointId, m_hub);

    connect(&m_hub->sigAccept, this, [](uint64_t conn)
    {
        jzInfo().noquote().nospace() << "控制面: 新连接 " << conn << " (等 hello)";
    });
    connect(&m_hub->sigPacketReceive, this, [this](uint64_t conn, JZNetPackPtr pack)
    {
        handlePacket(conn, pack);   // cli 域业务(收包分发)在本类内部
    });
    connect(&m_hub->sigDisconnected, this, [this](uint64_t conn)
    {
        handleDisconnected(conn);
    });

    if (!m_hub->listen(bind, port))
    {
        error = "控制面监听失败: " + bind + ":" + std::to_string(port)
                + " (端口被占用, 或 bind 地址不属于本机网卡)";
        jzWarning() << error.c_str();
        return false;
    }
    jzInfo() << "控制面已启动(JZNet):" << bind << ":" << port
             << (token.empty() ? "  hub.token=(无: 明文传输)" : "  hub.token=(已启用)")
             << "  接入凭据=每台 cli 独立 token(hello 校验, 管理台注册)";
    return true;
}

void JZAgentCliServer::stopHub()
{
    // 清掉所有在途文件同步任务(发失败信号), 再关 hub
    for (const auto &kv : m_onlineByConn)
        m_fileTrans.closeConn(kv.first);
    if (m_hub)
        m_hub->deleteLater();
    m_hub = nullptr;
}

bool JZAgentCliServer::isListening() const
{
    return m_hub && m_hub->isListening();
}

bool JZAgentCliServer::sendPack(uint64_t conn, const JZNetPack *pack)
{
    if (!m_hub)
        return false;
    if (!hubPackSendable(pack))
    {
        jzWarning() << "控制面包超过单包上限, 断开连接(conn=" << conn
                    << ", type=" << pack->packetType() << ")";
        m_hub->closeClient(conn);
        return false;
    }
    m_hub->sendPacket(conn, pack);
    return true;
}

void JZAgentCliServer::closeConnection(uint64_t conn)
{
    if (m_hub)
        m_hub->closeClient(conn);
}

// 子任务创建(见 JZAgentCliServer.h 的 setChildSubmitter): cli 域只转交, 怎么建在 http 域。
int JZAgentCliServer::submitChild(const JZChildSpec &spec, const Json::Value &extraBody,
                                  Json::Value &ack, string &error) const
{
    if (!m_childSubmitter)
    {
        error = "子任务入口未接线";
        return 400;
    }
    return m_childSubmitter(spec, extraBody, ack, error);
}

void JZAgentCliServer::pushNodeConfig(const std::string &agentId)
{
    if (!m_hub || !m_nodeConfigProvider || agentId.empty())
        return;
    const uint64_t conn = connOf(agentId);
    if (conn == 0)
        return;   // 离线: 等它下次 hello 时再发(hello 分支里会调一次)

    // 空清单也要发: 语义是"以这份为准"(后台可能刚把节点全删了)
    JZHubPackNodeConfig pack;
    pack.nodes = m_nodeConfigProvider(agentId);
    sendPack(conn, &pack);
}

void JZAgentCliServer::pushLlmConfig(const std::string &agentId)
{
    if (!m_hub || !m_llmConfigProvider || agentId.empty())
        return;
    const uint64_t conn = connOf(agentId);
    if (conn == 0)
        return;   // 离线: 等它下次 hello 时再发(hello 分支里会调一次)

    // 空清单也发: 语义是"以这份为准"; cli 收到空清单会保留它自己的(不会把模型清零)
    JZHubPackLlmConfig pack;
    pack.llm = m_llmConfigProvider();
    sendPack(conn, &pack);
}

void JZAgentCliServer::pushSearchConfig(const std::string &agentId)
{
    if (!m_hub || !m_searchConfigProvider || agentId.empty())
        return;
    const uint64_t conn = connOf(agentId);
    if (conn == 0)
        return;   // 离线: 等它下次 hello 时再发(hello 分支里会调一次)

    // 空清单也发: 语义是"以这份为准"(后台可能把源全删了)
    JZHubPackSearchConfig pack;
    pack.search = m_searchConfigProvider();
    sendPack(conn, &pack);
}

void JZAgentCliServer::pushBotConfig(const std::string &agentId)
{
    if (!m_hub || !m_botConfigProvider || agentId.empty())
        return;
    const uint64_t conn = connOf(agentId);
    if (conn == 0)
        return;   // 离线: 等它下次 hello 时再发(hello 分支里会调一次)

    // 空清单也发: 语义是"以这份为准"(后台可能把所有 bot 都删了, cli 那边只写不删目录)
    JZHubPackBotConfig pack;
    pack.bots = m_botConfigProvider(agentId);
    sendPack(conn, &pack);
}

std::string JZAgentCliServer::botRouteOf(const std::string &botKey) const
{
    if (botKey.empty() || !m_botRouteProvider)
        return std::string();
    return m_botRouteProvider(botKey);
}

void JZAgentCliServer::pushWorkspace(const string &userId, const string &agentId,
                                     const string &rootDir)
{
    // 只记"这个用户此刻在看哪个目录"; 任务级 rootDir 仍随每条任务下发, 互不影响。
    // ⚠ 按 (agentId, userId) 存: 同一台 cli 上多人各看各的, 不能互相覆盖。
    if (userId.empty() || agentId.empty())
        return;
    if (rootDir.empty())
        m_workspaces[agentId].erase(userId);
    else
        m_workspaces[agentId][userId] = rootDir;

    const uint64_t conn = connOf(agentId);
    if (!m_hub || conn == 0)
        return;   // 离线: 等它下次 hello 时把这份重新推过去

    JZHubPackWorkspace pack;
    pack.userId = userId;
    pack.rootDir = rootDir;   // 空 = 该用户没选工作区, cli 撤掉他那份监视
    sendPack(conn, &pack);
}

void JZAgentCliServer::clearWorkspacesOfUser(const string &userId)
{
    // 人已经离线: 不能让 cli 继续替他扫盘。给每台相关且在线的 cli 发一份空 rootDir,
    // 语义 = "这个用户不再看任何工作区", cli 会撤掉他的那份监视。
    if (userId.empty() || m_workspaces.empty())
        return;
    vector<string> affected;
    for (auto it = m_workspaces.begin(); it != m_workspaces.end();)
    {
        const string agentId = it->first;
        if (it->second.erase(userId))
            affected.push_back(agentId);
        if (it->second.empty())
            it = m_workspaces.erase(it);
        else
            ++it;
    }
    if (!m_hub)
        return;
    for (const string &agentId : affected)
    {
        const uint64_t conn = connOf(agentId);
        if (!conn)
            continue;   // cli 离线时它进程里的监视也一起没了, 不用补发
        JZHubPackWorkspace pack;
        pack.userId = userId;
        // rootDir 留空 = 撤销该用户的监视
        sendPack(conn, &pack);
    }
}

// ---- 在线表 ----

void JZAgentCliServer::registerHello(uint64_t conn, const JZHubPackHello &hello, int64_t lastSeen)
{
    JZCliServerOnlineAgent agent;
    agent.conn = conn;
    agent.agentId = hello.agentId;
    agent.name = hello.name;
    agent.version = hello.version;
    agent.rootDir = hello.rootDir;
    agent.project = hello.project;
    agent.modelName = hello.modelName;
    agent.contextWindow = hello.contextWindow;
    agent.modelWindows = hello.modelWindows;
    // 模型清单现在由 server 下发: cli 的 hello 里通常是空的, 用 server 自己的配置补上,
    // 否则管理台"当前模型"一栏会显示空白。
    if (agent.modelName.empty() && m_llmConfigProvider)
    {
        const jz_hub::LlmConfig llm = m_llmConfigProvider();
        if (!llm.models.empty())
        {
            const jz_hub::LlmModel *sel = &llm.models[0];
            for (const auto &m : llm.models)
                if (m.name == llm.selected)
                    sel = &m;
            agent.modelName = sel->name;
            agent.contextWindow = sel->contextWindow;
            agent.modelWindows.clear();
            for (const auto &m : llm.models)
                if (m.contextWindow > 0)
                    agent.modelWindows[m.name] = m.contextWindow;
        }
    }
    agent.nodes = hello.nodes;
    agent.lastSeen = lastSeen;
    m_onlineByConn[conn] = agent;
    m_connByAgent[agent.agentId] = conn;
}

void JZAgentCliServer::updateHeartbeat(uint64_t conn, bool busy, int round,
                                       const std::string &taskId,
                                       const std::vector<jz_hub::NodeInfo> &nodes,
                                       int64_t lastSeen)
{
    auto it = m_onlineByConn.find(conn);
    if (it == m_onlineByConn.end())
        return;
    JZCliServerOnlineAgent &agent = it->second;
    agent.busy = busy;
    agent.round = round;
    agent.taskId = taskId;
    agent.nodes = nodes;
    agent.lastSeen = lastSeen;
}

JZCliServerOnlineAgent *JZAgentCliServer::agentOf(uint64_t conn)
{
    auto it = m_onlineByConn.find(conn);
    return it == m_onlineByConn.end() ? nullptr : &it->second;
}

const JZCliServerOnlineAgent *JZAgentCliServer::agentOf(uint64_t conn) const
{
    auto it = m_onlineByConn.find(conn);
    return it == m_onlineByConn.end() ? nullptr : &it->second;
}

uint64_t JZAgentCliServer::connOf(const std::string &agentId) const
{
    auto it = m_connByAgent.find(agentId);
    return it == m_connByAgent.end() ? 0 : it->second;
}

std::string JZAgentCliServer::eraseConnection(uint64_t conn)
{
    auto it = m_onlineByConn.find(conn);
    if (it == m_onlineByConn.end())
        return std::string();
    const std::string agentId = it->second.agentId;
    m_onlineByConn.erase(it);
    auto ai = m_connByAgent.find(agentId);
    if (ai != m_connByAgent.end() && ai->second == conn)
        m_connByAgent.erase(ai);
    return agentId;
}

void JZAgentCliServer::reapDeadConnections()
{
    const int64_t now = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    std::vector<uint64_t> deadConns;
    for (const auto &kv : m_onlineByConn)
        if (now - kv.second.lastSeen > 20000)
            deadConns.push_back(kv.first);

    for (uint64_t conn : deadConns)
    {
        const std::string agentId = eraseConnection(conn);
        if (!agentId.empty())
            { JZCliEvent e; e.kind = JZCliEvent::KindAgentGone; e.agentId = agentId; e.reason = "心跳超时(>20s)"; sigEvent.emit(e); }   // 业务收尾交给 http
        if (m_hub)
            m_hub->closeClient(conn);   // 顺手把死连接关掉, 免得一直占 fd(已断开时是 no-op)
    }
}

Json::Value JZAgentCliServer::onlineAgentsJson() const
{
    Json::Value arr(Json::arrayValue);
    for (const auto &kv : m_onlineByConn)
    {
        const JZCliServerOnlineAgent &a = kv.second;
        Json::Value j(Json::objectValue);
        j["agentId"] = a.agentId;
        j["name"] = a.name;
        j["version"] = a.version;
        j["rootDir"] = a.rootDir;
        j["project"] = a.project;
        j["modelName"] = a.modelName;
        j["contextWindow"] = a.contextWindow;
        {
            Json::Value mw(Json::objectValue);
            Json::Value list(Json::arrayValue);
            for (const auto &kv : a.modelWindows)
            {
                mw[kv.first] = kv.second;
                list.append(kv.first);
            }
            j["modelWindows"] = mw;
            j["modelList"] = list;
        }
        j["busy"] = a.busy;
        j["round"] = a.round;
        j["taskId"] = a.taskId;
        j["acceptTasks"] = a.acceptTasks;
        j["lastSeen"] = (Json::Int64)a.lastSeen;
        j["lastEventType"] = a.lastEventType;
        j["lastEvent"] = a.lastEventData;   // JSON 字符串(已按包上限裁过)
        j["nodes"] = hubNodesJson(a.nodes);
        arr.append(j);
    }
    return arr;
}

// ---------------------------------------------------------------------------
// 收包统一分发(cli 域业务): 在线表状态就地维护, 事件/终态落任务记录;
// 需要 http 做收尾的部分(SSE 推送/群聊/挂起请求回包)只发信号。
// ---------------------------------------------------------------------------
void JZAgentCliServer::handlePacket(uint64_t conn, JZNetPackPtr pack)
{
    if (!pack || !m_hub)
        return;

    const int type = pack->packetType();
    const int64_t now = (int64_t)JZDateTime::currentMSecsSinceEpoch();

    // 文件同步包(FileTrans 那一族)与任务控制面同一条 TCP: 先分流给 FileTrans。
    // server 侧 net_id = 连接句柄(多 cli 并发靠它区分)。
    if (JZNetFileTrans::isFilePack(type))
    {
        m_fileTrans.recvPack(conn, pack);
        return;
    }

    if (type == HubPack_hello)
    {
        JZHubPackHello *hello = (JZHubPackHello *)pack.get();
        if (hello->agentId.empty())
        {
            JZHubPackHelloAck ack;
            ack.ok = false;
            ack.error = "hello 缺 agentId";
            ack.serverTimeMs = now;
            sendPack(conn, &ack);
            closeConnection(conn);
            return;
        }

        // 接入凭据: 每台 cli 自己的 token 由 hello 上报, 这里按 agentId 查注册表现场核对。
        // 查不到(未注册/已停用/已注销)或对不上 → 不能上线(在线表/任务路由绝不登记它)。
        std::string reject;
        if (!m_cliTokenProvider)
        {
            reject = "控制面没有接入凭据来源(cliTokenProvider 未接线)";
        }
        else
        {
            const std::string expect = m_cliTokenProvider(hello->agentId);
            if (expect.empty())
                reject = "这台 cli 未注册或已停用: 先在管理台「CLI」页注册 " + hello->agentId;
            else if (hello->token != expect)
                reject = "接入 token 不对(管理台「CLI」页重置过?)";
            if (!reject.empty())
                jzWarning().noquote().nospace() << "控制面: 拒绝 " << hello->agentId
                                                << " 上线: " << reject;
        }
        if (!reject.empty())
        {
            JZHubPackHelloAck ack;
            ack.ok = false;
            ack.error = reject;
            ack.serverTimeMs = now;
            sendPack(conn, &ack);
            closeConnection(conn);
            return;
        }

        // 同一个 agentId 又连上来(进程重启/网络切换): 让旧连接让位, 否则管理台会出现两行
        const uint64_t oldConn = connOf(hello->agentId);
        if (oldConn != 0 && oldConn != conn)
        {
            const std::string oldAgentId = eraseConnection(oldConn);
            if (!oldAgentId.empty())
                { JZCliEvent e; e.kind = JZCliEvent::KindAgentGone; e.agentId = oldAgentId; e.reason = "被同 agentId 的新连接替换"; sigEvent.emit(e); }
            closeConnection(oldConn);
        }

        registerHello(conn, *hello, now);
        JZCliServerOnlineAgent *agent = agentOf(conn);
        if (!agent)
            return;

        // 路由登记: 这台 cli(及其名下各 node)都经这条 hub 连接可达。
        const int64_t cliEndpointId = m_endpointIdProvider ? m_endpointIdProvider(hello->agentId) : 0;
        if (cliEndpointId > 0)
        {
            m_fileTrans.addRoute(cliEndpointId, m_hub, conn);
            for (const jz_hub::NodeInfo &n : agent->nodes)
                if (n.id > 0)
                    m_fileTrans.addRoute(n.id, m_hub, conn);
        }

        JZHubPackHelloAck ack;
        ack.ok = true;
        ack.acceptTasks = true;
        ack.serverTimeMs = now;
        ack.endpointId = cliEndpointId;
        sendPack(conn, &ack);

        // 模型清单 / 节点清单 / bot 包都先于任何任务下发: cli 建好连接后才有模型可跑,
        // 任务里才会有 remote_ssh, bot 目录也才会是"已部署"的那份
        pushLlmConfig(agent->agentId);
        pushSearchConfig(agent->agentId);
        pushNodeConfig(agent->agentId);
        pushBotConfig(agent->agentId);
        // 控制台工作区(若有): 重连后把每个用户那份都重新推给 cli 挂上文件监视
        {
            auto it = m_workspaces.find(agent->agentId);
            if (it != m_workspaces.end())
                for (const auto &user : it->second)
                    pushWorkspace(user.first, agent->agentId, user.second);
        }

        jzInfo().noquote().nospace() << "cli 上线: " << agent->agentId << " (" << agent->name
                                     << " v" << agent->version << ")  conn=" << conn;
        { JZCliEvent e; e.kind = JZCliEvent::KindHello; e.conn = conn; e.pack = pack; sigEvent.emit(e); }   // http: bot 缓存 / known 档案 / SSE 广播
        return;
    }

    JZCliServerOnlineAgent *agent = agentOf(conn);
    if (!agent)
    {
        jzWarning().noquote().nospace() << "控制面: 未 hello 的包(type=" << type << "), 已丢弃";
        return;
    }
    agent->lastSeen = now;

    if (type == HubPack_heartbeat)
    {
        JZHubPackHeartbeat *hb = (JZHubPackHeartbeat *)pack.get();
        updateHeartbeat(conn, hb->busy, hb->round, hb->taskId, hb->nodes, now);
        return;
    }

    if (type == HubPack_taskEvent)
    {
        JZHubPackTaskEvent *ev = (JZHubPackTaskEvent *)pack.get();
        if (ev->type == "context_history")
        {
            // 模型上下文增量: 只更新 ctx 文件, 不进 Task.events/SSE 过程流。
            // 直接吃结构(不再经 JSON 中转) —— 指纹随结构单独带, 不会像以前那样被 JSON 扁平化丢掉。
            if (ev->data.context_history.isSome())
                applyContextMessage(ev->taskId, ev->data.context_history.value(), ev->data.contextHash);
            return;
        }
        if (ev->type == "system_prompt")
        {
            // 只落任务记录, 不推进度流/群聊 —— 它是排查用的元信息, 不是给用户看的回合。
            Json::Value spJson;
            if (ev->data.system_prompt.isSome())
                spJson = hubJsonOf(ev->data.system_prompt.value());
            recordEvent(ev->taskId, ev->type, spJson);
            // 任务记录会被裁剪/清理, 存档另记一份进 ctx(唯一真源), 事后可回查。
            if (ev->data.system_prompt.isSome())
                applyContextSystemPrompt(ev->taskId, ev->data.system_prompt.value());
            return;
        }
        Json::Value evData = hubJsonOf(ev->data);
        evData.removeMember("contextHash");   // context_history 专用字段, 别的类型不带给网页
        std::string data = toJsonLine(evData);
        agent->lastEventType = ev->type;
        agent->lastEventData = data;
        recordEvent(ev->taskId, ev->type, evData);   // 落任务记录(JSON: HTTP 数据模型)
        { JZCliEvent e; e.kind = JZCliEvent::KindTaskEvent;
          e.taskId = ev->taskId; e.type = ev->type;
          e.data = data; e.evData = evData;
          sigEvent.emit(e); }   // http: SSE 推送 + 群聊
        return;
    }

    if (type == HubPack_taskInputMiss)
    {
        JZHubPackTaskInputMiss *miss = (JZHubPackTaskInputMiss *)pack.get();
        { JZCliEvent e; e.kind = JZCliEvent::KindTaskInputMiss; e.taskId = miss->taskId; e.text = miss->text; sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_contextMiss)
    {
        JZHubPackContextMiss *miss = (JZHubPackContextMiss *)pack.get();
        { JZCliEvent e; e.kind = JZCliEvent::KindContextMiss; e.taskId = miss->taskId; sigEvent.emit(e); }
        return;
    }

    // 工作区文件变动(cli 的尽力而为提示): 不落任务记录, 转给 http 域按 userId 定向推网页
    if (type == HubPack_workspaceFiles)
    {
        JZHubPackWorkspaceFiles *chg = (JZHubPackWorkspaceFiles *)pack.get();
        if (chg->userId.empty() || chg->paths.empty() || chg->paths.size() != chg->kinds.size())
            return;
        Json::Value arr(Json::arrayValue);
        const size_t n = std::min(chg->paths.size(), (size_t)50);   // 一帧最多 50 条
        for (size_t i = 0; i < n; ++i)
        {
            Json::Value one(Json::objectValue);
            one["path"] = chg->paths[i];
            one["kind"] = chg->kinds[i];
            arr.append(one);
        }
        { JZCliEvent e; e.kind = JZCliEvent::KindWorkspaceFiles;
          e.userId = chg->userId; e.agentId = agent->agentId;
          e.rootDir = chg->rootDir; e.changes = arr;
          sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_taskEnd)
    {
        JZHubPackTaskEnd *end = (JZHubPackTaskEnd *)pack.get();
        agent->busy = false;
        agent->taskId.clear();

        Json::Value result = hubJsonOf(end->result);
        recordEnd(end->taskId, result);   // 落记录 + 计费
        { JZCliEvent e; e.kind = JZCliEvent::KindTaskEnd; e.taskId = end->taskId; e.result = result; sigEvent.emit(e); }   // http: SSE 终态 + 群聊回帖 + 挂起请求回包
        return;
    }

    if (type == HubPack_fsRes)
    {
        JZHubPackFsRes *res = (JZHubPackFsRes *)pack.get();
        { JZCliEvent e; e.kind = JZCliEvent::KindFsResult; e.pack = pack; sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_groupInfoReq)
    {
        // 群信息在 http 域(m_chat), cli 域只做转发, 回包也由 http 域组好后 sendPack。
        JZHubPackGroupInfoReq *req = (JZHubPackGroupInfoReq *)pack.get();
        { JZCliEvent e; e.kind = JZCliEvent::KindGroupInfoReq;
          e.conn = conn; e.reqId = req->reqId; e.channelId = req->channelId;
          sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_botCallReq)
    {
        // 派活同样在 http 域(聊天库/任务表), cli 域只转发; 受理回 ack, 结果由 server 唤醒父 bot。
        JZHubPackBotCallReq *req = (JZHubPackBotCallReq *)pack.get();
        { JZCliEvent e; e.kind = JZCliEvent::KindBotCallReq;
          e.conn = conn; e.reqId = req->reqId; e.parentTaskId = req->parentTaskId;
          e.target = req->target; e.text = req->text;
          sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_taskStatusReq)
    {
        // 查当前任务的进度(task_status): 任务记录在 cli 域, 但"子任务摘要/在跑的 run"在 http 域,
        // 所以同样转给 http 域组回包(与 groupInfoReq / botCallReq 同一做法)。
        JZHubPackTaskStatusReq *req = (JZHubPackTaskStatusReq *)pack.get();
        { JZCliEvent e; e.kind = JZCliEvent::KindTaskStatusReq;
          e.conn = conn; e.reqId = req->reqId; e.taskId = req->taskId;
          sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_taskCancelReq)
    {
        // 中止当前这一轮(task_cancel): 找 run + 发包 + 群里留痕都在 http 域, 同样转发。
        JZHubPackTaskCancelReq *req = (JZHubPackTaskCancelReq *)pack.get();
        { JZCliEvent e; e.kind = JZCliEvent::KindTaskCancelReq;
          e.conn = conn; e.reqId = req->reqId; e.taskId = req->taskId;
          e.text = req->text;                 // steer 时插进这一轮的话
          e.type = req->mode;                 // mode 借用 type 字段(与 botCallReq 的用法一致)
          sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_chatHistoryReq)
    {
        // 聊天记录在 http 域的 chat.db, cli 域只转发; 回包同样由 http 域组好。
        JZHubPackChatHistoryReq *req = (JZHubPackChatHistoryReq *)pack.get();
        { JZCliEvent e; e.kind = JZCliEvent::KindChatHistoryReq;
          e.conn = conn; e.reqId = req->reqId; e.channelId = req->channelId;
          e.beforeMs = req->beforeMs; e.limit = req->limit;
          e.keyword = req->keyword; e.excludeBotId = req->excludeBotId;
          sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_knowledgeReq)
    {
        // 知识库在 http 域(data/knowledge.db), cli 域只转发; 回包由 http 域组好后 sendPack。
        // 载荷整个交出去(KindFsResult 同一条做法): 请求字段有六七个, 不必拆成基本类型再拼回去。
        { JZCliEvent e; e.kind = JZCliEvent::KindKnowledgeReq;
          e.conn = conn; e.pack = pack;
          sigEvent.emit(e); }
        return;
    }

    if (type == HubPack_verifyTaskReq)
    {
        // Goal 验证申请独立子任务: 与 bot 互派同一条链路(JZTaskService::submitChild),
        // 只差 origin="verify" + verifyMode="llm" —— 分配 taskId/contextId、建任务记录、
        // 回 ack。之后 goal 的上下文以这个 taskId 上报(独立 ctx, 不污染主任务会话)。
        JZHubPackVerifyTaskReq *req = (JZHubPackVerifyTaskReq *)pack.get();
        JZHubPackVerifyTaskAck ack;
        ack.reqId = req->reqId;
        TaskRecord *parent = findTask(req->parentTaskId);
        if (!parent || parent->agentId != agent->agentId || !isWorkingState(parent->state))
        {
            ack.ok = false;
            ack.error = "父任务不存在或已结束";
            sendPack(conn, &ack);
            return;
        }
        JZChildSpec spec;
        spec.parentTaskId = req->parentTaskId;
        spec.agentId = agent->agentId;
        spec.origin = "verify";
        spec.prompt = req->prompt;
        spec.verifyMode = "llm";   // 前端「验证中」据此识别 Goal 任务
        spec.submitter = parent->submitterId;
        if (!m_childSubmitter)
        {
            ack.ok = false;
            ack.error = "子任务入口未接线";
            sendPack(conn, &ack);
            return;
        }
        Json::Value extra(Json::objectValue);
        extra["modelName"] = parent->modelName;   // 评审用哪个模型: 记在任务记录里
        Json::Value childAck;
        string error;
        const int code = m_childSubmitter(spec, extra, childAck, error);
        const string childTaskId = childAck.get("id", "").asString();
        if (code < 400 && !childTaskId.empty())
        {
            ack.ok = true;
            ack.taskId = childTaskId;
            ack.contextId = childAck.get("contextId", "").asString();
        }
        else if (!error.empty())
            ack.error = error;
        if (!ack.ok && ack.error.empty())
            ack.error = "验证子任务创建失败";
        sendPack(conn, &ack);
        return;
    }
}

void JZAgentCliServer::handleDisconnected(uint64_t conn)
{
    // 连接断开: 该连接在途的文件同步任务全部失败 + 清掉经它可达的路由
    m_fileTrans.closeConn(conn);
    m_fileTrans.removeRoutesOfConn(conn);

    const std::string agentId = eraseConnection(conn);
    if (!agentId.empty())
        { JZCliEvent e; e.kind = JZCliEvent::KindAgentGone; e.agentId = agentId; e.reason = "连接断开"; sigEvent.emit(e); }   // 业务收尾交给 http
}

// ---------------------------------------------------------------------------
// 任务记录(cli 域: server 是任务历史的主人)。落记录后只发信号, SSE/群聊由 http 收尾。
// ---------------------------------------------------------------------------
void JZAgentCliServer::loadTaskStore(const std::string &dataDir)
{
    m_ctxDir = dataDir + "/ctx";
    JZDir dir;
    dir.mkpath(m_ctxDir);

    // 群文件空间根: <dataDir>/spaces。bot 推送的产物按 <channelId>/... 落在这里。
    const std::string spacesDir = dataDir + "/spaces";
    dir.mkpath(spacesDir);
    // 公共空间先建好: 否则 server 刚起来时 file_sync list_dir(remote=".") 会因目录不存在而失败。
    dir.mkpath(spacesDir + "/" + kChatPublicSpaceId);
    m_fileTrans.setRootDir(spacesDir);
    // 群空间就是根沙箱: 显式配策略(读 current rootDir), 不走"没配就回落 rootDir"的兼容路径。
    m_fileTrans.setPathPolicy([this](const string &input, int,
                                     string &resolved, string &error)
    {
        resolved = m_fileTrans.fullPath(input);
        if (resolved.empty())
        {
            error = "路径越出群空间: " + input;
            return false;
        }
        return true;
    });

    m_taskStore.setDataDir(dataDir);   // 配置在 init() 才有, 必须在 open() 前设
    std::string error;
    if (!m_taskStore.open(&error))
    {
        jzWarning() << "任务库打开失败:" << error.c_str();
        return;
    }

    std::vector<TaskRecord> records;
    if (!m_taskStore.load(records, &error))
    {
        jzWarning() << "任务库载入失败:" << error.c_str();
        return;
    }
    for (TaskRecord &r : records)
    {
        if (m_tasks.find(r.taskId) == m_tasks.end())
            m_taskOrder.push_back(r.taskId);
        m_tasks[r.taskId] = r;
    }
    while (m_taskOrder.size() > 500)
    {
        m_tasks.erase(m_taskOrder.front());
        m_taskOrder.erase(m_taskOrder.begin());
    }
    std::set<std::string> liveIds;
    for (const auto &kv : m_tasks)
        liveIds.insert(kv.first);
    m_taskStore.prune(liveIds);
    jzInfo().noquote().nospace() << "任务记录: 载入 " << records.size()
                                 << " 条摘要 (" << m_taskStore.dbFile() << ")";
}

void JZAgentCliServer::ensureTaskDetail(TaskRecord &r) const
{
    m_taskStore.ensureDetail(r);
    // events 不落盘(见构造里的 payloadBuilder): 进程重启后必为空, 一律从会话上下文(ctx)重建。
    if (r.events.empty())
    {
        Json::Value evs = eventsFromContext(r);
        for (const auto &e : evs)
            r.events.push_back(toJsonLine(e));
        r.eventSeq = (int)r.events.size();
        r.detailLoaded = true;
    }
}

// 聊天记录 = 会话上下文(ctx 存档)里属于这条任务的那一段。
// ctx 里每条消息带 taskId(applyContextMessage 盖章), 据此切分; at 是展示用时间戳。
Json::Value JZAgentCliServer::eventsFromContext(const TaskRecord &r) const
{
    Json::Value out(Json::arrayValue);
    if (r.taskId.empty())
        return out;

    TaskContext ctx;
    auto it = m_contextCache.find(r.contextId);
    if (it != m_contextCache.end())
        ctx = it->second;
    else if (!r.contextId.empty())
        ctx = loadContextFile(r.contextId);
    if (ctx.history.empty())
        return out;

    auto pushEvent = [&out](const char *type, Json::Value data, Json::Int64 at, const Json::Value &id)
    {
        Json::Value e(Json::objectValue);
        e["seq"] = (int)out.size() + 1;
        e["at"] = at;
        e["type"] = type;
        e["id"] = id;
        e["data"] = data;
        out.append(e);
    };

    for (const auto &m : ctx.history)
    {
        if (m.taskId != r.taskId)
            continue;   // 别的任务的消息(同一条会话的上一轮)
        if (m.kind == "summary" || m.kind == "hidden" ||
            m.kind == "goal_summary" || m.kind == "goal_reply")
            continue;   // 压缩摘要/内部注入/旧版 goal 上下文不进界面(但仍存档+发模型)
        const Json::Int64 at = m.at, mid = m.id;

        if (m.role == "thinking")
        {
            Json::Value d(Json::objectValue);
            d["text"] = m.content;
            pushEvent("thinking", d, at, mid);
            continue;
        }
        if (m.role == "error")
        {
            Json::Value d(Json::objectValue);
            d["text"] = m.content;
            if (!m.error.empty())
                d["code"] = m.error;
            if (m.error == "cancel")
                d["canceled"] = true;
            pushEvent("error", d, at, mid);
            continue;
        }
        if (m.role == "user")
        {
            Json::Value d(Json::objectValue);
            d["text"] = m.content;
            // ctx 存档里 ContextMessage.images 原样存着 data URL, 重建 user_msg 时带回,
            // 否则进程重启后从 ctx 重建的会话区看不到用户发的图(events 不落盘)。
            if (!m.images.empty())
            {
                Json::Value arr(Json::arrayValue);
                for (const auto &url : m.images)
                    arr.append(url);
                d["images"] = arr;
            }
            pushEvent("user_msg", d, at, mid);
            continue;
        }
        if (m.role == "assistant")
        {
            if (!m.content.empty())
            {
                Json::Value d(Json::objectValue);
                d["text"] = m.content;
                pushEvent("reply", d, at, mid);
            }
            for (const auto &tc : m.tool_calls)
            {
                Json::Value d(Json::objectValue);
                d["id"] = tc.id;
                d["name"] = tc.name;
                d["args"] = tc.args;
                pushEvent("tool_call", d, at, Json::Value(tc.id));
            }
            for (const auto &tr : m.tool_response)
            {
                Json::Value d(Json::objectValue);
                d["id"] = tr.id;
                d["ok"] = tr.ok;
                d["result"] = tr.result;
                pushEvent("tool_result", d, at, Json::Value(tr.id));
            }
            continue;
        }
    }
    return out;
}

// 任务的"最后一句话": role + error 分类。终态靠它定:
// role=error 且 error=="cancel" -> 取消; 其余 error -> 失败。
JZAgentCliServer::LastMessage JZAgentCliServer::lastHistory(const TaskRecord &r) const
{
    LastMessage out;
    TaskContext ctx;
    auto it = m_contextCache.find(r.contextId);
    if (it != m_contextCache.end())
        ctx = it->second;
    else if (!r.contextId.empty())
        ctx = loadContextFile(r.contextId);
    if (ctx.history.empty())
        return out;
    for (int i = (int)ctx.history.size() - 1; i >= 0; --i)
    {
        const ContextMessage &m = ctx.history[i];
        if (m.taskId != r.taskId)
            continue;
        if (m.kind == "summary" || m.kind == "hidden" ||
            m.kind == "goal_summary" || m.kind == "goal_reply")
            continue;
        out.role = m.role;
        out.error = m.error;
        return out;
    }
    return out;
}

void JZAgentCliServer::upsertTaskRecord(TaskRecord &r)
{
    m_taskStore.upsert(r);
}

void JZAgentCliServer::pruneTaskStore()
{
    std::set<std::string> liveIds;
    for (const auto &kv : m_tasks)
        liveIds.insert(kv.first);
    m_taskStore.prune(liveIds);
}

void JZAgentCliServer::saveTaskRecord(TaskRecord &r)
{
    m_taskStore.upsert(r);
}

int JZAgentCliServer::deleteTask(const std::string &taskId)
{
    auto it = m_tasks.find(taskId);
    if (it == m_tasks.end())
        return 0;
    m_tasks.erase(it);
    m_taskOrder.erase(std::remove(m_taskOrder.begin(), m_taskOrder.end(), taskId), m_taskOrder.end());
    pruneTaskStore();   // 追加式文件不重写的话, 重启会把删掉的行"复活"
    return 1;
}

int JZAgentCliServer::countSubmits(const string &userId, const string &origin, int64_t sinceMs) const
{
    return m_taskStore.countSubmits(userId, origin, sinceMs);
}

bool JZAgentCliServer::loadBillingRows(std::vector<TaskRecord> &out) const
{
    return m_taskStore.loadBillingRows(out);
}

int JZAgentCliServer::deleteTasksOfAgent(const std::string &agentId)
{
    int removed = 0;
    for (auto it = m_tasks.begin(); it != m_tasks.end(); )
    {
        if (it->second.agentId != agentId)
        {
            ++it;
            continue;
        }
        const string taskId = it->first;
        m_taskOrder.erase(std::remove(m_taskOrder.begin(), m_taskOrder.end(), taskId), m_taskOrder.end());
        it = m_tasks.erase(it);
        ++removed;
    }
    if (removed > 0)
        pruneTaskStore();
    return removed;
}

// ---- 会话上下文存档: data/ctx/<contextId>.bin, 一个会话一个文件 ----
// 二进制记录流(只追加): [4B magic "JZCT"][u32 version]
//   每条 [u8 type][u32 size][payload = JZDataStream 序列化的结构]
//   type: 1=ContextMessage, 2=ContextUsage, 3=SystemPrompt, 4=contextHash(string),
//         5=contextHashClear(空 payload, 显式清掉指纹)
//   hash 单独一条, 取最后一条覆盖(后写的才是"最后一条消息之后"的指纹); 5 也是覆盖成空。
// 崩在写一半只会毁掉尾记录(size 校验失败跳过), 前面的照样能读。
// v2: ContextMessage 带 images(多模态 data URL)。版本不符按"新会话"处理(不做旧格式兼容)。
namespace
{
const char kCtxMagic[4] = {'J', 'Z', 'C', 'T'};
const uint32_t kCtxVersion = 2;
enum CtxRecordType : uint8_t
{
    CtxMsg = 1,
    CtxUsage = 2,
    CtxSystem = 3,
    CtxHash = 4,
    CtxHashClear = 5,
};

// 一条记录的字节: [u8 type][u32 size][裸 payload]
// payload 是结构序列化后的字节, 不通过 JZByteArray 再包一层(否则双重长度前缀)。
static JZByteArray encodeCtxRecord(uint8_t type, const JZByteArray &payload)
{
    JZByteArray out;
    out.append((const char *)&type, sizeof(type));
    const uint32_t size = (uint32_t)payload.size();
    out.append((const char *)&size, sizeof(size));
    out.append(payload.constData(), payload.size());
    return out;
}

// 确保文件有头; 没有就写一个。返回是否已就绪。
static bool ensureCtxHeader(const string &path)
{
    {
        ifstream chk(path, ios::binary | ios::ate);
        if (chk && chk.tellg() >= (std::streamoff)(sizeof(kCtxMagic) + sizeof(uint32_t)))
            return true;
    }
    ofstream ofs(path, ios::binary | ios::trunc);
    if (!ofs)
        return false;
    ofs.write(kCtxMagic, sizeof(kCtxMagic));
    uint32_t ver = kCtxVersion;
    ofs.write((const char *)&ver, sizeof(ver));
    return ofs.good();
}
} // namespace

string JZAgentCliServer::contextFile(const string &contextId) const
{
    string safe;
    for (char c : contextId)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                        || c == '-' || c == '_' || c == '.';
        safe.push_back(ok ? c : '_');
    }
    if (safe.empty())
        safe = "ctx";
    if (safe != contextId)
        safe += "-" + to_string(std::hash<string>()(contextId));
    return m_ctxDir + "/" + safe + ".bin";
}

// 追加一条二进制记录。只写新字节, 不碰已有内容。
static void appendCtxRecord(const string &path, uint8_t type, const JZByteArray &payload)
{
    if (!ensureCtxHeader(path))
    {
        jzWarning() << "会话上下文建头失败:" << path.c_str();
        return;
    }
    const JZByteArray rec = encodeCtxRecord(type, payload);
    ofstream ofs(path, ios::binary | ios::app);
    if (!ofs)
    {
        jzWarning() << "会话上下文追加失败:" << path.c_str();
        return;
    }
    ofs.write(rec.constData(), rec.size());
    ofs.flush();
    if (!ofs)
        jzWarning() << "会话上下文追加失败(可能只写了半条):" << path.c_str();
}

template <class T>
static void appendCtxStruct(const string &path, uint8_t type, const T &value)
{
    JZByteArray payload;
    {
        JZDataStream s(&payload, JZ::WriteOnly);
        s << value;
    }
    appendCtxRecord(path, type, payload);
}

TaskContext JZAgentCliServer::loadContextFile(const string &contextId) const
{
    TaskContext ctx;
    if (m_ctxDir.empty() || contextId.empty())
        return ctx;
    const string path = contextFile(contextId);
    ifstream ifs(path, ios::binary);
    if (!ifs)
        return ctx;                // 没存过(新会话 / 老记录 / 已清理): 从零开始

    string all((istreambuf_iterator<char>(ifs)), istreambuf_iterator<char>());
    const size_t headerSize = sizeof(kCtxMagic) + sizeof(uint32_t);
    if (all.size() < headerSize || memcmp(all.data(), kCtxMagic, sizeof(kCtxMagic)) != 0)
        return ctx;                // 老格式 / 坏头: 当新会话(不做兼容)
    uint32_t ver = 0;
    memcpy(&ver, all.data() + sizeof(kCtxMagic), sizeof(ver));
    if (ver != kCtxVersion)
        return ctx;                // 旧版存档: 当新会话(不做跨版本兼容)

    int badRecords = 0;
    size_t pos = headerSize;
    while (pos + 5 <= all.size())
    {
        const uint8_t type = (uint8_t)all[pos];
        uint32_t size = 0;
        memcpy(&size, all.data() + pos + 1, sizeof(size));
        pos += 5;
        if (size > all.size() - pos)
        {
            ++badRecords;          // 崩在写一半的尾记录: 后续也没法对齐了
            break;
        }
        JZByteArray payload(all.data() + pos, (int)size);
        pos += size;

        JZDataStream s(&payload);
        if (type == CtxMsg)
        {
            ContextMessage m;
            s >> m;
            if (!s.isError())
                ctx.history.push_back(m);
            else
                ++badRecords;
        }
        else if (type == CtxUsage)
        {
            s >> ctx.usage;
            if (s.isError())
                ++badRecords;
        }
        else if (type == CtxSystem)
        {
            // 系统提示词存档: 只给网页回查(systemPromptRecord 扫文件), 不进 ctx 主体。
        }
        else if (type == CtxHash)
        {
            s >> ctx.contextHash;  // 取最后一条: 后写的才是最新指纹
            if (s.isError())
                ++badRecords;
        }
        else if (type == CtxHashClear)
        {
            ctx.contextHash.clear();  // 显式清空: 同样按"后写覆盖"生效
        }
        else
            ++badRecords;
    }
    if (badRecords > 0)
        jzWarning() << "会话上下文跳过 " << to_string(badRecords).c_str()
                    << " 条无法识别的记录:" << path.c_str();
    return ctx;
}

string JZAgentCliServer::loadContextHash(const string &contextId) const
{
    // 增量提交优化: 只扫记录头找最后一条 CtxHash / CtxHashClear, 不反序列化历史消息。
    if (m_ctxDir.empty() || contextId.empty())
        return string();
    const string path = contextFile(contextId);
    ifstream ifs(path, ios::binary);
    if (!ifs)
        return string();
    char magic[sizeof(kCtxMagic)];
    uint32_t ver = 0;
    ifs.read(magic, sizeof(magic));
    ifs.read((char *)&ver, sizeof(ver));
    if (!ifs || memcmp(magic, kCtxMagic, sizeof(kCtxMagic)) != 0 || ver != kCtxVersion)
        return string();

    string hash;
    uint8_t type = 0;
    uint32_t size = 0;
    while (ifs.read((char *)&type, sizeof(type)) && ifs.read((char *)&size, sizeof(size)))
    {
        if (size > 1024 * 1024)
            break;   // 单条记录异常大: 当作损坏尾记录, 停止扫描
        if (type == CtxHash)
        {
            string payload(size, '\0');
            ifs.read(&payload[0], size);
            if (!ifs)
                break;
            JZByteArray ba(payload.data(), (int)payload.size());
            JZDataStream s(&ba);
            string h;
            s >> h;
            if (!s.isError())
                hash = h;
        }
        else if (type == CtxHashClear)
        {
            hash.clear();
            ifs.seekg(size, ios::cur);
        }
        else
            ifs.seekg(size, ios::cur);
        if (!ifs)
            break;
    }
    return hash;
}

void JZAgentCliServer::applyContextMessage(const string &taskId, const ContextMessage &msg,
                                           const string &ctxHash)
{
    TaskRecord *r = findTask(taskId);
    if (!r || r->contextId.empty() || m_ctxDir.empty())
        return;

    const string &id = r->contextId;
    TaskContext ctx;
    auto it = m_contextCache.find(id);
    if (it != m_contextCache.end())
        ctx = it->second;
    else
        ctx = loadContextFile(id);

    ContextMessage m = msg;
    m.taskId = taskId;
    // 群聊派活: 这条 user 消息对应群里的 seq(创建/续聊时记的游标)。盖上以后才能拿它
    // 和 channel_meta.last_msg_seq 对账, 判断上下文有没有缺条。
    if (m.role == "user" && m.seq == 0 && r->billing.isObject())
        m.seq = jsonIntField(r->billing, "lastMsgSeq");

    ctx.history.push_back(m);
    const string path = contextFile(id);
    appendCtxStruct(path, CtxMsg, m);
    // 上下文指纹是给"下次派活校验"用的元信息: 不进历史, 另落一行 hash。
    if (!ctxHash.empty())
    {
        ctx.contextHash = ctxHash;
        appendCtxStruct(path, CtxHash, ctxHash);
    }
    m_contextCache[id] = ctx;
}

bool JZAgentCliServer::clearContextHash(const string &taskId)
{
    TaskRecord *r = findTask(taskId);
    if (!r || r->contextId.empty())
        return false;

    const string &id = r->contextId;
    // 用显式记录类型清指纹(空 payload), 不滥用空字符串; 仍然是只追加, 不动历史。
    // loadContextFile 按 type 分支清掉 ctx.contextHash; 下一轮 cli 回传新 hash 又写回, 自动恢复。
    appendCtxRecord(contextFile(id), CtxHashClear, JZByteArray());
    auto it = m_contextCache.find(id);
    if (it != m_contextCache.end())
        it->second.contextHash.clear();
    return true;
}

void JZAgentCliServer::applyContextSystemPrompt(const string &taskId, const SystemPromptData &data)
{
    TaskRecord *r = findTask(taskId);
    if (!r || r->contextId.empty() || m_ctxDir.empty())
        return;

    // 一条记录 = 一轮任务的那份提示词。text 是真正发给模型的内容(dumpSystemPrompt),
    // skills/tools 是当时实际加载/注册的表 —— 它们只存在于 cli 进程, 事后就没了。
    // 纯存档: 只往文件尾追加一条, 既不进 m_contextCache, 也不参与下发。
    SystemPrompt sp;
    sp.taskId = taskId;
    sp.at = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    sp.text = data.text;
    sp.skillsJson = jsonArrayText(data.skills);
    sp.toolsJson = jsonArrayText(data.tools);
    appendCtxStruct(contextFile(r->contextId), CtxSystem, sp);
}

// 系统提示词存档只给网页显示/排查用: 现读文件、按 taskId 取最后一条(续聊会追加多条),
// 从不经 ctx 对象, 所以谁也不可能把它拼进下发给 cli 的历史里。
SystemPrompt JZAgentCliServer::systemPromptRecord(const string &contextId, const string &taskId) const
{
    SystemPrompt out;
    if (m_ctxDir.empty() || contextId.empty() || taskId.empty())
        return out;

    ifstream ifs(contextFile(contextId), ios::binary);
    if (!ifs)
        return out;
    string all((istreambuf_iterator<char>(ifs)), istreambuf_iterator<char>());
    const size_t headerSize = sizeof(kCtxMagic) + sizeof(uint32_t);
    if (all.size() < headerSize || memcmp(all.data(), kCtxMagic, sizeof(kCtxMagic)) != 0)
        return out;

    size_t pos = headerSize;
    while (pos + 5 <= all.size())
    {
        const uint8_t type = (uint8_t)all[pos];
        uint32_t size = 0;
        memcpy(&size, all.data() + pos + 1, sizeof(size));
        pos += 5;
        if (size > all.size() - pos)
            break;
        JZByteArray payload(all.data() + pos, (int)size);
        pos += size;
        if (type != CtxSystem)
            continue;
        JZDataStream s(&payload);
        SystemPrompt sp;
        s >> sp;
        if (!s.isError() && sp.taskId == taskId)
            out = sp;              // 续聊会追加多条, 取最后一条
    }
    return out;
}

Json::Value JZAgentCliServer::debugContextJson(const string &contextId, bool brief) const
{
    Json::Value out(Json::objectValue);
    out["contextId"] = contextId;
    out["file"] = contextFile(contextId);
    TaskContext ctx = loadContextFile(contextId);

    Json::Value hist(Json::arrayValue);
    for (const auto &m : ctx.history)
    {
        Json::Value j(Json::objectValue);
        j["taskId"] = m.taskId;
        j["kind"] = m.kind;
        j["role"] = m.role;
        j["at"] = (Json::Int64)m.at;
        j["id"] = (Json::Int64)m.id;
        j["seq"] = (Json::Int64)m.seq;
        string text = m.content;
        if (brief && text.size() > 200)
            text = text.substr(0, 200) + "...";
        j["content"] = text;
        j["contentBytes"] = (int)m.content.size();
        Json::Value calls(Json::arrayValue);
        for (const auto &tc : m.tool_calls)
        {
            Json::Value cj(Json::objectValue);
            cj["name"] = tc.name;
            cj["args"] = brief ? tc.args.substr(0, 200) : tc.args;
            calls.append(cj);
        }
        j["toolCalls"] = calls;
        Json::Value results(Json::arrayValue);
        for (const auto &tr : m.tool_response)
        {
            Json::Value rj(Json::objectValue);
            rj["id"] = tr.id;
            rj["ok"] = tr.ok;
            rj["result"] = brief ? tr.result.substr(0, 200) : tr.result;
            results.append(rj);
        }
        j["toolResults"] = results;
        hist.append(j);
    }
    out["history"] = hist;
    out["contextHash"] = ctx.contextHash;
    JZJsonStream us(&out["usage"]);
    us << ctx.usage;
    return out;
}

void JZAgentCliServer::dropContextIfUnused(const string &contextId)
{
    if (contextId.empty())
        return;
    for (const auto &kv : m_tasks)
        if (kv.second.contextId == contextId)
            return;      // 这条会话还有任务, 上下文留着
    m_contextCache.erase(contextId);
    JZDir().remove(contextFile(contextId));
}

void JZAgentCliServer::recordCreate(const string &taskId, const string &agentId, const Json::Value &body,
                                    const string &origin, const string &parentTaskId)
{
    TaskRecord r;
    r.taskId = taskId;
    r.agentId = agentId;
    r.prompt = messageText(body);
    r.verifyCmd = body.get("verifyCmd", "").asString();
    r.verifyMode = str_toLower(str_trimmed(body.get("verifyMode",
                  body.get("verify_mode", "")).asString()));
    r.origin = origin.empty() ? string(kOriginUser) : origin;
    r.parentTaskId = parentTaskId;
    r.state = kStateSubmitted;
    r.submitterId = body.get("submitter", "").asString();   // 谁发起的(群聊=@bot 的人)
    // 计费元信息: 创建时带上来源上下文(群聊=频道+bot), 任务完成时只补 token/成本。
    {
        Json::Value billing(Json::objectValue);
        billing["channelId"] = body.get("channelId", "").asString();
        billing["botKey"] = body.get("botKey", body.get("bot", "")).asString();
        billing["lastMsgSeq"] = body.get("lastMsgSeq", (Json::Int64)0).asInt64();
        r.billing = billing;
    }
    r.contextId = body.get("contextId", "").asString();
    if (r.contextId.empty())
        r.contextId = "ctx-" + taskId;   // 每条指令默认自成一个上下文; 前端可显式沿用
    r.project = body.get("project", "").asString();
    if (r.project.empty())
        r.project = body.get("rootDir", "").asString();   // 切到哪个目录, 就归哪个 project
    if (r.project.empty())
    {
        const uint64_t conn = connOf(agentId);
        const JZCliServerOnlineAgent *o = conn ? agentOf(conn) : nullptr;
        if (o)
            r.project = o->project;
    }
    // 实际使用的模型(与 cli 侧解析顺序一致): 任务指定的 > bot 固定模型 > server 默认。
    // 记下来是为了控制台/任务记录能显示"这条跑的是哪个模型", 不用再靠 agent 当前默认去猜。
    r.modelName = body.get("modelName", "").asString();
    if (r.modelName.empty() && body.isMember("botConfig") && body["botConfig"].isObject())
        r.modelName = body["botConfig"].get("model", "").asString();
    if (r.modelName.empty() && m_llmConfigProvider)
        r.modelName = m_llmConfigProvider().selected;

    r.startMs = r.statusMs = r.lastUserMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();

    // 请求里的 A2A Message 原样进 Task.history(补上 id / role / contextId)
    Json::Value msg = body.get("message", Json::Value(Json::objectValue));
    if (!msg.isObject())
        msg = Json::Value(Json::objectValue);
    msg["messageId"] = taskId + ":user";
    msg["role"] = "ROLE_USER";
    msg["taskId"] = taskId;
    msg["contextId"] = r.contextId;
    // 多模态附件(音频/视频/图片路径): 挂在 message 上给控制台渲染播放器用。
    // ⚠ 不能塞进 parts: partText(parts) 会把所有 part 的 text 拼成正文, 塞进去就是
    //   把"媒体说明"混进用户的话里(而且 messageText 也会把它当成 prompt 再读一遍)。
    // 只读这份 JSON 的地方(partText/messageText)都不认这个字段, 所以互不干扰。
    if (body["media"].isArray() && body["media"].size())
        msg["media"] = body["media"];
    if (!msg.isMember("parts"))
    {
        Json::Value parts(Json::arrayValue);
        Json::Value part(Json::objectValue);
        part["text"] = r.prompt;
        parts.append(part);
        msg["parts"] = parts;
    }
    r.history.push_back(toJsonLine(msg));
    {
        Json::Value um(Json::objectValue);
        um["text"] = r.prompt;
        // 媒体附件跟着 user_msg 事件走: 控制台会话区是按**事件**渲染的(groupEvents),
        // 光挂在 history 的 message 上, 会话区看不到(它只读 events)。
        if (body["media"].isArray() && body["media"].size())
            um["media"] = body["media"];
        // 多模态图片同理: 正文里的 [图N] 要渲染回缩略图, 会话区就得拿到 data URL。
        // ⚠ 顺序即编号(第 N 张 = [图N]), 前端按 b.images[N-1] 取 —— 不要排序/去重。
        // 单张图片允许直接给字符串(与 submitTask/extractImages 口径一致), 归一成数组。
        setUserMsgImages(um, body["images"]);
        appendTaskEvent(&r, "user_msg", um);
    }
    Json::Value submitted(Json::objectValue);
    submitted["agentId"] = agentId;
    submitted["state"] = kStateSubmitted;
    appendTaskEvent(&r, "submitted", submitted);

    if (m_tasks.find(taskId) == m_tasks.end())
        m_taskOrder.push_back(taskId);
    m_tasks[taskId] = r;
    while (m_taskOrder.size() > 500)
    {
        m_tasks.erase(m_taskOrder.front());
        m_taskOrder.erase(m_taskOrder.begin());
    }
    pruneTaskStore();
    saveTaskRecord(r);
}

// 「接着说」: 往已有任务里追加一轮(同一个 taskId / contextId), 事件与 A2A history 都往后长。
// 群聊回帖由 http 侧处理; 这里只落记录(控制台继续说的那条群消息由 http 在调用前 mirror)。
void JZAgentCliServer::recordContinue(const string &taskId, const Json::Value &body)
{
    TaskRecord *r = findTask(taskId);
    if (!r)
        return;
    ensureTaskDetail(*r);
    flushOpenSegment(r);        // 上一轮最后那段先落, 别和新一轮搅在一起
    const int64_t now = (int64_t)JZDateTime::currentMSecsSinceEpoch();

    r->prompt = messageText(body);            // 侧栏/日志显示最新一句
    if (body.isMember("lastMsgSeq"))
    {
        if (!r->billing.isObject())
            r->billing = Json::Value(Json::objectValue);
        r->billing["lastMsgSeq"] = body["lastMsgSeq"];
    }
    r->verifyCmd = body.get("verifyCmd", r->verifyCmd).asString();
    // Goal 是"单次下发"语义: verifyMode 只属于本轮请求, 续聊不带就清空,
    // 避免取消/中断 Goal 后在原任务继续说话时 meta.verifyMode 残留, 前端仍亮 Goal 提示。
    r->verifyMode = str_toLower(str_trimmed(body.get("verifyMode",
                    body.get("verify_mode", "")).asString()));
    r->state = kStateSubmitted;               // 上一轮已收尾, 重新进入执行态
    r->error.clear();
    r->endMs = 0;
    r->statusMs = now;
    r->lastUserMs = now;                      // 「接着说」也是用户发请求, 刷新列表排序时间

    Json::Value msg = body.get("message", Json::Value(Json::objectValue));
    if (!msg.isObject())
        msg = Json::Value(Json::objectValue);
    msg["messageId"] = taskId + ":user:" + to_string(r->history.size() + 1);
    msg["role"] = "ROLE_USER";
    msg["taskId"] = taskId;
    msg["contextId"] = r->contextId;
    // 与 recordCreate 同一口径: 多模态附件挂 message 上(不进 parts, 免得污染正文)
    if (body["media"].isArray() && body["media"].size())
        msg["media"] = body["media"];
    if (!msg.isMember("parts"))
    {
        Json::Value parts(Json::arrayValue);
        Json::Value part(Json::objectValue);
        part["text"] = r->prompt;
        parts.append(part);
        msg["parts"] = parts;
    }
    r->history.push_back(toJsonLine(msg));

    Json::Value um(Json::objectValue);
    um["text"] = r->prompt;
    // 与 recordCreate 同一口径: 媒体附件跟 user_msg 事件走(控制台会话区读事件)
    if (body["media"].isArray() && body["media"].size())
        um["media"] = body["media"];
    // 多模态图片同理(顺序即 [图N] 的编号, 前端按 b.images[N-1] 取)
    setUserMsgImages(um, body["images"]);
    appendTaskEvent(r, "user_msg", um);

    Json::Value submitted(Json::objectValue);
    submitted["agentId"] = r->agentId;
    submitted["state"] = kStateSubmitted;
    appendTaskEvent(r, "submitted", submitted);
    saveTaskRecord(*r);
}

void JZAgentCliServer::recordEnd(const string &taskId, const Json::Value &result)
{
    TaskRecord *r = findTask(taskId);
    if (!r || !isWorkingState(r->state))
        return;   // timeout/lost 等 server 终态不能被迟到的 taskEnd 覆盖
    ensureTaskDetail(*r);
    flushOpenSegment(r);        // 收尾前把正在攒的 reply/thinking 段落成一条
    const string reply = result.get("agent_reply", "").asString();
    // 终态以会话历史最后一条为准: 结束在 error 上就是失败(分类是 cancel 则取消)
    const LastMessage last = lastHistory(*r);
    if (last.role == "error")
        r->state = (last.error == "cancel") ? kStateCanceled : kStateFailed;
    else
        r->state = stateFromResult(result.get("status", "").asString());
    r->rounds = result.get("verify_rounds", 0).asInt();
    r->error = result.get("error", "").asString();
    r->usage = result.get("usage", Json::Value());
    // context_tokens 是 TaskEndResult 顶层字段(= cli 的 windowTokens(), 最后一轮真正会发给
    // 模型的上下文), 不在 ContextUsage(usage) 内; 并进 usage 供网页上下文圈与群聊上下文页读取。
    if (result.isMember("context_tokens"))
    {
        if (!r->usage.isObject())
            r->usage = Json::Value(Json::objectValue);
        r->usage["context_tokens"] = result["context_tokens"];
    }
    r->usageTurn = taskUsageTurn(*r);
    // 计费: 任务完成算一次 —— token 总量(终态 usage + 历次 context_compress) + 用户请求数 + 成本。
    {
        int64_t p = 0, c = 0, o = 0;
        chatUsageTotals(*r, p, c, o);
        int requests = 0;
        for (size_t i = 0; i < r->events.size(); ++i)
        {
            Json::Value ev;
            if (parseJsonText(r->events[i], ev) && ev.isObject() &&
                ev.get("type", "").asString() == "user_msg")
                ++requests;
        }
        if (requests < 1)
            requests = 1;
        const double factor = chatPeakFactor();
        Json::Value b = r->billing.isObject() ? r->billing : Json::Value(Json::objectValue);
        b["prompt"] = (Json::Int64)p;
        b["cached"] = (Json::Int64)c;
        b["completion"] = (Json::Int64)o;
        b["cost"] = chatCostCny(p, c, o, factor);
        b["factor"] = factor;
        b["requests"] = requests;
        r->billing = b;
    }
    r->endMs = r->statusMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();

    // A2A: 结果放 Artifact, 不要用 Message 传输出
    if (!reply.empty())
    {
        Json::Value a(Json::objectValue);
        a["artifactId"] = "reply";
        a["name"] = "agent 回复";
        Json::Value parts(Json::arrayValue);
        Json::Value part(Json::objectValue);
        part["text"] = reply;
        parts.append(part);
        a["parts"] = parts;
        r->artifacts.push_back(toJsonLine(a));
    }
    const string verifyOut = result.get("last_verify_output", "").asString();
    if (!verifyOut.empty())
    {
        Json::Value a(Json::objectValue);
        a["artifactId"] = "verify";
        a["name"] = "验证输出";
        Json::Value parts(Json::arrayValue);
        Json::Value part(Json::objectValue);
        part["text"] = verifyOut;
        parts.append(part);
        a["parts"] = parts;
        r->artifacts.push_back(toJsonLine(a));
    }

    Json::Value tail(Json::objectValue);
    tail["state"] = r->state;
    tail["error"] = r->error;
    tail["verifyRounds"] = r->rounds;
    tail["artifacts"] = (int)r->artifacts.size();
    appendTaskEvent(r, "task_end", tail);
    saveTaskRecord(*r);
    finishVerifyChild(taskId, r->state);
    // 终态 SSE 推送 / 群聊回帖 / 挂起请求回包由 http 收尾(sigTaskEnd)
}

void JZAgentCliServer::finishVerifyChild(const string &parentTaskId, const string &parentState)
{
    // 主任务终态时, 把它的验证子任务也收尾(否则子任务永远卡在「验证中」)。
    for (const auto &kv : m_tasks)
    {
        const TaskRecord &child = kv.second;
        if (child.origin != "verify" || child.parentTaskId != parentTaskId ||
            !isWorkingState(child.state))
            continue;
        TaskRecord *c = findTask(kv.first);
        if (!c)
            continue;
        c->state = parentState;
        c->endMs = c->statusMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();
        Json::Value tail(Json::objectValue);
        tail["state"] = c->state;
        appendTaskEvent(c, "task_end", tail);
        saveTaskRecord(*c);
        { JZCliEvent e; e.kind = JZCliEvent::KindTaskEvent;
          e.taskId = c->taskId; e.type = "task_end";
          e.data = toJsonLine(tail); e.evData = tail;
          sigEvent.emit(e); }   // SSE 推子任务终态
    }
}

void JZAgentCliServer::recordFail(const string &taskId, const string &state, const string &error)
{
    TaskRecord *r = findTask(taskId);
    if (!r || !isWorkingState(r->state))
        return;
    ensureTaskDetail(*r);
    flushOpenSegment(r);
    r->state = state;
    r->error = error;
    r->endMs = r->statusMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    Json::Value tail(Json::objectValue);
    tail["state"] = state;
    tail["error"] = error;
    appendTaskEvent(r, "task_end", tail);
    saveTaskRecord(*r);
    finishVerifyChild(taskId, state);
    { JZCliEvent e; e.kind = JZCliEvent::KindTaskFailed;
      e.taskId = taskId; e.state = state; e.reason = error;
      sigEvent.emit(e); }   // http: SSE 终态 + 插队补录
}

void JZAgentCliServer::flushOpenSegment(TaskRecord *r)
{
    if (!r || r->openKind.empty())
        return;
    Json::Value e(Json::objectValue);
    e["seq"] = ++r->eventSeq;
    e["at"] = (Json::Int64)(r->openAt ? r->openAt : JZDateTime::currentMSecsSinceEpoch());
    e["type"] = r->openKind;
    Json::Value d(Json::objectValue);
    d["text"] = r->openText;
    e["data"] = d;
    r->events.push_back(toJsonLine(e));
    r->lastEventType = r->openKind;
    r->statusMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    r->openKind.clear();
    r->openText.clear();
    r->openAt = 0;
    r->payloadJson.clear();
}

void JZAgentCliServer::appendTaskEvent(TaskRecord *r, const string &type, const Json::Value &data)
{
    if (!r)
        return;
    ensureTaskDetail(*r);

    // reply/thinking 是逐 token 来的: 攒成一整段再落一条, 否则 events 全是碎片。
    if (type == "reply" || type == "thinking")
    {
        JZJsonStream ds(&data);
        string text;
        ds >> text;                            // 常见形状: data 自身就是字符串
        if (ds.isError())
            text = jsonStringField(data, "text");  // 或 {text:...} 对象
        if (r->openKind == type)
        {
            r->openText += text;
            return;
        }
        flushOpenSegment(r);              // 上一段是另一种类型: 先落
        r->openKind = type;
        r->openText = text;
        r->openAt = JZDateTime::currentMSecsSinceEpoch();
        return;
    }

    flushOpenSegment(r);                  // 别的类型来了, 保证事件顺序
    Json::Value e(Json::objectValue);
    e["seq"] = ++r->eventSeq;
    e["at"] = (Json::Int64)JZDateTime::currentMSecsSinceEpoch();
    e["type"] = type;
    const string eventId = jsonStringField(data, "id");
    if (!eventId.empty())
        e["id"] = eventId;
    e["data"] = data;
    r->events.push_back(toJsonLine(e));
    r->lastEventType = type;
    r->statusMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    // ⚠ payloadJson 是"落盘快照"的缓存; 事件一变就让快照失效, 否则 upsert() 会写旧快照
    r->payloadJson.clear();
}

void JZAgentCliServer::recordEvent(const string &taskId, const string &type, const Json::Value &v)
{
    TaskRecord *r = findTask(taskId);
    if (!r || !isWorkingState(r->state))
        return;
    if (r->state == kStateSubmitted && type != "submitted")
        r->state = kStateWorking;       // 第一个执行事件: submitted -> working

    appendTaskEvent(r, type, v);
    // 每 20 条 + 终态各存一次 SQLite; 中途 crash 只丢尾部过程。
    if (r->eventSeq % 20 == 0)
        saveTaskRecord(*r);
}

JZAgentCliServer::TaskRecord *JZAgentCliServer::findTask(const string &taskId)
{
    auto it = m_tasks.find(taskId);
    return (it == m_tasks.end()) ? nullptr : &it->second;
}

const JZAgentCliServer::TaskRecord *JZAgentCliServer::findTask(const string &taskId) const
{
    auto it = m_tasks.find(taskId);
    return (it == m_tasks.end()) ? nullptr : &it->second;
}

// 本次提交的 token: task_end.usage + 最后一条 user_msg 之后的 context_compress。
Json::Value JZAgentCliServer::taskUsageTurn(const TaskRecord &r) const
{
    if (!r.usage.isObject())
        return Json::Value();

    static const char *kKeys[] = {
        "prompt_tokens", "completion_tokens", "total_tokens", "cached_tokens"
    };
    Json::Value out(Json::objectValue);
    for (const char *k : kKeys)
        out[k] = (Json::Int64)0;

    auto addUsage = [&out](const Json::Value &u)
    {
        if (!u.isObject())
            return;
        for (const char *k : kKeys)
            out[k] = jsonIntField(out, k) + jsonIntField(u, k);
    };

    addUsage(r.usage);

    bool hasUser = false;
    size_t lastUser = 0;
    for (size_t i = 0; i < r.events.size(); ++i)
    {
        Json::Value e;
        if (!parseJsonText(r.events[i], e) || !e.isObject())
            continue;
        if (jsonStringField(e, "type") == "user_msg")
        {
            hasUser = true;
            lastUser = i;
        }
    }

    const size_t begin = hasUser ? lastUser + 1 : 0;
    for (size_t i = begin; i < r.events.size(); ++i)
    {
        Json::Value e;
        if (!parseJsonText(r.events[i], e) || !e.isObject())
            continue;
        if (jsonStringField(e, "type") != "context_compress")
            continue;
        Json::Value d = e["data"];
        JZJsonStream ds(&d);
        string raw;
        ds >> raw;
        if (!ds.isError())
        {
            Json::Value parsed;
            if (parseJsonText(raw, parsed))
                d = parsed;
        }
        addUsage(d);
    }
    // context_tokens 是快照(最后一轮真实上下文), 不做累加, 直接透传给网页的 usage_turn。
    if (r.usage.isObject() && r.usage.isMember("context_tokens"))
        out["context_tokens"] = r.usage["context_tokens"];
    return out;
}

// 对外只有这一种形状: A2A v1.0 Task。管理所需的额外信息一律放 metadata。
// 侧栏标题要会话里第一条用户指令: metadata.prompt 在「接着说」后会被覆成最后一句。
// history 每行是一条 JSON 消息(role/parts), 取第一条 user 的文本。
static string firstUserPrompt(const vector<string> &history)
{
    for (const string &line : history)
    {
        Json::Value m;
        if (!parseJsonText(line, m) || !m.isObject())
            continue;
        const string role = m.get("role", "").asString();
        if (role != "user" && role != "ROLE_USER")
            continue;
        string text = m.get("content", "").asString();
        if (text.empty())
        {
            const Json::Value parts = m.get("parts", Json::Value(Json::arrayValue));
            if (parts.isArray())
            {
                for (const auto &p : parts)
                {
                    if (p.isObject() && p.isMember("text"))
                    {
                        text = p["text"].asString();
                        break;
                    }
                }
            }
        }
        if (!text.empty())
            return text;
    }
    return string();
}

Json::Value JZAgentCliServer::taskJson(const TaskRecord &r, int evLimit, bool summaryOnly) const
{
    TaskRecord &mut = const_cast<TaskRecord &>(r);
    if (summaryOnly)
        m_taskStore.ensureDetail(mut);   // 只解析 payload_json(history/artifacts), 不读 ctx
    else
        ensureTaskDetail(mut);
    Json::Value j(Json::objectValue);
    j["id"] = r.taskId;
    j["contextId"] = r.contextId;

    Json::Value st(Json::objectValue);
    st["state"] = r.state;
    if (!r.error.empty())
    {
        Json::Value msg(Json::objectValue);
        msg["messageId"] = r.taskId + ":status";
        msg["role"] = "ROLE_AGENT";
        Json::Value parts(Json::arrayValue);
        Json::Value part(Json::objectValue);
        part["text"] = r.error;
        parts.append(part);
        msg["parts"] = parts;
        st["message"] = msg;
    }
    st["timestamp"] = isoTime(r.statusMs ? r.statusMs : (r.endMs ? r.endMs : r.startMs));
    j["status"] = st;
    if (summaryOnly)
    {
        // 列表是"最近对话列表": 只要状态/时间/标题, 完整产物和对话由详情接口给。
        // 单条 artifacts 可达 5KB+, 78 条就是 260KB —— 不回它们列表才能保持轻量。
        j["artifacts"] = Json::Value(Json::arrayValue);
        j["history"] = Json::Value(Json::arrayValue);
    }
    else
    {
        j["artifacts"] = jsonStringArray(r.artifacts);
        j["history"] = jsonStringArray(r.history);
    }

    Json::Value meta(Json::objectValue);
    meta["agentId"] = r.agentId;
    meta["project"] = r.project;
    meta["prompt"] = r.prompt;
    // 侧栏标题用首句(续说后 prompt 会变最后一句); 列表/详情都给, 前端优先读它。
    meta["firstPrompt"] = firstUserPrompt(r.history);
    meta["verifyCmd"] = r.verifyCmd;
    if (!r.verifyMode.empty())
        meta["verifyMode"] = r.verifyMode;   // "llm" = Goal/LLM 验证任务
    meta["origin"] = r.origin.empty() ? string(kOriginUser) : r.origin;
    meta["parentTaskId"] = r.parentTaskId;
    if (!r.verifyTaskId.empty())
        meta["verifyTaskId"] = r.verifyTaskId;
    if (!r.verifyContextId.empty())
        meta["verifyContextId"] = r.verifyContextId;
    if (!r.modelName.empty())
        meta["modelName"] = r.modelName;   // 实际使用的模型(提交时解析)
    if (!r.accountName.empty())
        meta["account"] = r.accountName;   // 号池借到的号(审计/对账)
    meta["rounds"] = r.rounds;
    meta["round"] = r.round;
    if (r.usage.isObject())
        meta["usage"] = r.usage;
    if (r.usageTurn.isObject())
        meta["usage_turn"] = r.usageTurn;
    meta["lastEventType"] = r.lastEventType;
    if (summaryOnly)
    {
        // 列表不回事件: 避免为每条任务重建整份 ctx。前端标题走 history, 用量走 usage_turn,
        // 过程记录由选中任务时单独拉详情。eventSeq 用存下来的值(不被重建覆盖)。
        meta["events"] = Json::Value(Json::arrayValue);
        meta["eventsTotal"] = 0;
        meta["eventsOffset"] = 0;
    }
    else
    {
        const size_t evTotal = r.events.size();
        const size_t evBegin = evLimit > 0 ? eventPageBegin(r.events, evTotal, (size_t)evLimit) : 0;
        meta["events"] = jsonStringArrayFrom(r.events, evBegin, evTotal);
        meta["eventsTotal"] = (int)evTotal;
        meta["eventsOffset"] = (int)evBegin;
    }
    if (!summaryOnly && !r.openKind.empty() && evLimit > 0)
    {
        Json::Value op(Json::objectValue);
        op["kind"] = r.openKind;
        op["text"] = r.openText;
        op["at"] = (Json::Int64)r.openAt;
        meta["open"] = op;
    }
    meta["eventSeq"] = r.eventSeq;
    meta["startMs"] = (Json::Int64)r.startMs;
    meta["lastUserMs"] = (Json::Int64)(r.lastUserMs ? r.lastUserMs : r.startMs);
    meta["endMs"] = (Json::Int64)r.endMs;
    meta["costMs"] = (Json::Int64)(r.endMs > 0 && r.startMs > 0 ? r.endMs - r.startMs : 0);
    meta["statusMs"] = (Json::Int64)(r.statusMs ? r.statusMs : (r.endMs ? r.endMs : r.startMs));
    j["metadata"] = meta;
    return j;
}

Json::Value JZAgentCliServer::tasksJson(const string &agentId, const string &state, int limit,
                                        const string &contextId, const string &origin,
                                        const string &project) const
{
    Json::Value arr(Json::arrayValue);
    int count = 0;
    for (auto it = m_taskOrder.rbegin(); it != m_taskOrder.rend() && count < limit; ++it)
    {
        auto ti = m_tasks.find(*it);
        if (ti == m_tasks.end())
            continue;
        if (!agentId.empty() && ti->second.agentId != agentId)
            continue;
        if (!state.empty() && ti->second.state != state)
            continue;
        if (!contextId.empty() && ti->second.contextId != contextId)
            continue;
        // 控制台按当前工作区筛: 在服务端就过滤掉, 别把几十条完整记录传过去再被前端丢掉。
        if (!project.empty() && ti->second.project != project)
            continue;
        if (!origin.empty())
        {
            const string &o = ti->second.origin.empty() ? string(kOriginUser) : ti->second.origin;
            // 群聊派活(origin=chat)与 Goal 验证子任务(origin=verify)都是"主任务的执行过程":
            // 控制台按 origin=user 过滤时一并放行, 让验证子任务在侧栏可见、可点进去看 goal 上下文。
            const bool match = (o == origin) ||
                               (origin == kOriginUser && (o == "chat" || o == "verify"));
            if (!match)
                continue;
        }
        TaskRecord &rec = const_cast<TaskRecord &>(ti->second);
        // 列表只回摘要(标题/状态/时间/用量): 仅解析 SQLite payload_json, 不读 ctx
        // 重建事件, 也不回 history/artifacts/events。前端选中任务时按需拉
        // /api/tasks/detail 取事件页(见 webui/app.js::loadChatDetail)。
        m_taskStore.ensureDetail(rec);
        if (rec.history.empty())
            continue;
        arr.append(taskJson(rec, 0, true));
        ++count;
    }
    return arr;
}

