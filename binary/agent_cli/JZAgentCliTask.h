#ifndef JZ_AGENT_CLI_TASK_H_
#define JZ_AGENT_CLI_TASK_H_

#include <atomic>
#include <deque>
#include <functional>
#include <string>
#include <map>
#include <set>
#include <vector>

#include "JZObject.h"
#include "JZAgent.h"          // JZAgent / JZAgentConfig / ToolCall / ToolCallResult
#include "JZGoalAgent.h" // 验证用的进程内 sub-agent(JZGoalResult)
#include "JZCodeTools.h"      // ICodeToolHost / JZVirtualTerminalConfig / TrustedDir
#include "JZVirtualTerminal.h"
#include "jz_hub_protocol_pb.h"   // 任务请求/事件/回包的强类型载荷(线上与控制面同一套)

class JZNetworkAccessManager;
class JZWebSearchTool;   // 只为下面那个 m_webSearch 指针(完整定义在 tool/JZWebSearchTool.h)

class JZAgentTool;
class JZVirtualTerminal;
class JZMemoryTool;
class JZAgentCliTask;   // JZFileSyncTool 借用它, 定义在下面
class JZTerminalPool;
class JZNetworkAccessManager;
class JZHttpServerClient;
class JZProcess;
class JZNodeLink;
class JZAgentCli;
class JZGoalAgent;
class JZNetFileTrans;         // FileTrans 通道(定义在 JZNet/JZNetFileTrans.h)
struct JZNetFileTaskResult;   // FileTrans 回执(定义在 JZNetFileTrans.h)

// ---------------------------------------------------------------------------
// 公共配置: 宿主(JZAgentCli)读一份, 每个任务(JZAgentCliTask)在 init 时拷一份。
//   放在这里是为了让任务层自包含, 不需要反向 include JZAgentCli.h。
// ---------------------------------------------------------------------------
struct JZCliMcpServer
{
    std::string name;
    std::string transport = "stdio";
    std::string command;
    std::vector<std::string> args;
    std::string url;
    std::string toolPrefix;
    int timeoutMs = 10000;
    int callTimeoutMs = 120000;
};

// 远端节点(link 模式 agent_node)。**只在运行期存在**: 定义真源在 server(管理台「CLI」页),
// 随控制面 nodeConfig 包下发, cli 配置文件里没有这一项(见 JZAgentCli::applyNodeConfig)。
struct JZCliNodeConfig
{
    int64_t id = 0;        // endpoints 表分配的全局路由 id
    std::string name;      // 节点名(= remote_ssh 的 host 参数, 必填)
    std::string host;      // 节点地址(ip 或域名)
    int port = 7500;
    std::string token;
    std::string rootDir;   // 节点的工作目录(相对路径基准); 空 = 用 node 自己配置里的
};

struct JZCliServerLinkConfig
{
    std::string host;
    int port = 8090;
    // 控制面传输口令: 与 server config 的 hub.token 一致(只派生加密密钥, 空 = 明文)
    std::string hubToken;
    // 这台 cli 自己的接入 token: 管理台「CLI」页注册时发, 随 hello 上报由 server 核对
    std::string token;
    std::string agentId;
};

// 任务池: queues = 同时最多活动的任务数(上限); maxPending = 全忙时最多排队数;
//   keepAlive = 空闲任务保留几个(不回收); idleRecycleSec = 超出 keepAlive 的空闲任务
//   空闲超过这个秒数就回收(0 = 立即回收)。动态创建在 HTTP / hub 提交时进行。
struct JZCliTaskPoolConfig
{
    int queues = 4;
    int maxPending = 32;
    int keepAlive = 1;
    int idleRecycleSec = 60;
};

// 一个可选模型 = 名称 + 自己的端点 + 可选 token + 必填上下文窗口。
struct JZCliModelEntry
{
    std::string name;
    std::string url;
    std::string token;
    int contextWindow = 0;   // 必填正整数, 不提供全局默认值
    std::string thinking;    // auto / on / off; 空 = 用配置里的 llm.thinking
    bool vision = false;     // 支持图片输入(不支持时带图任务直接报错, 不静默丢图)
    std::string body;        // 本模型专属请求体附加字段(JSON 对象文本), 合并进全局 extraBody
};

// 验证方式: 脚本(退出码判定) / 大模型(独立 sub-agent 按提示词评测)。
// 只影响 cli 内部的 verify 循环, 不改线上协议 —— 由 config 选择, 默认 Script 保持旧行为。
enum class JZVerifyMode
{
    Script,
    Llm,
};

// llm.* 里只留模型候选与共用请求参数; 默认模型 = models 第一项。
// 上下文窗口由每个模型自己配, 没有 llm.contextWindow 兜底。
struct JZCliModelConfig
{
    std::vector<JZCliModelEntry> models;
    int netTimeout = 120 * 1000;
    ThinkMode thinkMode = ThinkMode::Auto;
    Json::Value extraBody;

    const JZCliModelEntry *find(const std::string &modelName) const
    {
        for (const auto &m : models)
        {
            if (m.name == modelName)
                return &m;
        }
        return nullptr;
    }
    const JZCliModelEntry *first() const { return models.empty() ? nullptr : &models.front(); }
    std::string urlFor(const std::string &modelName) const
    {
        const JZCliModelEntry *m = find(modelName);
        return m ? m->url : std::string();
    }
    std::string tokenFor(const std::string &modelName) const
    {
        const JZCliModelEntry *m = find(modelName);
        return m ? m->token : std::string();
    }
    int windowFor(const std::string &modelName) const
    {
        const JZCliModelEntry *m = find(modelName);
        return m ? m->contextWindow : 0;
    }
};

// 一个 bot = 一套"人格 + 工作目录 + 工具白名单 + 模型", 完全独立, 不继承 cli 的任何配置。
// **定义唯一真源在 server 的 bots 表**(管理台维护), 随任务一起下发 req.botConfig;
// cli 配置文件里没有这一项, 也不缓存 —— 群里 @ 到的就是这个 users.id。
struct JZCliBotConfig
{
    std::string id;              // server 侧 users.id, 也是派活时的锚点
    std::string name;            // 展示名(群里显示的就是它)
    std::string description;     // 人格描述, 拼进 system prompt 头部
    std::string dir;             // 产物/记忆目录(相对 rootDir) —— 必填, 空 = 配置错误
    std::vector<std::string> tools;   // 工具白名单(空 = 一个工具都不给, 不继承 cli)
    std::string model;           // 固定模型名 —— 必填, 空 = 配置错误(不继承 selectedModel)
    // 记忆开关: 0 = 关(默认) / 1 = 开; 不继承顶层 memory.enabled。
    //   关掉时两条路一起断: 开工不注入 <memory>(buildMemoryBlock) + 不注册 memory 工具。
    //   适合纯执行/对外 bot —— 记忆只进不出会每轮白烧 token, 也可能把旧结论带进无关任务。
    int memoryOverride = 0;
    // 前台 bot(只做路由, 不做任务): 能一句话答完就直接答, 要动手的活用 call_bot
    //   交给后台的 bot。true 时 cli 侧**不挂**终端/文件/联网工具(见 JZAgentCli::acquireTask),
    //   system prompt 里也会写明这个定位。
    bool routeOnly = false;
};

// ---------------------------------------------------------------------------
// 运行时配置: JZAgentCli / JZAgentCliTask / JZCliToolHost 统一消费这一份(纯数据结构)。
//   **不做 JSON 序列化** —— 它只是运行期形态:
//     * agent_cli     由 JZCliConfig(配置文件) 解析转换而来;
//     * agent_cli_console 由 JZConsoleConfig(配置文件) 解析转换而来;
//     * managed 模式下的模型/搜索源/节点/bot 由 server 经控制面下发(applyLlmConfig 等)。
//   远期 cli 配置文件只剩连接参数, 其余全由 server 下发后再填进这份结构。
// ---------------------------------------------------------------------------
struct JZCliTaskConfig
{
    std::string agentName = "agent_cli";

    // 工具名白名单(运行时覆盖用, 不来自配置文件): gated=false 才是"不限"。
    // bot 任务固定 gated=true, 这时 toolAllow 为空 = 一个工具都不给(bot 不继承 cli 的工具集)。
    // 由 acquireTask 按 bot.tools 填, setupAgent 按名字过滤。
    std::vector<std::string> toolAllow;
    bool toolGated = false;
    // 前台 bot: 只做路由(能答就答, 要动手就 call_bot), 不挂终端/文件/联网工具。
    // 运行时覆盖用(不来自配置文件): 由 JZAgentCli::acquireTask 按 bot.routeOnly 置位。
    bool routeOnly = false;
    std::string version = "1.0.0";

    // 配置驱动的额外工具名(extraTools[] / agents[].tools[])。
    // 由 jzCreateCliExtraTool() 按注册表创建, 加载失败只警告不影响基础工具。
    std::vector<std::string> extraTools;

    // llm.*: 模型候选 / 上下文窗口 / 请求参数。端点全在 model.models[] 里。
    JZCliModelConfig model;
    // 当前任务选中的模型名; 默认 = model.models 第一项, 任务可用 modelName 临时覆盖。
    std::string selectedModel;
    int maxRounds = 200;
    // maxRounds 用尽时的策略: "error"(默认, 报错终止) / "wrapUp"(禁工具+总结收尾, 群聊超时同款)
    JZAgentConfig::MaxRoundPolicy maxRoundPolicy = JZAgentConfig::MaxRoundError;
    std::string maxRoundWrapUpPrompt;

    int maxRetries = 10;
    int maxFixRetries = 2;
    int retryDelayMs = 1000;

    bool loopDetect = true;
    int loopWindow = 24;
    int loopRepeat = 5;
    int loopSameResult = 5;
    int loopPollRepeat = 16;
    int loopPollSameResult = 6;
    int loopLineRepeat = 6;
    int loopBlockRepeat = 3;
    int loopPeriodMax = 256;
    int loopPeriodRepeat = 8;

    int verifyMaxRounds = 30;
    int verifyTimeoutMs = 60000;

    // verify.mode = script(默认) / llm。llm 模式用下面这些:
    //   verify.model  = 评测用的模型名(空 = 用 selectedModel); 必须能在 model.models[] 里找到
    //   verify.prompt = 评测提示词(空 = 用 JZGoalAgent 的内置契约)
    JZVerifyMode verifyMode = JZVerifyMode::Script;
    std::string verifyModel;
    std::string verifyPrompt;

    bool memoryEnabled = true;
    std::string memoryFile;
    int memoryMaxBytes = 8192;

    std::string systemExtra;
    std::string systemExtraFile;

    std::string rootDir;
    // ---- project ----
    // **project 就是 rootDir**: 一个 cli 一个工作区, 没有额外的"项目名"概念
    // (配置里的 `project.dir` 只是 `terminal.rootDir` 的别名, 两个都空 = 当前目录)。
    // 全局 `.jzagent`(settings 里的那份) 里的 skills 总是加载, 排在项目 skills 之后。
    std::string skillsDir;      // 全局 skills 根(.jzagent 或父目录; 空 = %USERPROFILE%), 归一后读 <...>/.jzagent/skills
    std::vector<TrustedDir> trustedDirs;
    std::vector<JZCliNodeConfig> nodes;

    bool allowTerminal = true;
    bool allowFileTools = true;

    // ---- 权限档位(三选一, 见 JZVirtualTerminalConfig.h) ----
    //   strict   : 只跑登记过的命令 + 区外只读 + 禁联网 + 禁装依赖
    //   standard : 未登记命令放行 + 区外只读 + 允许联网 + 禁装依赖   ← 默认
    //   loose    : standard + 允许装/卸依赖 + 授信目录可写
    // 安全底线(提权/关机/格式化/删工作区外)三档都拦, 没有开关。
    PermissionProfile profile = PermissionProfile::Standard;
    // 下面三个是"在档位上单独覆盖"的高级用法: 配置里写了才算(has* = 是否显式配置)。
    bool allowPackageManager = false;
    bool allowNetwork = true;
    bool allowUnknownPrograms = true;
    bool hasAllowPackageManager = false;
    bool hasAllowNetwork = false;
    bool hasAllowUnknownPrograms = false;

    // 联网工具(web_search / web_fetch)。默认**跟随权限档位**: 严格档(禁联网)不注册,
    // 默认/宽松档注册; 配置里显式写了 network.enabled 才以配置为准(hasNetworkTools)。
    bool allowNetworkTools = true;
    bool hasNetworkTools = false;
    // web_search 额度限流: **一次用户请求(runTask)** 最多允许多少次 web_search。
    //   默认 10; <=0 = 不限流。计数在工具侧(每次 call 计 1, 多源回退算一次),
    //   每次 runTask 开头 resetUsed() —— 任务对象池化复用, 不复位会带走上个任务的额度。
    //   配置: server 下发 search.maxUses(managed) / cli 配置文件 network.maxSearchUses。
    int webSearchMaxUses = 10;
    // web_search 源: managed 模式下由 server 的 searchConfig 包整体替换(定义真源在 server),
    // 按 sources[] 顺序依次尝试(前面的失败才回退到后面);
    // 独立运行时才用 cli 配置文件里的 network.searchUrl。
    std::vector<jz_hub::SearchSource> webSearchSources;
    std::string webSearchSourceName;   // 首选源名(日志打印用)
    std::string webSearchType;         // 首选源后端类型: 空/"get"=GET 模板, "deepseek"=DeepSeek Search API
    std::string webSearchUrl;          // 首选源 URL(独立运行 / 启动打印用)
    std::string webSearchUser;         // 首选源 HTTP Basic Auth 用户名(空 = 不鉴权)
    std::string webSearchPassword;     // 首选源 HTTP Basic Auth 密码
    std::string webSearchToken;        // 首选源 deepseek 后端的 Bearer API Key
    bool webSearchInsecure = false;    // 任一源需跳过服务端证书校验(自建服务的自签名证书)
    std::string proxyUrl;      // 完整代理 URL: http[s]:// / socks5:// / socks5h://[user:pass@]host:port

    bool mcpEnabled = true;
    std::vector<JZCliMcpServer> mcpServers;

    std::string shellProgram;
    int recycleSec = 15 * 60;
    std::string logFile;            // 日志**目录**(文件名固定 Agent.log, 见 jzLogDirOf)
    bool logRotateDaily = false;    // true = 按天切成 Agent-yyyyMMdd.log
    std::map<std::string, std::string> programPaths;
    std::map<std::string, std::string> env;

    std::string httpBind = "127.0.0.1";
    int httpPort = 8080;
    std::string httpToken;

    JZCliTaskPoolConfig task;
    JZCliServerLinkConfig server;

    bool managed() const { return !server.host.empty(); }
};

// 一个 MCP 服务器在本进程里的状态(配置里配了几个就有几条)。
struct JZCliMcpState
{
    std::string name;
    std::string transport;
    std::string target;
    bool ready = false;
    int tools = 0;
    std::string error;
};

// 本轮已发生的工具调用(供 SSE 连接时做当前状态快照)
struct JZCliToolSnap
{
    std::string id;
    std::string name;
    std::string args;
    bool hasResult = false;
    bool ok = false;
    std::string result;
};

// 最近任务的一条记录(长程任务: 网页不会一直开着, 重连时靠 hello / GET /info 的 recent 补回界面)
struct JZCliHistoryItem
{
    int seq = 0;
    std::string prompt;
    std::string verifyCmd;
    std::string status;
    std::string reply;
    std::string verifyOut;
    std::string error;
    int rounds = 0;
    int64_t startMs = 0;
    int64_t endMs = 0;
};

// ---------------------------------------------------------------------------
// JZCliToolHost —— agent_cli 侧的工具宿主(每个任务一份)。
//   给 agent_tool 的通用工具喂区域配置 + 读文件(直读, 无缓存)。
// ---------------------------------------------------------------------------
class JZCliToolHost : public ICodeToolHost
{
public:
    explicit JZCliToolHost(const JZCliTaskConfig *config);

    void refresh();

    const JZVirtualTerminalConfig &toolTerminalConfig() const override { return m_terminalConfig; }
    bool toolReadFile(const std::string &absPath, std::string &text, std::string &error) override;

private:
    const JZCliTaskConfig *m_config = nullptr;
    JZVirtualTerminalConfig m_terminalConfig;
};

// ---------------------------------------------------------------------------
// JZFileSyncTool —— 文件传输工具(agent_cli 侧, 不走 ICodeToolHost)
//
// method:  push_file / pull_file / push_dir / pull_dir / push_dir_sync /
//          pull_dir_sync / check_md5 / mkdir / rmdir / rmfile / list_dir
// local:   本机路径(相对工作区或绝对路径; push/pull/check_md5 用)
// remote:  远端路径; 落在 server 公共空间时自动拼 "public/" 前缀, 落在节点时原样透传
// host:    可选节点名; 留空 = server 公共空间, 填节点名 = 本机 ⇄ 该节点
//
// 同步语义: call 发起 FileTrans 任务后立即返回, 完成走 sigTaskFinished 信号回调
// (task 侧 onPublishFinished 触发); 工具用 sigResult 回给 agent。list_dir 的结果
// (相对路径列表)原样返回, push/pull 成功回结果说明。
// ---------------------------------------------------------------------------
class JZFileSyncTool : public JZAgentTool
{
public:
    // groupOnly=true 即 bot_file: 工具名/描述换成 bot_file, 固定当前群空间,
    // 没有群的任务直接报错(不回退 public), 也不碰节点; local 侧仍按工作区限制。
    // groupOnly=false 即 file_sync: host 留空 = server 公共空间, host = 节点名 = 任意节点。
    explicit JZFileSyncTool(JZAgentCliTask *task, const std::string &toolName = "file_sync",
                            bool groupOnly = false);
    virtual void call(const ToolCall &params) override;

private:
    void finish(const ToolCall &call, bool ok, const std::string &text);

    JZAgentCliTask *m_task = nullptr;   // 借它的 hub / nodeLink 通道 / channelId(不拥有)
    bool m_groupOnly = false;
};

// ---------------------------------------------------------------------------
// JZGroupInfoTool —— 当前群的信息(群名 / 成员 / 最近聊天 / 文件空间)
//
// 这些数据都在 server 的聊天库(data/chat.db), cli 侧拿不到, 所以走控制面
// requestGroupInfo 问一次(reqId 请求-回包, 15s 超时/断线即失败)。
// 工具无参数: 群由任务上下文(channelId)决定, 模型改不了, 也没有越界面。
// ---------------------------------------------------------------------------
class JZGroupInfoTool : public JZAgentTool
{
public:
    explicit JZGroupInfoTool(JZAgentCliTask *task);
    virtual void call(const ToolCall &params) override;

private:
    void finish(const ToolCall &call, bool ok, const std::string &text);

    JZAgentCliTask *m_task = nullptr;   // 借它的 hub 通道 / channelId(不拥有)
};

// ---------------------------------------------------------------------------
// JZBotCallTool —— 把一件事交给**同群里的另一个 bot**(sub-agent, 异步)
//
// 只负责发起: 走控制面 requestBotCall 问 server 要一个子任务 id, 拿到就返回本格工具结果,
// 父 bot 照常收尾这一轮; 子任务到终态后 server 会把结果追加回父任务(recordContinue),
// 也就是"下一个用户回合"由 server 触发 —— 所以这里不需要等、也不该轮询。
// 群/父任务都由任务上下文决定(channelId + taskId), 模型只能挑目标 bot 和写任务内容。
// ---------------------------------------------------------------------------
class JZBotCallTool : public JZAgentTool
{
public:
    explicit JZBotCallTool(JZAgentCliTask *task);
    virtual void call(const ToolCall &params) override;

private:
    void finish(const ToolCall &call, bool ok, const std::string &text);

    JZAgentCliTask *m_task = nullptr;   // 借它的 hub 通道 / taskId / channelId(不拥有)
};

// ---------------------------------------------------------------------------
// JZTaskStatusTool / JZTaskCancelTool —— 前台 bot 的"查当前任务 / 中止任务"
//
// 为什么要有: 前台 bot 只做路由(不挂终端/文件工具), 但用户会追问"那件事做到哪了"
// "别做了"。这两条信息在 server 侧(任务记录 + 在跑的 run), cli 自己看不到 ——
// 与 group_info / call_bot 同一条路: 走控制面请求-回包, 恰好回调一次。
//
//   task_status: 当前任务的状态(排队/执行中/已完成/失败/已取消)、已产出的正文、
//                以及**它派出去的子任务**各自的状态 —— 前台 bot 据此回答进度。
//   task_cancel: 停掉当前这一轮(等价于网页右栏的「停止执行」): 已产出的正文仍会
//                落成一条消息(不白跑), 之后要它再做重新 @ 一次即可。
//                mode=steer 是语义打断: 不取消任务, 只让它立刻停机并说明进度。
// ---------------------------------------------------------------------------
class JZTaskStatusTool : public JZAgentTool
{
public:
    explicit JZTaskStatusTool(JZAgentCliTask *task);
    virtual void call(const ToolCall &params) override;

private:
    void finish(const ToolCall &call, bool ok, const std::string &text);

    JZAgentCliTask *m_task = nullptr;   // 借它的 hub 通道 / taskId(不拥有)
};

class JZTaskCancelTool : public JZAgentTool
{
public:
    explicit JZTaskCancelTool(JZAgentCliTask *task);
    virtual void call(const ToolCall &params) override;

private:
    void finish(const ToolCall &call, bool ok, const std::string &text);

    JZAgentCliTask *m_task = nullptr;   // 同上
};

// ---------------------------------------------------------------------------
// JZChatHistoryTool —— 翻这个会话的聊天记录(只给 bot)
//
// 为什么需要它: bot 的上下文只有"最近这一代" —— 隔太久(超过 chat.contextFreshHours)
// 就会起一代全新的, 更早的对话不再随上下文送进来。用户问"上周我们聊的那个 X"时,
// 模型得自己去 chat.db 里翻, 而那份库在 server 侧 ⇒ 与 group_info 同一条 reqId 通道。
//
// 参数: before(可选, "yyyy-MM-dd HH:mm" 或 epoch 毫秒, 默认现在) / limit / keyword /
//       beforeSeq(可选, 与 hasEarlier 配套往前翻)。
// 返回: 命中的消息(带时间与说话人), 以及"还有更早的"提示。
// ---------------------------------------------------------------------------
class JZChatHistoryTool : public JZAgentTool
{
public:
    explicit JZChatHistoryTool(JZAgentCliTask *task);
    virtual void call(const ToolCall &params) override;

private:
    void finish(const ToolCall &call, bool ok, const std::string &text);

    JZAgentCliTask *m_task = nullptr;   // 借它的 hub 通道 / channelId / botKey(不拥有)
};

// ---------------------------------------------------------------------------
// JZKnowledgeSearchTool / JZKnowledgeFetchTool —— 知识库检索与取全文
//
// 知识库在 server 端(data/knowledge.db, 见 JZKnowledgeStore), cli 拿不到, 所以走
// 控制面 requestKnowledge 问一次(同一个 reqId 通道, 两个工具共用, 只是 action 不同)。
//
// 为什么是"检索 + 取全文"两个工具而不是一个:
//   检索(memory 同口径的关键词全命中)返回的是**命中片段**, 足够回答"有没有、在哪";
//   要真读某一块/整篇才 fetch —— 这样模型不必为了看一眼就把几万字塞进上下文。
//
// ⚠ 检索结果不能进 system prompt: contextHash = sha256(messages + tools), 会立刻让
//   在聊会话下一轮"上下文校验失败"。知识只能由模型按需调这两个工具取(与 group_info 同路)。
// ---------------------------------------------------------------------------
class JZKnowledgeSearchTool : public JZAgentTool
{
public:
    explicit JZKnowledgeSearchTool(JZAgentCliTask *task);
    virtual void call(const ToolCall &params) override;

private:
    void finish(const ToolCall &call, bool ok, const std::string &text);

    JZAgentCliTask *m_task = nullptr;   // 借它的 hub 通道(不拥有)
};

class JZKnowledgeFetchTool : public JZAgentTool
{
public:
    explicit JZKnowledgeFetchTool(JZAgentCliTask *task);
    virtual void call(const ToolCall &params) override;

private:
    void finish(const ToolCall &call, bool ok, const std::string &text);

    JZAgentCliTask *m_task = nullptr;   // 借它的 hub 通道(不拥有)
};

// ---------------------------------------------------------------------------
// JZAgentCliTask —— 一个任务的执行体(未来可放独立线程)。
//   一个 JZAgent + 一套工具/终端 + 一份任务状态; 一个 task 同一时刻只跑一个任务。
//   与宿主之间只通过 m_cli 回调/信号通信: 事件、结果、忙闲、node 路由都由宿主统一出口,
//   自身不碰 HTTP / hub / SSE / MCP 连接。
// ---------------------------------------------------------------------------
class JZAgentCliTask : public JZObject
{
public:
    explicit JZAgentCliTask(JZAgentCli *cli, JZObject *parent = nullptr);
    ~JZAgentCliTask() override;

    bool init(const JZCliTaskConfig &config, std::string &error);

    // 引擎入口: 一次"提交 → 验证 → 重试"循环; 结束时 respond 回调一次。
    // 请求/回包都是控制面的强类型结构(jz_hub) —— cli 内部不再有 JSON。
    void runTask(const jz_hub::TaskSubmitBody &req,
                 std::function<void(const jz_hub::TaskEndResult &)> respond);

    // ---- 任务池状态(宿主调度用) ----
    bool busy() const { return m_busy; }
    const std::string &taskId() const { return m_taskId; }
    // 这个任务对象绑定的工作目录(初始化时定下, 复用前要比较)
    const std::string &rootDir() const { return m_config.rootDir; }
    void setTaskId(const std::string &id) { m_taskId = id; }
    int64_t idleSinceMs() const { return m_idleSinceMs; }
    void markIdle(int64_t nowMs) { m_idleSinceMs = nowMs; }
    void markBusy() { m_idleSinceMs = 0; }
    JZAgent *agent() const { return m_agent; }

    // 打断在跑任务(用户语义打断 `@bot /stop` / 群聊单轮超时, 提示词由 server 下发):
    // 立刻停掉当前这一轮 —— abortRun 关在途 LLM/工具, 禁工具后把 text 作为一轮新请求提交,
    // 让 bot 基于现有上下文自己收尾。已产出的正文/已改的文件都留着, 会话不结束
    // (任务照常走终态, 群里落一条带总结的回复)。
    // ⚠ 与 stop/cancel 的区别: 不记 error 历史、不改 taskId、不杀会话。
    void interruptRun(const std::string &text);

    // 网页删历史条目: 按 seq 删掉一条记录(在跑的那条也会删, 收尾时不再回填)
    bool removeHistory(int seq);
    bool dropRunningHistory();

    friend class JZAgentCli;
    friend class JZFileSyncTool;   // 群文件空间同步工具: 借 task 的 hub 通道发 FileTrans
    friend class JZGroupInfoTool;  // 群信息工具: 借 task 的 hub 通道 + 当前 channelId
    friend class JZBotCallTool;    // bot 互派工具: 借 task 的 hub 通道 + taskId + channelId
    friend class JZTaskStatusTool; // 查当前任务: 同上(状态/产物/子任务都在 server 侧)
    friend class JZTaskCancelTool; // 中止当前任务: 同上
    friend class JZChatHistoryTool; // 翻聊天记录: 同上(记录在 server 的 chat.db)
    friend class JZKnowledgeSearchTool;   // 知识库检索: 借 task 的 hub 通道
    friend class JZKnowledgeFetchTool;    // 知识库取全文: 同上(同一个 reqId 通道)

protected:
    void setupAgent();
    // 把任务工具注册到指定 agent(主 agent 与 LLM 评审 sub-agent 共用同一套工具/工作区, 各自持有工具对象)
    void registerTaskTools(JZAgent *agent, std::vector<JZAgentTool *> *outTools);
    // env 的"可用节点"段(节点名 / ip:端口 / **连接状态** / 工作目录)。单独成函数: env 工具用
    // provider 在模型 read 的那一刻现算, 拿到的才是当下状态, 而不是建任务时的快照
    // (节点是异步连的, 注册工具时多半还没连上)。
    std::string envNodeNote() const;
    // 给 LLM 评审 sub-agent 装配与主 agent 一致的工具/工作区, 并记录评审自己的工具调用日志
    void prepareVerifyAgent(JZAgent *agent);
    // 构造 goal agent 的模型配置(验证模型; 未配置则回退主模型)
    bool buildVerifyAgentConfig(const std::string &model, JZAgentConfig &cfg) const;
    // 随 task 创建/按任务 verify_model 就绪 goal agent: 工具与信号只装配一次, 模型未变则复用
    void setupGoalAgent(const std::string &model);
    // 工具白名单(bot 的 tools[]): 非 gated 恒 true; gated 按注册名精确匹配。
    // 注册(setupAgent)与"进群才挂"的群工具(runTask)共用同一套判定。
    bool toolAllowed(const std::string &name) const;
    // 群工具(group_info / call_bot): 群聊派活(channelId 非空)才挂, 见 runTask。
    // 任务对象一次性(一 task 一次 runTask), 所以只有"挂"这一个方向。
    void attachGroupTools();
    std::string buildSystemPrompt() const;
    // <rootDir>/.jzagent/memory/ 下: 全局 = memory.file(空 = .agent_memory.md),
    // 每日 = daily/YYYY-MM-DD.md
    std::string memoryDir() const;
    std::string buildMemoryBlock() const;
    std::string deriveVerifyCmd(const std::string &script, const std::string &explicitCmd) const;
    std::string resolveProgram(const std::vector<std::string> &cands, const std::string &fallback) const;
    std::string extractUserText(const jz_hub::TaskSubmitBody &req);
    std::vector<std::string> extractImages(const jz_hub::TaskSubmitBody &req, std::string &error);

    // 验证循环
    void runVerifyAsync(const std::string &cmd, int timeoutMs, const std::string &cwd,
                        const std::function<void(int, const std::string &)> &cb);
    void killVerify();
    void finishVerify(int exitCode);
    // customFeedback 非空 = 用自定义的续跑提示词替代默认的"独立评测未通过..."文案
    void onVerifyDone(int exitCode, const std::string &out,
                      const std::string &customFeedback = std::string());
    // LLM 验证(verify.mode=llm): 用 JZGoalAgent 按提示词评测, 结论经 onVerifyDone 复用同一循环。
    void runLlmVerifyAsync();
    std::string buildVerifyEvidence() const;
    // 开始一轮主 agent 执行(首次请求/验证失败喂回后): 记本轮起点并快照工具统计基线
    void beginVerifyRound();
    void onLlmVerifyDone(bool ok, const JZGoalResult &r, const std::string &err);
    void onLoopFinished();

    // 收尾 / 取消 / 历史
    void respondTask(const std::string &status, int rounds, const std::string &reply,
                     const std::string &verifyOut, const std::string &err);
    void endLoop();
    void resetSession();
    bool cancelLocalTask(const std::string &reason);
    void resetHistory();
    void pushHistory(const std::string &prompt, const std::string &verifyCmd);
    void finishHistory(const std::string &status, int rounds, const std::string &reply,
                       const std::string &verifyOut, const std::string &err);
    static int64_t nowMs();

    // JZAgent 信号
    void onReply(const std::string &text);
    void onThinking(const std::string &text);
    void onToolCall(const ToolCall &call);
    void onToolResult(const ToolCallResult &result);
    void onError(const std::string &err);
    void onFinished();
    void onContextCompress(const JZAgentTokenUsage &u);
    void onLLMHistory(std::shared_ptr<LLMHistory> h);
    // 向 server 申请独立验证子任务 id/contextId(首轮进入 LLM 验证时一次)
    void requestVerifyTask();

    // 出错自动重试
    enum RetryMode { RetryNone = 0, RetryTransient = 1, RetryFix = 2 };
    static RetryMode classifyError(JZAgent::AgentError code, const std::string &err);
    static bool isNetworkError(JZAgent::AgentError code);
    void recordNetError();                     // 记一次网络错误时间戳并淘汰窗口外旧记录
    int netErrorCountInWindow() const;         // 滑动窗口内的网络错误次数
    bool canRetryError(RetryMode mode, JZAgent::AgentError code) const;
    std::string buildRetryPrompt(RetryMode mode, JZAgent::AgentError code, const std::string &err) const;
    // netSelfRecovery=true: 网络自恢复重试, 按时间窗口计数, 不消耗失败预算 m_errorRetries
    void scheduleErrorRetry(RetryMode mode, bool netSelfRecovery = false);

    // 事件出口: 统一交给宿主(控制面 / 日志), 任务自己不持有订阅者。
    void pushEvent(const std::string &type, const jz_hub::TaskEventData &data);

    // FileTrans 完成信号: 触发对应 file_sync 工具的 done 回调。
    // 结果用 JZNetFileTaskResult 一次带全; ft 用来区分 hub / 各 nodeLink 的通道(各自从 0 计 taskId)。
    void onPublishFinished(JZNetFileTrans *ft, const JZNetFileTaskResult &r);

    JZAgentCli *m_cli = nullptr;      // 宿主(通信出口; 不拥有)
    JZCliTaskConfig m_config;             // 进程配置的副本, 任务自足
    JZCliToolHost m_host;
    JZAgent *m_agent = nullptr;
    // 终端池: 每次 terminal_run 借一台、跑完归还, 并发调用各占一台
    JZTerminalPool *m_termPool = nullptr;
    JZNetworkAccessManager *m_netMan = nullptr;
    // web_search 工具(非拥有, 归 m_agent): 留指针只为 runTask 复位它的搜索额度。
    // 不复位的话 —— 任务对象是池化复用的 —— 第二个任务会直接继承上一个任务用掉的额度。
    JZWebSearchTool *m_webSearch = nullptr;
    std::vector<JZAgentTool *> m_tools;
    JZMemoryTool *m_memory = nullptr;
    int m_systemPromptBytes = 0;

    // ---- 任务上下文(全部运行时从任务请求取, 不进 JZCliTaskConfig) ----
    // 当前任务的群 channelId(空 = 控制台/脚本, 只能走公共空间); runTask 里从 req.channelId 填。
    std::string m_publishChannelId;
    // bot 人格(server bots 行的 description, 随 req.botConfig 下发); runTask 里填,
    // buildSystemPrompt 把它放在**最前面** —— 它是"你是谁", 应该压过后面那一大段通用规则。
    std::string m_botPersona;
    // 群背景(群名/简介 + 群文件空间/公共空间的链接约定), 随 req.groupContext 下发。
    // 这是**环境说明**而不是用户的请求: 以前 server 把它拼在用户消息开头, 每轮都进对话
    // 历史(还只在首轮给); 现在进 system prompt, 每轮都在、又不占对话历史。
    std::string m_groupContext;
    // 当前任务的 bot 的 users.id(随 req.botConfig 下发)。chat_history 用它排除
    // "bot 自己的回复"(那些已经在这一代上下文里, 再给一遍就是重复)。控制台任务为空。
    std::string m_botUserId;

    // ---- 文件传输(file_sync / bot_file 工具) ----
    // (FileTrans 通道, taskId) -> done(ok, ListDir 结果, 失败原因);
    // 由 file_sync 工具注册、onPublishFinished 触发。hub 与各 nodeLink 各自从 0 计 taskId, 必须带通道区分。
    std::map<std::pair<JZNetFileTrans *, int>,
             std::function<void(bool, const std::vector<std::string> &, const std::string &)>> m_publishWaits;
    std::set<JZNetFileTrans *> m_publishConnectedFts;   // 已连 sigTaskFinished 的通道(去重)

    // ---- 任务池状态 ----
    std::string m_taskId;             // 控制面任务 id; HTTP 任务为空
    std::string m_contextId;          // 会话上下文 id(增量提交优化: cli 缓存键)
    int64_t m_idleSinceMs = 0;        // 空闲起点(ms); 0 = 忙/刚创建
    std::atomic<bool> m_busy{false};
    std::function<void(const jz_hub::TaskEndResult &)> m_respond;

    // ---- 单任务状态 ----
    std::atomic<bool> m_failed{false};
    std::atomic<bool> m_cancelled{false};
    std::string m_lastError;
    JZAgent::AgentError m_lastErrorCode = JZAgent::None;
    int m_errorRetries = 0;
    int m_maxErrorRetries = 0;
    // 网络错误滑动时间窗口: 窗口内达到 kNetErrorLimit 次即视为恢复失败(计入 m_errorRetries),
    // 否则一律自恢复("等会继续执行"), 不消耗失败预算。
    static const int64_t kNetErrorWindowMs = 10 * 60 * 1000;   // 10 分钟
    static const int kNetErrorLimit = 3;                       // 窗口内错误达到 3 次就算真失败
    std::deque<int64_t> m_netErrorTimes;   // 最近网络错误的时间戳(ms)
    int m_fixRetries = 0;
    int m_maxFixRetries = 0;
    int m_retryDelayMs = 1000;
    bool m_retryPending = false;
    int m_loopEpoch = 0;

    bool m_loopActive = false;
    // 外部 stop() 期间屏蔽 onFinished(避免重入重试/验证); sigError 仍照常推事件。
    bool m_suppressFinish = false;
    // 本任务被用户语义打断(interruptRun): 收尾轮跑完不再进验证循环/续跑, 直接成功终态。
    bool m_interrupted = false;
    // 主动压缩任务(req.compress_only): 只把上下文折叠成摘要, 不回复用户。
    // 折叠完成由 onContextCompress(现有钩子)收尾, 失败则跳过重试直接按失败结束。
    bool m_compressOnly = false;
    int m_loopRound = 0;
    int m_maxLoopRounds = 10;
    std::string m_verifyCmd;
    int m_verifyTimeoutMs = 60000;
    // 本任务生效的 verify 配置: 默认拷贝自 m_config, 任务请求可覆盖(verify_mode/verify_prompt/verify_model)
    JZVerifyMode m_verifyMode = JZVerifyMode::Script;
    std::string m_verifyPrompt;
    std::string m_verifyModel;
    std::string m_accumReply;
    std::string m_lastVerifyOutput;

    // 评审 evidence 用的运行统计: 时间戳 + 每轮开始时的工具统计基线。
    // 本轮工具调用/耗时直接从 m_agent->toolStats() 做差, 不逐次计数。
    struct VerifyRunStats
    {
        int64_t taskStartMs = 0;     // 任务开始(首次请求前)
        int64_t roundStartMs = 0;    // 本轮开始(首次请求/上次验证失败喂回前)
        int64_t lastReplyAtMs = 0;   // 本轮回复完成时间(onLoopFinished 入口)
        std::map<std::string, JZAgentToolStat> roundToolBase;
    };
    VerifyRunStats m_verifyRun;

    JZProcess *m_verifyProc = nullptr;
    bool m_verifyRunning = false;
    bool m_verifyTimedOut = false;
    int m_verifyGen = 0;
    std::string m_verifyOut;
    std::string m_verifyScript;
    std::function<void(int, const std::string &)> m_verifyCb;
    // Goal/LLM 验证: 随 task 创建, 与主 agent 同生命周期; 工具只装配一次, 跨轮复用保留独立上下文。
    JZGoalAgent *m_verifyAgent = nullptr;
    JZAgentConfig m_verifyAgentCfg;   // goal agent 创建时的模型配置(模型未变则复用, 不重建)
    bool m_goalSeeded = false;   // 首轮已把用户请求+最终回复灌进 goal agent
    // server 分配的独立验证子任务 id/contextId: goal 的上下文与事件都以它上报,
    // 落到独立 ctx(不污染主任务会话)。空 = 还没向 server 申请到(首轮异步)。
    std::string m_verifyTaskId;
    std::string m_verifyContextId;
    bool m_verifyTaskRequested = false;

    // 状态快照 / 日志
    std::string m_currentPrompt;
    std::string m_accumThink;
    bool m_thinkLogged = false;
    std::vector<JZCliToolSnap> m_toolSnaps;
    std::string m_lastFeedbackSig;
    int m_sameFailCount = 0;
    bool m_sessionStarted = false;

    // 每个任务自己的最近历史(宿主 /info 聚合各任务)
    std::vector<JZCliHistoryItem> m_history;
    int m_historySeq = 0;
    int m_dropHistorySeq = 0;   // 已被删掉的"运行中"条目: 收尾时跳过回填
    static const int kHistoryMax = 20;
    jz_hub::TaskEndResult m_lastResult;
    bool m_hasLastResult = false;
};

#endif // JZ_AGENT_CLI_TASK_H_
