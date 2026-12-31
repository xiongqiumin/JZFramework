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
//   - 业务载荷(prompt/验证参数/事件/回包)一律是 jz_hub 强类型结构
//     (hub_protocol.proto + JZDataStream 二进制), **链路与两侧内部都不再有
//     JSON 文本**; 需要 JSON 的只有对外 HTTP 响应(网页/脚本), 由 server 出口转换。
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
    // 追加在末尾: 已有包的编号不要动(两端版本不同会错位)
    HubPack_nodeConfig,                   // server -> cli: 下发远端节点清单(后台「CLI」页配置)
    HubPack_llmConfig,                    // server -> cli: 下发模型清单(端点/token/窗口), 唯一模型来源
    HubPack_botConfig,                    // server -> cli: 下发这台 cli 上所有 bot 的定义+文件(以这份为准)
    HubPack_workspace,                    // server -> cli: 控制台当前工作区(空 = 停止监视)
    HubPack_workspaceFiles,               // cli -> server: 工作区文件变动(合并上报, 尽力而为)
    HubPack_searchConfig,                 // server -> cli: 下发搜索源配置(端点/鉴权), 唯一搜索源真源
    HubPack_knowledgeReq,                 // cli -> server: knowledge_search / knowledge_fetch 查询知识库
    HubPack_knowledgeAck,                 // server -> cli: 上述结果
    HubPack_contextMiss,                  // cli -> server: 增量上下文未命中, 请 server 全量推一次
    // 追加在末尾: 已有包的编号不要动(两端版本不同会错位)
    HubPack_verifyTaskReq,                // cli -> server: 为 Goal 验证申请独立子任务 id/上下文
    HubPack_verifyTaskAck,                // server -> cli: 上述回应(server 分配 taskId/contextId)
    // 追加在末尾: 同上
    HubPack_taskStatusReq,                // cli -> server: 查当前任务的状态/进度/子任务(task_status)
    HubPack_taskStatusAck,                // server -> cli: 上述结果
    HubPack_taskCancelReq,                // cli -> server: 中止当前这一轮(task_cancel)
    HubPack_taskCancelAck,                // server -> cli: 上述结果
    // 追加在末尾: 同上
    HubPack_chatHistoryReq,               // cli -> server: 翻这个会话的聊天记录(chat_history)
    HubPack_chatHistoryAck,               // server -> cli: 上述结果(命中的消息列表)
};

// cli -> server: 翻这个会话的聊天记录(chat_history 工具)。
// bot 的上下文只有"最近这一代"(隔太久会起新一代), 更早的对话由它按需回查 —— 数据在
// server 的 chat.db, cli 侧拿不到, 所以与 group_info 同一条 reqId 请求-回包通道。
class JZHubPackChatHistoryReq : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    std::string channelId;        // 当前任务的会话(群聊/单聊)
    int64_t beforeMs = 0;         // <=0 = 从现在往前算; 用 int64_t(不是 long long)对齐 JZDataStream 重载, Linux 下 long!=long long
    int limit = 30;               // 最多几条
    std::string keyword;          // 正文模糊过滤(空 = 不过滤)
    std::string excludeBotId;     // 排除这个 bot 自己的回复(空 = 不排除)
};

class JZHubPackChatHistoryAck : public JZNetPack
{
public:
    JZHubPackChatHistoryAck();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    bool ok = false;
    std::string error;
    jz_hub::ChatHistoryResult result;
};

// cli -> server: 上线
class JZHubPackHello : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string agentId;      // server 侧登记的身份(配置 server.agentId, 空则用 agentName)
    // 这台 cli 自己的接入 token(管理台「CLI」页注册时发的那一份): server 按 agentId 查注册表核对。
    // 传输层的 token 只派生加密密钥、不认身份 —— 身份与凭据都在这一层(应用 hello)定。
    std::string token;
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
    int64_t endpointId = 0;   // endpoints 表分配给这台 cli 的全局路由 id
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

// server -> cli: 远端节点清单(含 host/port/token)。
//   定义真源在 server(管理台「CLI」页), cli 配置文件里不再有 nodes[]。
//   时机: helloAck 之后立刻发一次(建立连接), 后台改了节点配置再推一次(热更新)。
//   收包语义 = "以这份为准": 已经一致的连接复用, 变了/没了的断开, 新的建连。
class JZHubPackNodeConfig : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::vector<jz_hub::CliNode> nodes;
};

// server -> cli: 模型清单(端点 / token / 上下文窗口 / 请求参数)。
//   定义真源在 server(config.json 的 llm), cli 配置文件里不再有 llm 段;
//   时机: helloAck 之后立刻发一次(否则 cli 一个模型都没有), 后台改模型配置再推一次。
//   收包语义 = "以这份为准": 覆盖当前模型候选与默认模型, 已在跑的任务不受影响。
class JZHubPackLlmConfig : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    jz_hub::LlmConfig llm;
};

// server -> cli: 搜索源配置(按源组织的端点 + Basic Auth 鉴权)。
//   定义真源在 server(config.json 的 search), cli 配置文件里不再有 searchUrl;
//   时机: helloAck 之后立刻发一次(与 llmConfig/nodeConfig 同批), 后台改搜索配置再推一次。
//   收包语义 = "以这份为准": 覆盖当前 web_search 源, 已在跑的任务不受影响。
class JZHubPackSearchConfig : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    jz_hub::SearchConfig search;
};

// server -> cli: 这台 cli 上的 bot 清单(定义 + 要落盘的文件)。
//   定义真源在 server(chat.db bots 表); cli 只是镜像: 收到就写 `bots/<userId>/bot.json`
//   并把包里的文件落到 bot 目录下(目录不存在就建), **不删**清单外的旧目录(工作区是数据)。
//   时机: helloAck 之后发一次; 后台新建/改动/部署 bot 再推一次。
class JZHubPackBotConfig : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::vector<jz_hub::BotPackage> bots;
};

// server -> cli: 某个用户当前打开的工作区目录(不是任务级 rootDir)。
//   ⚠ 同一台 cli 上可能同时有多个用户各看各的目录, 所以按 userId 区分:
//     cli 维护 userId -> rootDir 的监视表, 一个用户切换只动他自己的那一项。
//   rootDir 为空 = 该用户没选工作区, cli 撤掉他那份监视。
//   ⚠ 这里只影响"看目录/推变动", 不改任何任务的工作目录(任务仍按请求里的 rootDir 跑)。
class JZHubPackWorkspace : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string userId;   // 网页会话的 userId(真源在 server, 不接受前端自报)
    std::string rootDir;
};

// cli -> server: 某个用户的工作区文件变动。JZFileSystemWatcher 是"尽力而为"提示(会丢事件),
//   这里按 1s 合并一批再发, 不保证完整/有序, 只用于网页刷新文件树 + 提示。
//   paths/kinds 一一对应: kinds 取 added/removed/modified/renamed。
//   ⚠ 必须带 userId: server 靠它把这帧只推给该用户的页面, 不串给别的用户。
class JZHubPackWorkspaceFiles : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string userId;
    std::string rootDir;
    std::vector<std::string> paths;
    std::vector<std::string> kinds;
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

// cli -> server: 增量上下文(server 只发了 contextId + contextHash, 未发全量历史)在 cli 本地
// 缓存未命中或 hash 校验不过 —— 不判任务失败, 请 server 退回全量推一次(同 taskId)。
class JZHubPackContextMiss : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string taskId;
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
    std::string op;           // list / read / write / create / rename / delete
    jz_hub::FsReqBody body;   // 各 op 的参数(见 JZAgentCli::onHubFs)
    JZByteArray data;         // op=write: 要写入的原始字节(与 fsRes 的 body 对称)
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

// cli -> server: 查询知识库(knowledge_search / knowledge_fetch)。
// 知识库在 server 端(data/knowledge.db), cli 拿不到; 与群信息同一条 reqId 请求-回包通道,
// **承诺恰好回调一次**(回包 / 超时 / 断线), 工具层靠它回包给模型。
class JZHubPackKnowledgeReq : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;        // cli 生成, 回包对应
    jz_hub::KnowledgeReq body;
};

class JZHubPackKnowledgeAck : public JZNetPack
{
public:
    JZHubPackKnowledgeAck();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    bool ok = false;
    std::string error;
    jz_hub::KnowledgeResult result;
};

// cli -> server: Goal 验证申请独立子任务。server 分配 taskId/contextId 并建一条
// origin=verify 的 TaskRecord, 之后 goal 的上下文/事件都以这个 taskId 上报, 落到独立 ctx。
// 与 botCallReq 同一套 reqId 请求-回包通道, 承诺恰好回调一次(回包/超时/断线)。
class JZHubPackVerifyTaskReq : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;         // cli 生成, 回包对应
    std::string parentTaskId;  // 所属主任务
    std::string prompt;        // 验证子任务的展示标题(如「验证：<主任务首句>」)
};

class JZHubPackVerifyTaskAck : public JZNetPack
{
public:
    JZHubPackVerifyTaskAck();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    bool ok = false;
    std::string error;
    std::string taskId;        // server 分配的验证子任务 id
    std::string contextId;     // 独立上下文 id
};

// cli -> server: 查**当前任务**的状态与进度(task_status)。
// 任务记录/在跑的 run 都在 server 侧, cli 看不到 —— 前台 bot(只路由)也要能回答
// "那件事做到哪了"。无参数: 查的就是本任务(taskId 由 cli 从任务上下文取)。
class JZHubPackTaskStatusReq : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;         // cli 生成, 回包对应
    std::string taskId;        // 当前任务
};

// 一条任务的进度快照(状态 + 已产出的正文 + 它派出去的子任务)。
class JZHubPackTaskStatusAck : public JZNetPack
{
public:
    JZHubPackTaskStatusAck();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    bool ok = false;
    std::string error;
    std::string taskId;
    std::string state;         // TASK_STATE_* (排队/执行中/已完成/失败/已取消)
    std::string prompt;        // 这轮在做什么(首句)
    std::string reply;         // 已产出的正文(可能不完整: 还在跑)
    std::string childSummary;  // 它派出去的子任务: 每条一行(名字 + 状态 + 首句)
};

// cli -> server: 中止**当前这一轮**(task_cancel)。
// mode=stop  硬停(发 TaskCancel, 已产出的正文仍会落成一条消息);
// mode=steer 语义打断(cli 立刻 abortRun + 禁工具 + 跑一个收尾轮说明进度, 任务不取消)。
class JZHubPackTaskCancelReq : public JZNetPack
{
public:
    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    std::string taskId;        // 当前任务
    std::string mode;          // stop / steer
    std::string text;          // steer 时插进当前这一轮的话(空 = 用默认收尾提示)
};

class JZHubPackTaskCancelAck : public JZNetPack
{
public:
    JZHubPackTaskCancelAck();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream &s) const;
    virtual void loadFromStream(JZDataStream &s);

    std::string reqId;
    bool ok = false;
    std::string error;
    std::string mode;          // 回显: 实际执行的是哪一种
};

// 发包前预检: JZNetPackManager 上限内的包才交给 JZNetClient/JZNetServer 异步提交。
// 序列化走和 JZNetPacketProcessor::formatPacket 一样的规则, 但超限只返回 false, 不记 FATAL。
bool hubPackSendable(const JZNetPack *pack);

// 注册全部控制面包(幂等; 必须在 JZNetPackInit 之后调用, 两边进程各调一次)
void JZAgentHubPacketInit();

#endif // !JZ_AGENT_HUB_PACKET_H_
