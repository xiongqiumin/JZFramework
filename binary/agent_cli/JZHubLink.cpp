#include "JZHubLink.h"

#include <algorithm>

#include "JZAgentHubPacket.h"
#include "JZDebug.h"
#include "JZNet/JZNetClient.h"
#include "JZNet/JZNetPacket.h"
#include "JZTimer.h"

using namespace std;

// 事件单包上限: 网页 <=128KiB 滚到可见自动回拉, 更大保留点击确认 —— 这里必须
// 高于 128KiB, 否则超过阈值的内容在上行时就只剩预览, 点确认也取不到完整内容。
// 1MiB 仍远低于 JZNetPackManager 默认单包上限(10MB); 超了不硬切 JSON,
// 换成一个说明性的小对象(带原始 bytes + 4KiB preview)。
static const size_t kMaxEventBytes = 1024 * 1024;
static const size_t kPreviewBytes = 4 * 1024;

static string stripNewline(string s)
{
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

// 按 UTF-8 边界往回退, 避免切出半个多字节字符
static string headBytes(const string &s, size_t n)
{
    if (s.size() <= n)
        return s;
    while (n > 0 && (s[n] & 0xC0) == 0x80)
        n--;
    return s.substr(0, n);
}

// 二进制载荷不再 zlib/JSON 序列化; 只在结构化后的文本明显超限时退到 truncated 结构。
// 返回 false 表示需要截断(调用方填 truncated 字段)。
static bool capEventData(const Json::Value &v, size_t maxBytes,
                         jz_hub::TaskEventData &out, string &preview, int64_t &bytes)
{
    hubFromJson(v, out);
    string text = stripNewline(Json::FastWriter().write(v));
    bytes = (int64_t)text.size();
    if (bytes <= (int64_t)maxBytes)
        return true;
    preview = headBytes(text, kPreviewBytes);
    return false;
}

static bool parseJson(const string &text, Json::Value &out)
{
    Json::Reader reader;
    return reader.parse(text, out) && !out.isNull();
}

JZHubLink::JZHubLink(const Config &config, JZObject *parent)
    : JZObject(parent)
    , m_config(config)
    , m_agentId(config.agentId.empty() ? config.name : config.agentId)
    , m_fileTrans(this)
{
}

JZHubLink::~JZHubLink()
{
    if (m_client)
    {
        m_client->disconnectFromHost();
        m_client->deleteLater();
        m_client = nullptr;
    }
}

void JZHubLink::connectToServer()
{
    if (m_client)
        return;

    m_client = new JZNetClient(this);
    if (!m_config.token.empty())
        m_client->setToken(m_config.token);

    // 文件同步与任务控制面共用同一条 TCP: 把 client 交给 FileTrans 发/收文件包。
    m_fileTrans.setClient(m_client);

    connect(&m_client->sigConnected, this, &JZHubLink::onConnected);
    connect(&m_client->sigDisconnected, this, &JZHubLink::onDisconnected);
    connect(&m_client->sigPacketReceive, this, [this](JZNetPackPtr pack) { onPacket(pack); });

    jzInfo().noquote().nospace() << "连接 server(控制面) " << m_config.host << ":" << m_config.port
                                 << "  agentId=" << m_agentId;
    m_client->connectToHost(m_config.host, m_config.port);
}

void JZHubLink::onConnected()
{
    sendHello();

    // 与 JZNodeLink 同一个理由: JZNet 的 token 只派生密钥, 写错的表现是"包解不开",
    // 不给超时的话现场只会看到"连上了但什么也没发生"。
    JZTimer::singleShot(3000, this, [this]()
    {
        if (m_helloAcked)
            return;
        m_lastError = "server 没有回应 hello(3s): 多半是 token 不匹配或端口不对";
        jzWarning().noquote().nospace() << m_lastError;
        if (m_client)
            m_client->disconnectFromHost();
    });
}

void JZHubLink::onDisconnected()
{
    const bool wasOnline = m_online;
    m_online = false;
    m_helloAcked = false;
    m_acceptTasks = true;
    if (m_heartbeat)
        m_heartbeat->stop();

    if (wasOnline)
        jzWarning().noquote().nospace() << "与 server 的连接断开(任务仍在本地继续跑, 结束后再补发)";

    // 在途的群信息查询不会再有回包: 立刻失败, 否则工具(以及等它的模型)会一直挂着。
    {
        std::map<std::string, GroupInfoHandler> waits;
        waits.swap(m_groupInfoWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, Json::Value(), "与 server 的连接已断开, 群信息查询失败");
        }
    }

    // 派活回包同理: 断线时不能确定是否已受理, 直接报失败让 bot 自己决定重试。
    {
        std::map<std::string, BotCallHandler> waits;
        waits.swap(m_botCallWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, string(), string(), "与 server 的连接已断开, 派活请求失败");
        }
    }

    notifyState();
    scheduleReconnect();
}

bool JZHubLink::sendPack(const JZNetPack *pack)
{
    if (!m_client)
        return false;
    if (!hubPackSendable(pack))
    {
        jzWarning() << "控制面包超过单包上限, 断开连接(type=" << pack->packetType() << ")";
        m_client->disconnectFromHost();
        return false;
    }
    m_client->sendPacket(pack);
    return true;
}

void JZHubLink::onPacket(JZNetPackPtr pack)
{
    if (!pack)
        return;

    const int type = pack->packetType();
    // 文件同步包(FileTrans 那一族)与任务控制面同一条 TCP: 先分流给 FileTrans。
    // client 侧是单连接, net_id 只在 server 侧有意义, 这里传 0。
    if (JZNetFileTrans::isFilePack(type))
    {
        m_fileTrans.recvPack(0, pack);
        return;
    }

    if (type == HubPack_helloAck)
    {
        JZHubPackHelloAck *ack = (JZHubPackHelloAck *)pack.get();
        m_helloAcked = true;
        m_online = ack->ok;
        m_acceptTasks = ack->acceptTasks;
        m_serverTimeMs = ack->serverTimeMs;
        m_lastError = ack->ok ? string() : ack->error;
        m_retryMs = 1000;

        if (ack->ok)
        {
            jzInfo().noquote().nospace() << "server 已接受: agentId=" << m_agentId
                                         << (ack->acceptTasks ? "" : "  (维护模式: 不接任务)");
            if (!m_heartbeat)
            {
                m_heartbeat = new JZTimer(this);
                connect(&m_heartbeat->sigTimeout, this, [this]() { sendHeartbeat(); });
            }
            m_heartbeat->start(5000);
        }
        else
        {
            jzWarning().noquote().nospace() << "server 拒绝上线: " << ack->error;
        }
        notifyState();
        return;
    }

    if (type == HubPack_taskSubmit)
    {
        JZHubPackTaskSubmit *in = (JZHubPackTaskSubmit *)pack.get();
        if (!m_acceptTasks)
        {
            Json::Value r;
            r["status"] = "failed";
            r["error"] = "server 处于维护模式, 不接受任务";
            sendTaskEnd(in->taskId, r);
            return;
        }
        jzInfo().noquote().nospace() << "收到任务: " << in->taskId;
        if (m_onSubmit)
            m_onSubmit(in->taskId, hubToJson(in->body));
        return;
    }

    if (type == HubPack_taskCancel)
    {
        JZHubPackTaskCancel *in = (JZHubPackTaskCancel *)pack.get();
        if (m_onCancel)
            m_onCancel(in->taskId);
        return;
    }

    if (type == HubPack_taskInput)
    {
        JZHubPackTaskInput *in = (JZHubPackTaskInput *)pack.get();
        if (m_onInput)
            m_onInput(in->taskId, in->text);
        return;
    }

    if (type == HubPack_taskInterrupt)
    {
        JZHubPackTaskInterrupt *in = (JZHubPackTaskInterrupt *)pack.get();
        if (m_onInterrupt)
            m_onInterrupt(in->taskId, in->text);
        return;
    }

    if (type == HubPack_reset)
    {
        JZHubPackReset *in = (JZHubPackReset *)pack.get();
        if (m_onReset)
            m_onReset(in->scope);
        return;
    }

    // 管理台的文件树: server 让这台 cli 在它自己的机器上做一次文件操作, 然后回包。
    if (type == HubPack_fsReq)
    {
        JZHubPackFsReq *in = (JZHubPackFsReq *)pack.get();
        if (!m_client)
            return;

        FsResult r;
        if (!m_onFs)
        {
            r.ok = false;
            r.error = "这台 cli 没有启用文件操作";
        }
        else
        {
            // 线上是结构, 本机文件操作接口仍用 JSON/原始字节
            Json::Value bodyJson = hubToJson(in->body);
            const string bodyText = stripNewline(Json::FastWriter().write(bodyJson));
            r = m_onFs(in->op, bodyText);
        }

        JZHubPackFsRes res;
        res.reqId = in->reqId;
        res.ok = r.ok;
        res.error = r.error;
        res.body = JZByteArray(r.body.data(), (int)r.body.size());  // read=原始字节, 其余=JSON 文本
        res.size = r.size;
        res.mtime = r.mtime;
        res.truncated = r.truncated;
        sendPack(&res);
        return;
    }

    // 群信息查询回包(cli -> server 的请求, server 查聊天库后回这里)。
    if (type == HubPack_groupInfoAck)
    {
        JZHubPackGroupInfoAck *ack = (JZHubPackGroupInfoAck *)pack.get();
        auto it = m_groupInfoWaits.find(ack->reqId);
        if (it == m_groupInfoWaits.end())
            return;
        GroupInfoHandler cb = it->second;
        m_groupInfoWaits.erase(it);
        if (!cb)
            return;
        if (!ack->ok)
            cb(false, Json::Value(), ack->error.empty() ? string("群信息查询失败") : ack->error);
        else
            cb(true, hubToJson(ack->info), string());
        return;
    }

    // 派活回包(server 受理后回子任务 taskId)。
    if (type == HubPack_botCallAck)
    {
        JZHubPackBotCallAck *ack = (JZHubPackBotCallAck *)pack.get();
        auto it = m_botCallWaits.find(ack->reqId);
        if (it == m_botCallWaits.end())
            return;
        BotCallHandler cb = it->second;
        m_botCallWaits.erase(it);
        if (!cb)
            return;
        cb(ack->ok, ack->taskId, ack->botName,
           ack->ok ? string() : (ack->error.empty() ? string("派活失败") : ack->error));
        return;
    }
}

bool JZHubLink::requestBotCall(const std::string &parentTaskId, const std::string &target,
                               const std::string &text, BotCallHandler cb)
{
    if (!m_client || !m_online || parentTaskId.empty())
        return false;

    // 派活要验群成员 + 建任务 + 落一条群消息, 比查群信息重, 给 20s。
    static const int kBotCallTimeoutMs = 20000;

    JZHubPackBotCallReq req;
    req.reqId = "bc" + std::to_string(++m_botCallSeq);
    req.parentTaskId = parentTaskId;
    req.target = target;
    req.text = text;
    const string reqId = req.reqId;
    m_botCallWaits[reqId] = std::move(cb);
    if (!sendPack(&req))
    {
        m_botCallWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kBotCallTimeoutMs, this, [this, reqId]()
    {
        auto it = m_botCallWaits.find(reqId);
        if (it == m_botCallWaits.end())
            return;
        BotCallHandler fail = it->second;
        m_botCallWaits.erase(it);
        if (fail)
            fail(false, string(), string(), "派活超时(server 没有回包)");
    });
    return true;
}

bool JZHubLink::requestGroupInfo(const std::string &channelId, GroupInfoHandler cb)
{
    if (!m_client || !m_online || channelId.empty())
        return false;

    // 回包必须有兜底: server 掉线/卡住时, 工具层等不到结果就永远挂着这一格,
    // 整轮任务静默停住(web_search 早期就是这么踩的)。
    static const int kGroupInfoTimeoutMs = 15000;

    JZHubPackGroupInfoReq req;
    req.reqId = "gi" + std::to_string(++m_groupInfoSeq);
    req.channelId = channelId;
    const string reqId = req.reqId;
    m_groupInfoWaits[reqId] = std::move(cb);
    if (!sendPack(&req))
    {
        m_groupInfoWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kGroupInfoTimeoutMs, this, [this, reqId]()
    {
        auto it = m_groupInfoWaits.find(reqId);
        if (it == m_groupInfoWaits.end())
            return;
        GroupInfoHandler fail = it->second;
        m_groupInfoWaits.erase(it);
        if (fail)
            fail(false, Json::Value(), "群信息查询超时(server 没有回包)");
    });
    return true;
}

void JZHubLink::sendHello()
{
    if (!m_client)
        return;

    JZHubPackHello hello;
    hello.agentId = m_agentId;
    hello.name = m_config.name;
    hello.version = m_config.version;
    hello.rootDir = m_config.rootDir;
    hello.project = m_config.project;
    hello.modelName = m_config.modelName;
    hello.contextWindow = m_config.contextWindow;
    hello.modelWindows = m_config.modelWindows;
    hello.nodes = m_nodesProvider ? m_nodesProvider() : vector<jz_hub::NodeInfo>();
    sendPack(&hello);
}

void JZHubLink::sendHeartbeat()
{
    if (!m_client || !m_online)
        return;

    JZHubPackHeartbeat hb;
    hb.busy = m_busy;
    hb.round = m_round;
    hb.taskId = m_taskId;
    hb.nodes = m_nodesProvider ? m_nodesProvider() : vector<jz_hub::NodeInfo>();
    sendPack(&hb);
}

void JZHubLink::scheduleReconnect()
{
    if (m_config.host.empty())
        return;

    const int delayMs = m_retryMs;
    m_retryMs = min(m_retryMs * 2, 30000);

    jzInfo().noquote().nospace() << "server 连接 " << delayMs << "ms 后重试";
    JZTimer::singleShot(delayMs, this, [this]()
    {
        if (m_client)
        {
            m_client->deleteLater();
            m_client = nullptr;
        }
        connectToServer();
    });
}

void JZHubLink::setTaskState(bool busy, int round, const string &taskId)
{
    m_busy = busy;
    m_round = round;
    m_taskId = taskId;
    // 状态变了立刻上报一次, 别等下一个 5s 心跳(管理台看到的忙闲才跟手)
    sendHeartbeat();
}

void JZHubLink::sendTaskEvent(const string &taskId, const string &type, const Json::Value &data)
{
    if (!m_client || !m_online || taskId.empty())
        return;

    JZHubPackTaskEvent ev;
    ev.taskId = taskId;
    ev.type = type;
    // context_history 的 data 本身就是一条 ContextMessage(带 contextHash),
    // 不是 TaskEventData 的扁平字段 —— 必须整体塞进子结构, 否则 server 收包后字段全空。
    if (type == "context_history")
    {
        // cli 上报的 history 没有 taskId/seq(由 server 盖章), JZJsonStream 严格模式
        // 遇到缺字段会报错并跳过后续字段 —— 先补默认值再转结构。
        Json::Value fill(data);
        if (!fill.isObject())
            fill = Json::Value(Json::objectValue);
        const char *defaults[] = {"taskId", "kind", "role", "content", "error"};
        for (const char *k : defaults)
            if (!fill.isMember(k))
                fill[k] = "";
        if (!fill.isMember("at")) fill["at"] = (Json::Int64)0;
        if (!fill.isMember("id")) fill["id"] = (Json::Int64)0;
        if (!fill.isMember("seq")) fill["seq"] = (Json::Int64)0;
        // 原始 tool_calls 是 OpenAI 形状 {id, function:{name,arguments}},
        // 结构里是扁平 {id,name,args} —— 转成结构字段名, 否则 name/args 全丢。
        if (fill["tool_calls"].isArray())
        {
            Json::Value flat(Json::arrayValue);
            for (Json::ArrayIndex i = 0; i < fill["tool_calls"].size(); ++i)
            {
                const Json::Value &tc = fill["tool_calls"][i];
                Json::Value o(Json::objectValue);
                o["id"] = tc.get("id", "");
                if (tc.isMember("name") || tc.isMember("args"))
                {
                    o["name"] = tc.get("name", "");
                    o["args"] = tc.get("args", "");
                }
                else
                {
                    const Json::Value &fn = tc["function"];
                    o["name"] = fn.get("name", "");
                    o["args"] = fn.get("arguments", "");
                }
                flat.append(o);
            }
            fill["tool_calls"] = flat;
        }
        else
            fill["tool_calls"] = Json::Value(Json::arrayValue);
        if (!fill.isMember("tool_response")) fill["tool_response"] = Json::Value(Json::arrayValue);
        // content 可能是多模态数组: 拼 text 段, 图片用占位, 否则 string 字段读不动
        if (fill["content"].isArray())
        {
            string text;
            const Json::Value &parts = fill["content"];
            for (Json::ArrayIndex i = 0; i < parts.size(); ++i)
            {
                const Json::Value &p = parts[i];
                if (!p.isObject())
                    continue;
                const string one = p.get("text", "").asString();
                text += one.empty() ? ((p.get("type", "").asString() == "image_url") ? "[图片]" : string()) : one;
            }
            fill["content"] = text;
        }
        jz_hub::ContextMessage cm;
        hubFromJson(fill, cm);
        ev.data.context_history = JZOptional<jz_hub::ContextMessage>::Some(cm);
        sendPack(&ev);
        return;
    }
    string preview;
    int64_t bytes = 0;
    if (!capEventData(data, kMaxEventBytes, ev.data, preview, bytes))
    {
        jz_hub::EventTruncated tr;
        tr.truncated = true;
        tr.bytes = bytes;
        tr.preview = preview;
        ev.data = jz_hub::TaskEventData();
        ev.data.truncated = JZOptional<jz_hub::EventTruncated>::Some(tr);
    }
    sendPack(&ev);
}

void JZHubLink::sendTaskInputMiss(const string &taskId, const string &text)
{
    if (!m_client || !m_online || taskId.empty())
        return;
    JZHubPackTaskInputMiss miss;
    miss.taskId = taskId;
    miss.text = text;
    sendPack(&miss);
}

void JZHubLink::sendTaskEnd(const string &taskId, const Json::Value &result)
{
    if (!m_client || !m_online)
    {
        jzWarning().noquote().nospace() << "与 server 断开, 任务 " << taskId << " 的回包没能送达";
        return;
    }

    JZHubPackTaskEnd end;
    end.taskId = taskId;
    hubFromJson(result, end.result);
    sendPack(&end);
}

void JZHubLink::notifyState()
{
    if (m_onState)
        m_onState();
}
