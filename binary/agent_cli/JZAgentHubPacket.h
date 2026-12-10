#ifndef JZ_AGENT_HUB_PACKET_H_
#define JZ_AGENT_HUB_PACKET_H_

#include "JZNet/JZNetPacket.h"
#include "jz_hub_protocol_pb.h"   // 控制面载荷结构(JZDataStream 二进制序列化)

// ⚠ 位置: 同 JZAgentNodePacket.h —— 只服务 agent_cli 这一族 exe, 不属于 JZFramework
//   的导出面, 编进静态库 agent_cli_packet; 因此这里的类和函数**不带** JZFRAMEWORK_API。
// ---------------------------------------------------------------------------
// agent_cli <-> agent_cli_server 的控制面协议(cli 是 client, server 是 server)
//
// 设计见 docs/agent-hub-design.md §4:
//   - cli **主动**连 server(出站), 所以内网机器不用 frp / 不用端口映射;
//   - 整条链路上 cli 永远是 client: 控制面连 server, 执行面连 node;
//   - 业务载荷(prompt/验证参数/事件/回包)原样放在 **JSON 字符串**里, 与现有
//     POST /task 的字段完全一致 —— 这样 cli 侧直接复用 submitTask(), server 侧
//     不需要跟着 agent 的字段变化改协议(加字段只改 JSON, 不动包结构)。
//
// ⚠ 单包上限默认 10MB(JZNetPackManager): 载荷是 JZDataStream 二进制结构,
//   事件正文超限时由 JZHubLink 退到 truncated 结构, 避免大编译日志把连接打成畸形包。
//   发包前用 hubPackSendable() 预检: JZNetClient/JZNetServer::sendPacket 是
//   异步提交, 格式化失败不会再有回执; 太大就在应用层处理, 不让通用网络层兜。
// ---------------------------------------------------------------------------
enum
{
    // 1000/1001~ 给 node 执行面(JZAgentNodePacket), 控制面从 1101 起, 互不冲突
    HubPack_hello = NetPack_user + 101,   // cli -> server: 上线自报 + 节点清单
    HubPack_helloAck,                     // server -> cli: 接受/拒绝 + 服务器时间
    HubPack_heartbeat,                    // cli -> server: 5s 一次(忙闲/轮次/节点状态)
    HubPack_taskSubmit,                   // server -> cli: 提交一个任务(body = /task 的 JSON)
    HubPack_taskCancel,                   // server -> cli: 取消一个在跑的任务
    HubPack_reset,                        // server -> cli: 重置(scope = task / history)
    HubPack_taskEvent,                    // cli -> server: 任务事件(thinking/reply/tool_call/...)
    HubPack_taskEnd,                      // cli -> server: 任务回包(status/agent_reply/...)
    HubPack_taskInput,                    // server -> cli: 运行中任务追加 pending 用户消息(插队)
    HubPack_taskInputMiss,                // cli -> server: taskInput 未命中在跑任务, 请 server 补 recordContinue
    HubPack_taskInterrupt,                // server -> cli: 打断在跑任务(语义打断/单轮超时共用), text 为下发提示词
    HubPack_fsReq,                        // server -> cli: 文件操作(列目录/读/新建/改名/删)
    HubPack_fsRes,                        // cli -> server: 上述结果
    HubPack_groupInfoReq,                 // cli -> server: 查询当前群的群信息(群名/成员/记录/文件空间)
    HubPack_groupInfoAck,                 // server -> cli: 上述结果
    HubPack_botCallReq,                   // cli -> server: bot 派活(当前群内把任务交给另一个 bot)
    HubPack_botCallAck,                   // server -> cli: 上述结果(受理则回子任务 taskId)
};

// cli -> server: 上线
class JZHubPackHello : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string agentId;      // server 侧登记的身份(配置 server.agentId, 空则用 agentName)
    std::string name;         // 展示名
    std::string version;      // cli 版本
    std::string rootDir;      // 工作区(管理台展示/排障)
    std::string project;      // 项目名(一个 cli 一个 project, 网页按它筛选)
    std::string modelName;    // 当前模型(不传 token)
    int contextWindow = 160000;  // 当前模型上下文窗口
    std::map<std::string, int32_t> modelWindows;  // 各模型 contextWindow
    std::vector<jz_hub::NodeInfo> nodes;          // 节点清单
    // (不再上报 bot 清单: bot 定义在 server 的 chat.db bots 表, 随任务下发 req.botConfig)
};

// server -> cli: hello 的回应
class JZHubPackHelloAck : public JZNetPack
{
public:
    JZHubPackHelloAck();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    bool ok;
    std::string error;        // ok=false 时给原因(token 不对 / agentId 未登记 / 维护模式)
    bool acceptTasks = true;  // false = 只上报不接任务(维护模式)
    int64_t serverTimeMs = 0;
};

// cli -> server: 心跳 + 状态快照
class JZHubPackHeartbeat : public JZNetPack
{
public:
    JZHubPackHeartbeat();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    bool busy = false;
    int round = 0;
    std::string taskId;
    std::vector<jz_hub::NodeInfo> nodes;   // 同 hello.nodes(节点上下线/忙闲变化靠它刷新)
};

// server -> cli: 提交任务；body 就是 POST /task 的请求体
class JZHubPackTaskSubmit : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string taskId;       // server 生成, 回包任务用
    jz_hub::TaskSubmitBody body;  // 任务载荷(强类型)
};

// server -> cli: 取消任务(等价 POST /reset scope=task)
class JZHubPackTaskCancel : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string taskId;
};

// server -> cli: 运行中任务追加一条 pending 用户消息(群聊插队): cli 把它 feed 给在跑任务的
// JZAgent::addPendingRequest, 随工具调用/LLM 回复完成后一起提交(Codex Queue 语义)。
class JZHubPackTaskInput : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string taskId;
    std::string text;
};

// cli -> server: taskInput 未命中在跑任务(竞态窗口, 任务已结束) —— 消息不丢弃,
// 回传给 server, 由 server 在任务终态后补一次 recordContinue。
class JZHubPackTaskInputMiss : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string taskId;
    std::string text;
};

// server -> cli: 打断在跑任务 —— cli 收到后立刻 abortRun(关在途 LLM/工具) + 禁工具 +
// 用 text 起一个收尾轮(基于当前上下文总结), 不取消任务、不结束会话。
// 两个触发源共用: 用户语义打断(/stop)与群聊单轮超时; 提示词由 server 下发, cli 不写死。
class JZHubPackTaskInterrupt : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string taskId;
    std::string text;   // 收尾轮的用户指令(不让调工具, 只做总结)
};

// server -> cli: 重置(scope = task / history)
class JZHubPackReset : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string scope = "task";
};

// cli -> server: 任务事件(type/data 与 SSE 的取值完全一致)
class JZHubPackTaskEvent : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string taskId;
    std::string type;         // thinking / reply / tool_call / tool_result / verify / error / task_start ...
    jz_hub::TaskEventData data;  // 按 type 填对应字段
};

// cli -> server: 任务回包(与 POST /task 的回包一致)
class JZHubPackTaskEnd : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string taskId;
    jz_hub::TaskEndResult result;
};

// ---------------------------------------------------------------------------
// 远端文件操作(server -> cli -> 回包)
//
// 为什么走控制面: 管理台的文件树浏览的是"目标 agent 那台机器"的文件系统。agent 跑在
// 本机(内置 agent / inproc cli)时 server 直接读盘就行; 跑在别的机器上时只能让
// cli 在它本机执行 —— 于是有了这一对包。
//
// ⚠ 单包上限 10MB: cli 侧读文件仍截到 160KB 左右(truncated=true), 大文件在网页上
//   只能看一段 —— 真要整份给, 得走分片(暂不做)。
// ---------------------------------------------------------------------------
class JZHubPackFsReq : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;        // server 生成, 回包对应
    std::string op;           // list / read / create / rename / delete
    jz_hub::FsReqBody body;   // 各 op 的参数(见 JZAgentCli::onHubFsReq)
};

class JZHubPackFsRes : public JZNetPack
{
public:
    JZHubPackFsRes();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    bool ok = false;
    std::string error;
    JZByteArray body;         // op=list: FsListResult 序列化; create/rename/delete: FsChangeResult; read: 原始字节
    int64_t size = 0;         // 读文件: 文件总大小(不是 body 的大小)
    int64_t mtime = 0;
    bool truncated = false;   // 读文件: 只给了前一段
};

// cli -> server: 查询当前群的群信息(群聊记录/成员/文件空间), 仿 fsReq 的 reqId 请求-回包。
// server 侧按 channelId 查聊天库, 回包给 cli 原样转给模型(bot 需要知道"群里是谁/聊过什么/
// 文件放哪", 这些都在 server 的聊天库, cli 侧拿不到)。
class JZHubPackGroupInfoReq : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;        // cli 生成, 回包对应
    std::string channelId;    // 当前任务的群
};

class JZHubPackGroupInfoAck : public JZNetPack
{
public:
    JZHubPackGroupInfoAck();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    bool ok = false;
    std::string error;
    jz_hub::GroupInfo info;
};

// cli -> server: bot 派活。群里的 bot 把一件事交给同群另一个 bot(异步: 受理即回, 子任务
// 完成后由 server 自己唤醒父 bot, 不走这条连接)。
// channelId/parentTaskId 由 cli 从当前任务取, 模型只能指定 target/text。
class JZHubPackBotCallReq : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;         // cli 生成, 回包对应
    std::string parentTaskId;  // 发起方(父)任务, server 用它定位群/父 bot
    std::string target;        // 目标 bot: 群里的名字或 user id
    std::string text;          // 要它做的事
};

class JZHubPackBotCallAck : public JZNetPack
{
public:
    JZHubPackBotCallAck();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    bool ok = false;
    std::string error;
    std::string taskId;        // 子任务 id(受理才有)
    std::string botName;       // 目标 bot 展示名
};

// 结构 <-> Json::Value 边界转换: 线上是二进制(结构), 业务层仍可用 JSON。
// 两端的收发适配层(JZHubLink / server 发包处)各调一次, 不改下游业务逻辑。
Json::Value hubToJson(const jz_hub::TaskSubmitBody &v);
Json::Value hubToJson(const jz_hub::TaskEventData &v);
Json::Value hubToJson(const jz_hub::TaskEndResult &v);
Json::Value hubToJson(const jz_hub::FsReqBody &v);
Json::Value hubToJson(const jz_hub::GroupInfo &v);
Json::Value hubToJson(const std::vector<jz_hub::NodeInfo> &v);
void hubFromJson(const Json::Value &j, jz_hub::TaskSubmitBody &v);
void hubFromJson(const Json::Value &j, jz_hub::TaskEventData &v);
void hubFromJson(const Json::Value &j, jz_hub::TaskEndResult &v);
void hubFromJson(const Json::Value &j, jz_hub::FsReqBody &v);
void hubFromJson(const Json::Value &j, jz_hub::GroupInfo &v);
void hubFromJson(const Json::Value &j, jz_hub::ContextMessage &v);
void hubFromJson(const Json::Value &j, jz_hub::BotConfig &v);
void hubFromJson(const Json::Value &j, jz_hub::TaskContext &v);
void hubFromJson(const Json::Value &j, std::vector<jz_hub::ChatMessage> &v);

// 发包前预检: JZNetPackManager 上限内的包才交给 JZNetClient/JZNetServer 异步提交。
// 序列化走和 JZNetPacketProcessor::formatPacket 一样的规则, 但超限只返回 false, 不记 FATAL。
bool hubPackSendable(const JZNetPack *pack);

// 注册全部控制面包(幂等; 必须在 JZNetPackInit 之后调用, 两边进程各调一次)
void JZAgentHubPacketInit();

#endif // !JZ_AGENT_HUB_PACKET_H_
