#ifndef JZ_AGENT_H_
#define JZ_AGENT_H_
#include <atomic>
#include <map>
#include <memory>

#include "JZNetworkAccessManager.h"
#include "JZByteArray.h"
#include "JZOptional.h"
#include "JZResult.h"
#include "JZAgentTool.h"
#include "JZLoopDetect.h"
#include "json/json.h"

struct JZFRAMEWORK_API SkillDefine
{
    std::string name;
    std::string tips;
    std::string usage;
};

// 单个工具的调用统计: 次数 + 累计/最大/最近一次耗时(毫秒)。
// 只统计"发出调用且拿到结果"的工具; 被取消/中止没回来的不计。
struct JZFRAMEWORK_API JZAgentToolStat
{
    int count = 0;
    int64_t totalMs = 0;
    int64_t maxMs = 0;
    int64_t lastMs = 0;

    double avgMs() const { return count > 0 ? double(totalMs) / count : 0.0; }
};

// 单轮的 token 用量与请求计时(多轮汇总在 JZAgentTokenUsageTotal)。
// 同时兼容两家写法：
//   - OpenAI: {prompt_tokens, completion_tokens, total_tokens, prompt_tokens_details.cached_tokens}
//   - llama.cpp: {prompt_n, predicted_n, cache_n} + 计时对象 timings
//     {prompt_ms, prompt_per_token_ms, prompt_per_second, predicted_ms, predicted_per_token_ms,
//      predicted_per_second, draft_n, draft_n_accepted}
// 计时类只存"原始量"(token 数与毫秒)，速率一律现算 —— 速率求和无意义，
// 多轮累计只能按 Σtoken / Σms 算平均速率(见 promptTokensPerSecond / predictedTokensPerSecond)。
// ⚠ prefill 速率的分子**只算未命中的 prompt token**(见 prefilledTokens): prompt_ms 是真正
//    prefill 的耗时, 命中前缀缓存的那些 token 并没有走 prefill。
class JZFRAMEWORK_API JZAgentTokenUsage
{
public:
    int prompt_tokens = 0;      // 本次输入token
    int completion_tokens = 0;  // 本次输出token
    int total_tokens = 0;       // 本次总计
    int cached_tokens = 0;      // 本次从 KV 缓存命中的输入token（前缀缓存命中，计费通常折扣）

    // ---- llama.cpp timings（其他 provider 不带就是 0）----
    double prompt_ms = 0;           // 本次 prefill(输入) 耗时
    double predicted_ms = 0;        // 本次生成(输出) 耗时
    int draft_tokens = 0;           // 投机采样/MTP 草稿 token 数(llama.cpp draft_n)
    int draft_accepted_tokens = 0;  // 投机采样/MTP 被接受数(llama.cpp draft_n_accepted)

    // ---- 本地打点(仅本轮; 来源与上不同: 上面是 provider 响应体给的)----
    // 首包 = 本轮第一个有内容的响应增量(content/thinking/tool_calls), 跳过心跳/纯 usage 结尾包。
    double firstMs = 0;    // 本轮首包延迟(ms), 0 = 本轮没拿到首包
    double totalMs = 0;    // 本轮整体耗时(ms): 发出请求 → 收到完整响应, 0 = 没记到

    Json::Value toJson() const;     // 任务回包/压缩事件的统一形状
    void fromJson(const Json::Value& u);  // 读回本类 toJson() 的形状(单轮存档用)
    bool hasTimings() const
    {
        return prompt_ms > 0 || predicted_ms > 0 || draft_tokens > 0;
    }
    // 真正走了 prefill 的输入 token 数 = prompt_tokens - 命中前缀缓存的那些
    int prefilledTokens() const
    {
        return prompt_tokens > cached_tokens ? prompt_tokens - cached_tokens : 0;
    }
    // prefill 速度(token/s)；无耗时返回 0。
    // ⚠ 分子是 prefilledTokens() 而不是 prompt_tokens: prompt_ms 只覆盖真正 prefill 的那部分,
    //   拿整段 prompt 去除会把速率虚高(缓存命中越多越离谱, 实测能算出 1 万多 tok/s)。
    double promptTokensPerSecond() const
    {
        return prompt_ms > 0 ? prefilledTokens() * 1000.0 / prompt_ms : 0.0;
    }
    // 生成速度(token/s)；无耗时返回 0
    double predictedTokensPerSecond() const
    {
        return predicted_ms > 0 ? completion_tokens * 1000.0 / predicted_ms : 0.0;
    }
    // 投机采样接受率 [0,1]；无草稿返回 0
    double draftAcceptRate() const
    {
        return draft_tokens > 0 ? double(draft_accepted_tokens) / double(draft_tokens) : 0.0;
    }
    // 前缀缓存命中率 [0,1]（相对输入 token）
    double cacheHitRate() const
    {
        return prompt_tokens > 0 ? double(cached_tokens) / double(prompt_tokens) : 0.0;
    }
};

// 多轮汇总的用量: 单轮结构的全部字段(Σ) + 本地计时的轮数, 均值现算。
// 继承单轮结构只为沿用同名字段(消费方访问路径不变); 只由 LLMContext 持有。
struct JZFRAMEWORK_API JZAgentTokenUsageTotal : public JZAgentTokenUsage
{
    int firstCount = 0;    // 拿到首包的轮数
    int totalCount = 0;    // 记到整体耗时的轮数

    void add(const JZAgentTokenUsage& u);   // 累加一轮用量(含本地打点)
    double avgFirstMs() const { return firstCount > 0 ? firstMs / firstCount : 0.0; }
    double avgTotalMs() const { return totalCount > 0 ? totalMs / totalCount : 0.0; }
    void clear() { *this = JZAgentTokenUsageTotal(); }
};

// 历史消息：承载角色、内容、工具请求/返回等全部负载
class JZFRAMEWORK_API LLMHistory
{
public:
    enum Role
    {
        User,       // 用户
        Assistant,  // AI助手
        System,     // 系统提示
        // 下面两种是"只存档、只给界面看"的历史消息: 聊天记录从上下文重建时就靠它们,
        // 但**永远不发给模型**(见 buildContext)。
        Thinking,   // 某一轮 assistant 的思考过程(单独一条, content 就是思考全文)
        Error,      // 错误/取消(单独一条, content 是说明, error 是分类: cancel/custom/...)
    };

    // 消息性质：普通对话消息 / 上下文起点 / 压缩摘要。
    // - ContextStart: 当前上下文的**第一条 user 消息**(新对话的第一句话)。
    // - Summary:      历史超 token 预算被压缩时，旧对话整段被替换成的那条摘要。
    // 两者都是"上下文起点"(恢复时按最后一条非 Message 切片)，区别只在界面：
    // 用户第一句话要照常显示，而压缩摘要是内部消息、不进界面日志。
    // 转换见 kindToString / parseKind。
    enum Kind
    {
        Message,      // 普通对话消息
        ContextStart, // 上下文起点: 用户输入的第一条消息(界面照常显示)
        Summary,      // 压缩摘要(内部: 不进界面, 但同样是新的上下文起点)
        Hidden,       // 内部注入消息: 进历史(存档+发模型), 但不进界面显示
    };

    // 自增 id: 由所属 JZAgent 发号(JZAgent::m_historyIdSeed), 按入历史顺序严格递增。
    // 存档里带着; 载入时 JZAgent::loadContext() 把发号器抬到历史最大值 + 1。
    // 用于稳定标识/定位一条历史, 不发给模型(见 buildContext)。
    int64_t id = 0;

    Role role;
    Kind kind = Kind::Message;
    std::string content;
    // 仅 role=Error: 错误分类, 持久化成稳定字符串("cancel"/"connect"/"http"/"timeout"/
    // "tool"/"loop"/"maxRound"/"maxToken"/"custom"/"none"), 界面/终态判定据此区分取消与失败。
    std::string error;
    // 毫秒时间戳, **仅展示/存档用**: 落进 ctx 存档后, server 靠它从上下文历史重建聊天记录
    // (见 JZAgentHttpServer::eventsFromContext)。发模型前会剔除, 见 buildContext()。
    int64_t at = 0;
    std::vector<std::string> images;    // 附带的图片(data URL), 多模态消息用
    // 工具轮次: 仅 role=Assistant 有效。toolRequest[i] 与 toolResponse[i] 按 id/顺序配对,
    // 同一条历史保存"请求 + 结果 + 是否成功", 不再生成 role=Tool 的单独历史。
    std::vector<ToolCall> toolRequest;
    std::vector<ToolCallResult> toolResponse;
    // 本条消息所属**那一轮请求**的 token 用量(仅 Assistant 回复由响应 usage 填充)。
    // ⚠ prompt_tokens 是那轮的**整段 prompt**(prompt_n + 命中的 cache_n)，不是这条消息自身
    // 的 token 数 —— 所以它不能逐条相加当"上下文大小"用(见 JZAgent::windowTokens())。
    // ⚠ completion_tokens 含**思考 token**, 而思考不回写上下文 ⇒ 不能当"这条消息占多少上下文"。
    JZAgentTokenUsage usage;

    Json::Value toJson() const;
    bool fromJson(const Json::Value& root);

    // 把响应里的 usage 并入出参：兼容 OpenAI 标准写法与 llama.cpp(timings/cache_n/prompt_n)，
    // 只覆盖源里出现的字段(流式分批下发时不会被清零)。流式/非流式共用。
    static void mergeUsageJson(const Json::Value& src, JZAgentTokenUsage& usage);

private:
    // 角色 / 消息性质 字符串 <-> 枚举 的通用转换，供序列化/反序列化复用
    static std::string roleToString(Role r);
    bool parseRole(const Json::Value& root);
    static std::string kindToString(Kind k);
    void parseKind(const Json::Value& root);
};

struct JZFRAMEWORK_API LLMContext
{
    LLMContext();
    void clear();

    bool fromJson(const Json::Value& root);
    Json::Value toJson() const;

    // 根据 history 中每条历史的 usage（各轮请求用量）重算累计 usage
    void recalcUsage();

    std::vector<std::shared_ptr<LLMHistory>> history;
    // Σ history[i].usage：压缩前的用量由 JZAgent::sigContextCompress 事件落盘，
    // task_end 里的 usage 只是最后一次压缩之后的快照。两者相加才是整任务用量。
    // 这不是当前上下文大小（用 JZAgent::windowTokens()）。
    // 由 recalcUsage 从各轮 history[i].usage 重算，含本地打点的 Σ 与轮数。
    JZAgentTokenUsageTotal usage;
};

// 请求：承载类型、id 与对应负载
class JZFRAMEWORK_API JZAgentRequest
{
public:
    enum Type
    {
        SystemPrompt,
        UserPrompt,
        ToolCallResultPrompt,
        Stop,
    };

    JZAgentRequest(Type request_type, int id);

    int type;
    int id;

    std::string userPrompt;
    std::string systemPrompt;
    std::vector<std::string> images;   // 随本条 user 消息一起发送的图片(data URL)
    LLMHistory::Kind kind = LLMHistory::Message;  // 本条请求入历史时的 kind

    ToolCall toolCall;
    ToolCallResult toolCallResult;
};
typedef std::shared_ptr<JZAgentRequest> JZAgentRequestPtr;

// ---------------------------------------------------------------------------
// 思考开关(三态)
//   Auto = **不发送**任何思考字段, 由端点自己的默认值决定 —— 最兼容: OpenAI / Azure
//          这类严格校验的服务端不认 chat_template_kwargs, 发过去就是 400;
//   On   = 显式发 chat_template_kwargs.enable_thinking=true(需要服务端开了 reasoning
//          parser, 否则字段被忽略、思考仍然混在 content 里);
//   Off  = 显式发 false(明确不要思考, 省 token)。
// ⚠ 三态的差别只在"发不发这个字段", 不是"能不能思考"(那由服务端决定)。
// ---------------------------------------------------------------------------
enum class ThinkMode
{
    Auto = 0,
    On,
    Off,
};

class JZFRAMEWORK_API JZAgentConfig
{
public:
    enum TokenStrategy {
        TokenError,    // 超出预算直接报错终止
        TokenCompress, // 超出则压缩历史（把最旧一段历史发给大模型做摘要替换）
    };

    // LLM 轮数(maxRounds)用尽时的处理策略(与群聊单轮超时收尾同一套机制):
    //   MaxRoundError  = 直接报错终止(llmError), 现有行为。
    //   MaxRoundWrapUp = 禁工具 + addPendingRequest 一条"总结状态立刻返回"的 user 消息,
    //                    让模型在当前轮正常收尾, 不报失败(群聊超时提示走的就是这条)。
    enum MaxRoundPolicy {
        MaxRoundError,   // 轮数用尽报错
        MaxRoundWrapUp,  // 轮数用尽后总结收尾
    };

    std::string rootPath;

    // 额外的 skills 目录, 每项要指到 skills 本身这一层(如 <home>/.jzagent/skills), 不是 .jzagent 根。
    // 加载时枚举该目录的下一级子目录当 skill(读 <子目录>/skill.md), 函数内部不会再拼 /skills。
    // 排在项目 <rootPath>/.jzagent/skills 之后加载, 同名不覆盖 —— 用于所有项目共用的全局 skills。
    std::vector<std::string> globalSkillsDirs;
    
    std::string modelUrl;
    std::string modelName;
    std::string modelToken;
    
    int netTimeout = 120 * 1000; // 网络请求超时（毫秒），默认 30s

    // 是否复用 TCP 连接(keep-alive)。true(默认): 复用, 多个请求共用同一条连接;
    // false: 每条请求带 `Connection: close`, 服务器收完即关, 客户端也不入池复用(用完即弃)。
    // 某些服务端(或代理)对 keep-alive 处理有异常、或需要每次新建连接时, 设为 false。
    bool reuseConnection = true;

    int maxRounds = 200;    // -1代表不限制
    // 上下文预算上限：按 JZAgent::windowTokens()（下一次请求实际会发出的上下文估算）判定，
    // 超出按 tokenStrategy 处理(error / compress)。应填模型的真实上下文窗口(n_ctx)，
    // 触发压缩时内部会预留生成余量(见 JZAgent::contextTokenReserve)。
    int maxToken = 100000;

    TokenStrategy tokenStrategy = TokenError;

    // 附加到聊天请求体上的自定义字段, 用于对接各家私有参数
    // (如 vLLM 的 chat_template_kwargs={"enable_thinking":false}、max_tokens 等),
    // 与框架自己生成的字段同名时以本字段为准。
    Json::Value extraBody;

    // 循环检测: ①工具反复用相同参数被调用 ②思考/回复文本尾部原地打转 —— 命中直接
    // llmError(LoopError) 中止本轮(见 JZToolLoopDetector / JZTextLoopDetector)。
    // 关掉它也不会失去保护 —— maxRounds 仍是总闸; 但那样只能等到轮次用尽(或上下文被堆爆)才发现。
    JZLoopConfig loopDetect;

    // maxRounds 用尽时按 maxRoundPolicy 处理; WrapUp 时发 maxRoundWrapUpPrompt(空则用内置文案)。
    MaxRoundPolicy maxRoundPolicy = MaxRoundError;
    std::string maxRoundWrapUpPrompt;
};

class JZMcpClient;

class JZFRAMEWORK_API JZAgent : public JZObject
{
public:
    enum State{Inactive, WaitingReply, Idle};

    // Agent 错误分类：在 JZNetworkReply::NetworkError 基础上补充 ToolCallError
    enum AgentError {
        None,
        NoError,
        ConnectError,
        HttpError,
        TimeOutError,
        ToolCallError,
        UserCancelError,
        MaxRoundError,   // 达到最大对话轮次
        MaxTokenError,   // token 预算超出
        LoopError,       // 工具调用在原地打转(同签名重复), 已被循环检测中止
        CustomError,     // 外部判定的失败(如验证脚本不过), 由调用方给定说明
        ParseError,      // 模型响应解析/格式不合法(如 tool_call 缺元数据、SSE/JSON 无法解析)
    };

    JZAgent(JZObject* parent = nullptr);
    ~JZAgent();

    bool init(JZAgentConfig config);
    
    const LLMContext* context() const;

    // 下一次请求实际要发出的上下文大小(token 估算) —— 预算判定与界面用量环都该用它。
    // 口径 = 最近一条被实测过的消息那一轮的 prompt_tokens(= 当时的上下文)
    //        + 锚点自己回写出去的正文/工具请求
    //        + 锚点之后新增的消息(工具返回等)
    //        + m_requests 里待发的消息
    //        没有锚点时(首轮/服务端不下发 usage/历史刚载入)退回全量估算(system+工具+历史+待发)。
    //   ⚠ 计数**不含思考 token**: 思考只实时上抛、不回写上下文(见 m_thinkingHistory)。
    //   以前这里用的是 prompt+completion, 会把上一轮的思考也算进上下文 ⇒ 高估
    //   (实测 prompt=6378/completion=2878 而下一轮真实 prompt 只到 6624, 高估 ~40%),
    //   预算被虚占、压缩提前。
    //   ⚠ 别拿 context()->usage.total_tokens 当"上下文": 那是 Σ history[i].usage, 而每条
    //   assistant 的 usage 记的是**那一轮整段 prompt**(prompt_n + cache_n, 见 mergeUsageJson),
    //   累加等于把同一段历史重复计入轮数遍(实测能到真实值的 4~6 倍)，预算会被提前顶爆。
    int windowTokens() const;

    // ---- 上下文存取（存储介质由调用方决定：文件 / SQLite / ...） ----
    // 导出当前上下文。systemPrompt / 工具 / 技能都不在里面, 由调用方重新设置。
    // 导出前会裁掉末尾不完整的一段(assistant 带 tool_calls 却没有对应的 tool 返回),
    // 否则恢复后把不一致的历史发给大模型会被拒绝; usage 按裁剪后的历史重算。
    // 无有效对话时返回的 ctx.history 为空。
    // 注意: 是**浅拷贝** —— history 里的消息对象与 agent 当前历史共享, 按只读使用。
    LLMContext saveContext() const;
    // 载入上下文(整体替换当前对话, 含 usage)。同样是**浅拷贝**(消息对象共享),
    // 传入的 ctx 之后不要再改动。
    // 与 saveContext 对称: 载入后同样裁到自洽, 防止脏存档发出不一致的历史。
    void loadContext(const LLMContext &ctx);

    void setSystemPrompt(std::string prompt);
    std::string systemPrompt();  
    
    std::string dumpSystemPrompt(); // system prompt + skills
    std::string dumpToolsPrompt();

    // ---- 上下文指纹 ----
    // contextHash(): 这一轮要发给大模型的**完整 payload**(messages: system + 本代历史,
    // 见 buildContext; **tools: 函数表**, 见 buildTools)的 sha256(紧凑 JSON)。
    // ⚠ tools 必须算进来: 模型看到的就是 messages + tools 两段, 只算 messages 的话"换了工具"
    //   这种改动会漏检(2026-12-11 用户指出)。
    // cli 每轮回传后把它交给 server 存进 ctx 快照; 下次派活 server 把快照 + 这个 hash 一起
    // 发回来, cli 加载后重算一遍 —— 不一致就判"上下文被改过", 直接失败。
    // 不含 token usage 之类易变字段(见 buildContext 的裁剪), 所以同一份上下文算出来必然相同。
    std::string contextHash() const;
    // 最近一次真实对话请求(不含压缩请求)算出来的值; 空 = 还没发过请求。
    std::string lastContextHash() const { return m_lastContextHash; }

    void addTool(JZAgentTool *tool);
    // 摘掉一个工具(与 addTool 对称, 运行期同样拒绝)。工具对象归 agent 所有,
    // 这里只从工具表摘掉并 deleteLater; 调用方若另有外部指针表, 自己维护。
    bool removeTool(const std::string &name);
    const JZAgentTool* tool(const std::string &name) const;

    // 接入一个 MCP 客户端: agent 接管 client 的所有权, 并把它的远端工具登记进来。
    // client 需先 startXxx() 成功(已连上并拉到工具列表); 与本地工具重名的远端工具会被跳过。
    // 代理工具本身仍归 client 所有, client 销毁时会自动从本 agent 的工具表中移除。
    void addMcp(JZMcpClient *client);

    bool streamEnabled() const;
    void setStreamEnabled(bool enabled);
    // 思考开关: Auto(默认, 不发字段) / On / Off(显式发 enable_thinking)
    void setThinkMode(ThinkMode mode);
    ThinkMode thinkMode() const { return m_thinkMode; }

    // 事务(批量提交): transaction() 之后提交的多条消息先入队不发送, commit() 时
    // 合并成一次请求发出(多条消息进同一轮)。与"运行期禁止提交"是两回事:
    // 事务期内只入队不算提交, 真正的提交点是 commit(), 故不受 rejectWhileRunning 约束。
    void transaction();  //暂时不提交
    void commit();       //提交

    // 提交一条消息。注: agent 运行中(一轮对话尚未结束)不允许提交, 会被拒绝并 jzWarning,
    // 不再缓存起来等下一轮发出 —— 请先 stop() 或等 sigFinished 后再提交。
    void systemRequest(std::string sys_prompt);
    void request(std::string user_prompt);  // 发送用户消息

    // 发送带一张图片的用户消息(多模态), 图片与文字在同一条 user 消息里:
    //   text + image_url   ->  一条消息, 而不是两条
    //   image_url  : 图片地址(http://... 或 data:...), 原样作为 image_url.url 发送
    //   image_base64: 图片的 base64 文本, mime 按内容自动识别后拼成 data URL
    // 注意: 历史里保存的就是拼好的 data URL, 每轮重发的字节完全一致, 利于服务端前缀缓存。
    void request(const std::string &text, const std::string &image_url);
    void request(const std::string &text, const JZByteArray &image_base64);
    // 一条 user 消息附带多张图片(多模态): 每个元素为 http(s) 地址或 data URL, 原样作为
    // image_url.url 发送(顺序即发送顺序)。
    void request(const std::string &text, const std::vector<std::string> &image_urls);
    const std::vector<JZAgentRequestPtr> &requestList() const;

    // 工具调用开关(enable/disable 对称的一对): 禁用时模型请求工具也不执行, 返回"工具调用
    // 已禁用"结果让它直接回复/总结; 只影响后续轮次, 不打断在途请求。
    // ⚠ 这个开关**跨轮保留**(与 m_systemPrompt/tools 一样): 调用方要么在每轮 evaluate 前
    //   自己 enableToolCall(), 要么接受"禁用到 reset() 为止"。Goal 评审走 WrapUp 收尾后会
    //   留在"禁用"态 —— 那是有意的(收尾轮不再调工具), 但下一轮必须显式恢复。
    bool toolCallEnabled() const { return m_toolCallEnabled; }
    void enableToolCall()                            // 恢复工具调用
    {
        m_toolCallEnabled = true;
        m_toolCallDisableReason.clear();
    }
    void disableToolCall(const std::string &reason = std::string())   // 禁用 + 可选简短原因(拼进结果文本)
    {
        m_toolCallEnabled = false;
        m_toolCallDisableReason = reason;
    }
    void clearRequestList();

    // ---- 运行期 pending 消息(Codex Queue 语义) ----
    // 与 request() 的差别: request() 在 agent 运行中(WaitingReply / 工具调用)会被拒绝并丢弃;
    // addPendingRequest 总是入队, 不打断当前轮、不改历史/上下文/请求前缀, 在下一个自然提交点
    // (当前这轮的工具调用完成 / LLM 回复完成)与工具结果/回复一起作为用户消息提交 ——
    // 只要还有 pending 就不算这一轮结束。空闲时没有当前轮可并, 直接拒绝(该用 request())。
    void addPendingRequest(const std::string &user_prompt);
    void addPendingRequest(const std::string &text, const std::vector<std::string> &image_urls);

    // 后续 request()/addPendingRequest() 入历史的 kind: true=Hidden(存档+发模型, 不进界面)。
    // 调用方成对设置/复位(如工具注入图片消息), 不要长期开着 —— 普通用户消息会一并隐藏。
    void setRequestHidden(bool hidden) { m_requestHidden = hidden; }
    bool requestHidden() const { return m_requestHidden; }

    void compressHistory();

    // 外部要求结束: 和内部错误走同一条路 —— 记一条 error 历史 + sigError + llmEnd(sigFinished)。
    // 不想被通知的调用方自己屏蔽回调(如验证阶段, 见 JZAgentCliTask::onVerifyDone)。
    // 终态由"历史最后一条"判定, 所以要在回 taskEnd 之前调用。
    void stop(AgentError code, const std::string &reason = std::string());

    // 取消 = stop(UserCancelError, reason)
    void cancel(const std::string &reason = std::string());

    // 硬中止: 关掉在途请求/在跑工具, 不记历史、不发信号(销毁/丢弃会话、超时中断等场景用)。
    // 与 stop/cancel 不同: 不结束会话 —— abortRun 后仍可基于当前历史继续 request。
    void abortRun();

    // 错误分类 -> 持久化字符串("cancel"/"connect"/"http"/"timeout"/"tool"/"loop"/
    // "maxRound"/"maxToken"/"custom"/"none"), 界面/终态判定用。
    static const char *agentErrorName(AgentError e);

    // 一轮对话结束(Idle)后重开新任务: 把 agent 重置回 Inactive, 清空对话历史/用量/待发请求。
    // 保留已注册的 system prompt / tools / skills 配置, 重置后即可 setSystemPrompt/addTool 或直接 request。
    // 仅 Idle 状态允许; WaitingReply(请求在途)与 Inactive(无需重置)会被 jzWarning 拒绝。
    void reset();

    // 加载一个 skills 目录(下一级每个子目录一个 skill, 入口 skill.md); 同名跳过。
    void loadSkillsFromDir(const std::string &dir);

    void addSkill(const SkillDefine& tool);
    const SkillDefine* skill(const std::string& name);
    // 已加载的 skill 名(项目 .jzagent/skills + 全局 .jzagent/skills), 供卡片/排障展示
    std::vector<std::string> skillNames() const;
    // 已注册的工具名(本地 + MCP + 宿主额外工具, 顺序即注册顺序), 供卡片/排障展示
    std::vector<std::string> toolNames() const;
    // 按工具名分开的调用统计(次数/累计耗时/峰值)。只在本会话内累计, reset() 清空。
    typedef std::map<std::string, JZAgentToolStat> ToolStatMap;
    const ToolStatMap& toolStats() const { return m_toolStats; }
    JZResult<SkillDefine> loadSkill(std::string skill_name, const std::string& skill_path);

    std::string errorString();

    // 最近一次错误的分类(见 AgentError)。llmError() 里"先置分类, 再发 sigError",
    // 所以 sigError 回调里读到的就是本次错误的分类; 供调用方决定值不值得重试
    // (连接失败/超时/5xx 值得; 用户取消/超轮次/超 token 重试也没用)。
    AgentError errorCode() const { return m_errorCode; }

jz_signals: 
    JZSigString sigReply;
    JZSigString sigThinking;   // 推理/思考增量(实时), 与 sigReply 并行
    JZSignal<const ToolCall&> sigToolCall;
    JZSignal<const ToolCallResult&> sigToolResult;
    JZSigString sigError;
    JZSigVoid   sigFinished;
    JZSignal<std::shared_ptr<LLMHistory>> sigLLMHistory;
    JZSignal<const JZAgentTokenUsage&> sigContextCompress;  // 压缩前用量快照(清空 history 前发)

protected:
    struct LLMRequstInfo
    {
        int64_t requestTime = 0;
    };

    // 一个 MCP 客户端及其登记进来的代理工具(工具归 client 所有)
    struct McpEntry
    {
        JZMcpClient *client = nullptr;
        std::vector<JZAgentTool*> tools;
    };

    void onMcpDestroyed(JZObject *obj);

    // agent 不处于 Inactive 时拒绝修改会改变请求前缀的配置(system/tools/skills):
    // 运行期改动会让当前会话后续请求的前缀(system+tools)漂移,
    // 服务端 KV 前缀缓存整段失效, 已开始的历史全部作废。
    // 返回 true 表示已拒绝并打了 jzWarning, 调用方应直接 return。
    bool rejectWhileActive(const char *what) const;

    // agent 正在运行(一轮对话已开始且尚未结束)时拒绝提交新消息:
    // 运行期提交不会被缓存, 直接丢弃并 jzWarning(调用方要么 stop(), 要么等 sigFinished)。
    // 事务期(transaction 后 / commit 前)只是入队, 不算提交, 故不拦截。
    // 返回 true 表示已拒绝并打了 jzWarning, 调用方应直接 return。
    bool rejectWhileRunning(const char *what) const;

    std::string readFile(std::string filepath);

    // 生成一条请求（带递增 id）
    JZAgentRequestPtr makeAgentParam(JZAgentRequest::Type param_type);

    // 带图片的 user 消息: images 为拼好的 data URL
    void requestWithImages(const std::string &text, const std::vector<std::string> &images);

    // 入队一条请求: 事务期进 m_transactionRequests(不发送), 否则进 m_requests 并驱动 llmLoop
    void pushRequest(const JZAgentRequestPtr &req);

    void llmRequest();
    void onLLMRequest();
    void onLLMStreamReadyRead();
    void processSSEEvent(const std::string& event);
    void processSSEData(const std::string& payload);

    // 统一的响应增量处理：流式(SSE 分块)与非流式(整包)共用同一条累积/回调路径
    void processResponseDelta(const std::string &content,
                              const std::string &thinking,
                              const Json::Value &tool_calls,
                              const Json::Value &usage);
    // 请求收尾：把累积的回复并入历史，并在需要工具时驱动工具调用
    void finalizeResponse();

    void onToolCallResult(const ToolCallResult &response);

    std::string buildSkillSummary() const;
    Json::Value buildContext() const;
    Json::Value buildTools() const;
    
    JZAgentTool* getTool(const std::string &name);
    void processToolCall(ToolCall &call);

    // 工具结果回来后登记一步工具循环检测; 命中则 llmError(LoopError) 并返回 true
    // (调用方应中止本轮, 不再把结果喂回模型)。
    bool checkToolLoop(const std::string &toolId, const std::string &result);

    void llmLoop();

    // 入历史唯一入口: 分配自增 id, push 进 m_context.history 并增量通知。
    // 已有 id 的(存档读回)沿用, 不重新发号。
    void pushHistory(const std::shared_ptr<LLMHistory> &h);
    // 历史消息 id 发号器: 每个 agent 一份; loadContext() 载入存档后抬到 max(id)+1。
    int64_t m_historyIdSeed = 1;

    // 把本轮累积的思考过程作为**独立一条历史消息**(role=Thinking)存档:
    // 只给界面 / 聊天记录重建用, 不发给模型(见 buildContext)。存完释放,
    // 免得同一段思考在存档里出现两份。没有思考时什么都不做。
    void emitThinkingHistory();
    // 思考增量: 和回复对称 —— 流式期间各攒一条 LLMHistory(思考一条、assistant 一条),
    // 收尾时 thinking 先入历史、assistant 后入。首次收到思考分片时创建。
    std::shared_ptr<LLMHistory> m_thinkingHistory;

    // 超出预算时把最旧一段历史发给大模型做摘要压缩，用一条摘要消息替换原消息。
    // 成功发起异步压缩返回 true；无可压缩项(策略不支持/已无可压)返回 false。
    bool startCompressHistory();
    void onCompressFinished();

    void llmError(AgentError error, std::string error_string = std::string());
    // notify=false: 只做清理, 不发 sigFinished。
    void llmEnd(bool notify = true);
    // 往历史里记一条 error(只发 sigLLMHistory)。一轮只记一条, 重复调用忽略。
    void pushErrorHistory(AgentError code, const std::string &reason);

    // ---- 网络抖动重试(只针对连接失败/超时) ----
    // 抖动时提交一条"继续完成任务"的提示(按原 cliTask 的自动重试逻辑: 可能已经调过工具/改过
    // 文件, 不能原样重发请求体), 多次仍失败才上报 ConnectError/TimeOutError。
    // 业务级错误重试(继续/改一版、预算/窗口)仍由调用方(JZAgentCliTask)负责。
    bool scheduleNetJitterRetry(AgentError code, const std::string &err);
    void cancelNetJitterRetry();

    std::string m_systemPrompt;
    // 最近一次真实请求的上下文指纹(见 contextHash), 仅诊断/事件回传用
    std::string m_lastContextHash;
    std::vector<JZAgentTool*> m_tools;
    std::vector<McpEntry> m_mcpEntries;
    std::vector<SkillDefine> m_skills;
    std::atomic<int> m_paramIdGen{ 0 };

    // 配置项(不是运行态): 只由 setStreamEnabled/setThinkMode 改, reset() 不该动它们 ——
    // 否则"清空历史重开一个任务"会把流式/思考设置一起抹掉(第二个任务起悄悄退回非流式)。
    bool m_streamEnabled = false;            //是否流式传输
    ThinkMode m_thinkMode = ThinkMode::Auto; //思考开关(见 ThinkMode)
    bool m_toolCallEnabled = true;           //工具调用开关(禁用时模型请求工具收到"已禁用"结果)
    std::string m_toolCallDisableReason;     //禁用的简短原因(空 = 结果只写"工具调用已禁用")

    JZAgentTool *m_readSkill;
    LLMContext m_context;

    bool m_inTransaction;   //事物,用于一次提交多组

    std::vector<JZAgentRequestPtr> m_requests;             // 常规请求队列(提交即发出)
    std::vector<JZAgentRequestPtr> m_transactionRequests;  // 事务期暂存的批次, commit() 时整批搬入 m_requests
    std::vector<JZAgentRequestPtr> m_pendingRequests;      // 运行期 pending: 工具完成/回复完成的提交点并入 m_requests
    bool m_requestHidden = false;  // setRequestHidden: 新请求的 kind 用 Hidden(调用方负责复位)
    bool m_isActive;
    int m_currentRound;  //单词llm 请求的round
    State m_state;
    
    JZNetworkReply* m_llmReply;
    LLMRequstInfo m_llmReqInfo;

    // 历史压缩(TokenCompress)相关的在途请求与临时状态
    JZNetworkReply* m_compressReply = nullptr;

    JZNetworkAccessManager* m_net;
    JZAgentConfig m_config;
    std::string m_error;
    AgentError m_errorCode = AgentError::None;  // 未设置错误时为 None

    // 网络抖动重试状态: 已重试次数 + 作废在途延时 + 当前请求是否由抖动重试内部发起
    //   (内部重试走"继续完成任务"的新请求, 不能把重试计数清零)
    static const int kNetJitterRetries = 2;      // 最多重试 2 次(共 3 次尝试)
    static const int kNetJitterDelayMs = 1000;   // 每次重试前等待(ms)
    int m_netJitterAttempt = 0;
    int m_netJitterGen = 0;
    bool m_netJitterInRetry = false;

    // 单次请求内累积的回复（流式与非流式统一使用）。
    // 单次 LLM 回复对应一条 assistant 历史，流式过程中工具调用可能被分片，
    // 故只在响应完整后（[DONE]/整包）才执行。
    std::shared_ptr<LLMHistory> m_replyHistory;
    std::map<std::string,JZAgentTool*> m_pendingTools;

    // 循环检测: 在途工具的"名字+参数"(工具结果回来时才知道结果, 所以先按 id 存着);
    // 与其窗口统计。窗口按"一次 request 驱动的连续工作"计 —— llmEnd() 时清空。
    struct PendingCall
    {
        std::string name;
        std::string args;
    };
    std::map<std::string, PendingCall> m_pendingCalls;

    // 工具耗时: 调用发出时按 id 记开始时间(工具可能同步回调), 结果回来时按工具名累加。
    struct ToolTiming
    {
        std::string name;
        int64_t startMs = 0;
    };
    std::map<std::string, ToolTiming> m_pendingToolTiming;
    ToolStatMap m_toolStats;
    bool m_maxRoundWrapFired = false;      // MaxRoundWrapUp 只触发一次, 避免重复注入收尾消息

    // assistant(tool_calls) 先暂存, 等所有 tool result 到齐再整批入 history ——
    // history 里不允许出现"带未执行工具调用的 assistant"这种中间态。
    struct PendingToolRound
    {
        std::shared_ptr<LLMHistory> assistant;
        std::vector<ToolCallResult> results;               // 按 tool_calls 顺序
        std::vector<bool> received;
        std::map<std::string, size_t> indexById;
        bool complete() const
        {
            if (!assistant)
                return false;
            for (bool got : received)
                if (!got)
                    return false;
            return true;
        }
    };
    std::shared_ptr<PendingToolRound> m_pendingToolRound;
    JZToolLoopDetector m_loopDetector;
    JZTextLoopDetector m_textLoop;    // 思考/回复文本的循环检测
};

#endif
