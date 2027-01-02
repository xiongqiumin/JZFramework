#include "JZAgent.h"

#include <atomic>
#include <algorithm>
#include <set>
#include <sstream>

#include "JZApplication.h"
#include "JZDateTime.h"
#include "JZMcpClient.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZElapsedTimer.h"
#include "JZTextStream.h"
#include "JZTimer.h"
#include "JZFile.h"
#include "JZStd.h"
#include "JZPlatform.h"
#include "crypto/JZSha256.h"      // contextHash

// 展示用时间戳: 写进 LLMHistory::at, 落进 ctx 存档后供 server 重建聊天记录(不发给模型)。
static int64_t jzAgentNowMs()
{
    return (int64_t)JZDateTime::currentMSecsSinceEpoch();
}

// 上下文压缩的预留余量: maxToken 填模型真实窗口, 这里预留 20% 给"本轮增量 + 生成输出",
// 即触发压缩的判定阈值 = maxToken 的 80%(windowTokens() > maxToken - contextTokenReserve(maxToken)),
// 调用方无需配置预留值。
// 例: 150000 -> 阈值 120000; 262144 -> 阈值 209715。
static int contextTokenReserve(int maxToken)
{
    if (maxToken <= 0)
        return 0;
    return maxToken / 5;                               // 20%
}

// 紧凑 JSON 的 sha256(hex, 64 字符)。用 FastWriter: 同一份 Value 序列化结果稳定(键按字典序),
// 所以"内容相同 ⇒ hash 相同", 不含缩进/空白差异。
static std::string hashJsonCompact(const Json::Value &v)
{
    Json::FastWriter writer;
    const std::string json = writer.write(v);
    const JZByteArray digest = JZCrypto::sha256(json.data(), json.size());
    static const char *kHex = "0123456789abcdef";
    std::string out;
    out.reserve((size_t)digest.size() * 2);
    for (int i = 0; i < digest.size(); ++i)
    {
        const unsigned char c = (unsigned char)digest.constData()[i];
        out += kHex[c >> 4];
        out += kHex[c & 0x0F];
    }
    return out;
}


class ReadSkillTool : public JZAgentTool
{
public:    
    // 统一调用接口：agent 在需要执行工具时传入自身与已解析的参数
    explicit ReadSkillTool(JZAgent *a) : agent(a)
    {
        ParamSchema p;
        p.name = "name";
        p.type = ParamType::String;
        p.description = "技能名称";

        ToolDefine def;
        def.name = "read_skill";
        def.description = "读取技能详情";
        def.parameters.push_back(p);
        def.required_parameters.push_back("name");
        setToolDefine(def);
    }

    virtual void call(const ToolCall &tool_call)
    {
        std::string name = tool_call.params.get("name", "").asString();
        
        auto skill_def = agent->skill(name);

        ToolCallResult result;
        result.id = tool_call.id;
        if (skill_def)
        {
            result.isOk = true;
            result.result = skill_def->usage;
        }
        else
        {
            result.isOk = false;
            result.result = "没有对应的skill";
        }
        
        sigResult.emit(result);
    }

    JZAgent *agent;
};


// ==================== 多模态: 图片 data URL ====================
// 只解前 16 个 base64 字符(对应 12 字节)判断图片类型, 避免为了认类型把整图解一遍
static std::string detectImageMime(const std::string &base64)
{
    std::string head = base64.substr(0, 16);
    while (!head.empty() && (head.back() == '\n' || head.back() == '\r' || head.back() == ' '))
        head.pop_back();

    JZByteArray raw = JZByteArray::fromBase64(JZByteArray(head.data(), (int)head.size()));
    const char *d = raw.data();
    int n = raw.size();

    if (n >= 8 && (unsigned char)d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G')
        return "image/png";
    if (n >= 3 && (unsigned char)d[0] == 0xFF && (unsigned char)d[1] == 0xD8)
        return "image/jpeg";
    if (n >= 6 && d[0] == 'G' && d[1] == 'I' && d[2] == 'F')
        return "image/gif";
    if (n >= 12 && d[0] == 'R' && d[1] == 'I' && d[2] == 'F' && d[3] == 'F' &&
        d[8] == 'W' && d[9] == 'E' && d[10] == 'B' && d[11] == 'P')
        return "image/webp";
    if (n >= 2 && d[0] == 'B' && d[1] == 'M')
        return "image/bmp";

    return "image/png";   // 认不出来按 png 处理
}

// 各家推理模型的思考字段名不同: DeepSeek/Qwen=reasoning_content, Ollama=thinking, OpenAI=reasoning
// 取第一个非空的值, 没有则返回空串。
static std::string extractThinking(const Json::Value &node)
{
    const char *candidates[] = { "reasoning_content", "thinking", "reasoning" };
    for (const char *name : candidates)
    {
        if (node.isMember(name))
        {
            std::string v = node[name].asString();
            if (!v.empty())
                return v;
        }
    }
    return "";
}

// base64 文本 -> data URL; 本身就是 data URL / http 地址时原样返回
static std::string makeImageDataUrl(const JZByteArray &image_base64)
{
    std::string b64(image_base64.data(), image_base64.size());

    size_t b = b64.find_first_not_of(" \t\r\n");
    size_t e = b64.find_last_not_of(" \t\r\n");
    if (b == std::string::npos)
        return std::string();
    b64 = b64.substr(b, e - b + 1);

    if (b64.compare(0, 5, "data:") == 0 ||
        b64.compare(0, 7, "http://") == 0 ||
        b64.compare(0, 8, "https://") == 0)
        return b64;

    return "data:" + detectImageMime(b64) + ";base64," + b64;
}

// JZAgent
JZAgent::JZAgent(JZObject* parent) : JZObject(parent),
    sigReply(this), sigThinking(this), sigToolCall(this), sigToolResult(this)
    , sigFinished(this), sigError(this)
    , sigLLMHistory(this), sigContextCompress(this)
{
    m_net = new JZNetworkAccessManager(this);
    m_llmReply = nullptr;
    m_state = State::Inactive;
    m_readSkill = new ReadSkillTool(this);
    m_readSkill->setParent(this);
    connect(&m_readSkill->sigResult, this, &JZAgent::onToolCallResult);

    reset();
}

JZAgent::~JZAgent()
{
    abortRun();   // 销毁时关掉在途请求: 不记历史、不发信号
}

// 一轮对话结束(Idle)后重开新任务: 仅 Idle 允许, 复位到 Inactive 并清空对话历史。
void JZAgent::reset()
{
    if (m_state == WaitingReply)
    {
        JZ_ASSERT(0);
    }

    if (m_llmReply)
    {
        auto reply = m_llmReply;
        m_llmReply = nullptr;
        reply->close();
        reply->deleteLater();
    }

    if (m_compressReply)
    {
        auto creply = m_compressReply;
        m_compressReply = nullptr;
        creply->close();
        creply->deleteLater();
    }

    m_state = State::Inactive;
    m_historyIdSeed = 1;   // 历史 id 从 1 起(0 = 没有 id)
    m_currentRound = -1;
    m_isActive = false;
    m_inTransaction = false;
    m_transactionRequests.clear();

    m_error.clear();
    m_errorCode = AgentError::None;  // 未设置错误时为 None
    cancelNetJitterRetry();
    m_netJitterAttempt = 0;
    m_replyHistory = std::shared_ptr<LLMHistory>();
    m_thinkingHistory.reset();

    m_context.clear();  // 清空对话历史与累计 usage
    m_requests.clear();
    m_pendingRequests.clear();

    // 循环检测按"一次 request 驱动的连续工作"计 —— 新任务从空窗口开始。
    m_loopDetector.reset();
    m_textLoop.reset();
    m_pendingCalls.clear();
    m_pendingToolTiming.clear();
    m_toolStats.clear();   // 新任务从空统计开始
    m_maxRoundWrapFired = false;
}

const LLMContext* JZAgent::context() const
{
    return &m_context;
}

bool JZAgent::streamEnabled() const
{
    return m_streamEnabled;
}

void JZAgent::setStreamEnabled(bool enabled)
{
    JZ_ASSERT(!m_isActive);
    m_streamEnabled = enabled;
}

void JZAgent::setThinkMode(ThinkMode mode)
{
    m_thinkMode = mode;
}

std::string JZAgent::readFile(std::string filepath)
{
    JZFile file;
    
    if (!file.open(filepath, "rt"))
        return std::string();

    std::string ret = str_fromUtf8(file.readAll());
    return ret;
}

// 裁掉首尾不完整的对话段。
// 大模型的硬性要求: 一条 assistant 若带 tool_calls, 后面必须紧跟对应的 tool 返回消息。
// 中途停止/保存很容易停在"assistant 有 tool_calls 但没有 tool 返回"的状态,
// 直接恢复会把不一致的历史发出去而被拒绝, 所以这里裁到自洽为止。
static void trimIncompleteHistory(LLMContext &ctx)
{
    while (!ctx.history.empty())
    {
        const auto &last = ctx.history.back();
        // 末尾 system 不应作为结尾
        if (last->role == LLMHistory::System)
        {
            ctx.history.pop_back();
            continue;
        }
        // assistant 的工具轮次必须 toolRequest/toolResponse 数量一致且都非空
        if (last->role == LLMHistory::Assistant && !last->toolRequest.empty() &&
            last->toolResponse.size() != last->toolRequest.size())
        {
            ctx.history.pop_back();
            continue;
        }
        break;
    }
}

LLMContext JZAgent::saveContext() const
{
    LLMContext ctx;
    ctx.history = m_context.history;   // 浅拷贝: 消息对象与原历史共享, 调用方只读使用
    trimIncompleteHistory(ctx);
    ctx.recalcUsage();
    return ctx;
}

void JZAgent::loadContext(const LLMContext &ctx)
{
    // 浅拷贝: 消息对象与传入的 ctx 共享, 双方都按只读使用
    m_context.history = ctx.history;

    // 与 saveContext 对称: 载入后同样裁到自洽, 防止脏存档把不一致的历史发给大模型
    trimIncompleteHistory(m_context);
    m_context.recalcUsage();

    // 续聊 / 重启恢复: 把 id 发号器抬到历史最大值 + 1, 新消息不会和旧 id 撞车
    int64_t max_id = 0;
    for (const auto &h : m_context.history)
    {
        if (h && h->id >= max_id)
            max_id = h->id + 1;
    }
    m_historyIdSeed = max_id;
}

bool JZAgent::init(JZAgentConfig config)
{
    if (config.maxToken < 4000)
    {
        jzWarning() << "JZAgentConfig 上下文窗口太小, 至少需要4000";
        return false;
    }

    m_config = config;
    m_loopDetector.setConfig(m_config.loopDetect);
    m_textLoop.setConfig(m_config.loopDetect);

    std::string system_root = readFile(m_config.rootPath + "/AGENTS.md");
    if (!system_root.empty())
    {
        m_systemPrompt = system_root;
        if (m_systemPrompt.size() == 0 || m_systemPrompt.back() != '\n')
            m_systemPrompt.append("\n");
    }
    else
    {
        m_systemPrompt = "你是一个人助理,请友好的回答问题,并协助用户完成任务.";
    }

    // skills 只从 .jzagent 下读: 先项目 `<root>/.jzagent/skills`, 再全局 `<...>/.jzagent/skills`
    // —— 全局**总是加载**, 只补项目没有的。旧的 `<root>/skills` 不再读。
    // ⚠ 以前这段在 AGENTS.md 存在时才跑: 没有 AGENTS.md 的项目会连 skill 一起丢掉。
    loadSkillsFromDir(m_config.rootPath + "/.jzagent/skills");
    for (const auto &dir : m_config.globalSkillsDirs)
        loadSkillsFromDir(dir);

    return true;
}

// 加载一个 skills 目录(下一级每个子目录一个 skill, 入口 skill.md)。
// 同名 skill 已存在就跳过 —— 调用顺序决定优先级: 项目 > 全局。
void JZAgent::loadSkillsFromDir(const std::string &dir)
{
    JZDir skills_dir(dir);
    if (!skills_dir.exists())
        return;
    std::vector<JZFileInfo> file_list =
        skills_dir.entryInfoList(JZDir::Dirs | JZDir::NoDotAndDotDot, JZDir::SortName);
    for (const auto &file_info : file_list)
    {
        const std::string name = file_info.fileName();
        if (skill(name))
            continue;                       // 项目里已有同名: 全局的不覆盖
        auto ret = loadSkill(name, file_info.filePath() + "/skill.md");
        if (!ret.isOk())
        {
            jzWarning() << "JZAgent: skip skill \"" << name << "\" : " << ret.errorMessage();
            continue;
        }
        m_skills.push_back(ret.value());
    }
}

std::vector<std::string> JZAgent::skillNames() const
{
    std::vector<std::string> names;
    for (const auto &s : m_skills)
        names.push_back(s.name);
    return names;
}

std::vector<std::string> JZAgent::toolNames() const
{
    std::vector<std::string> names;
    if (m_skills.size() > 0)
        names.push_back(m_readSkill->toolName());
    for (const auto &tool : m_tools)
        names.push_back(tool->toolDefine().name);
    return names;
}

std::string JZAgent::systemPrompt()
{
    return m_systemPrompt;
}

bool JZAgent::rejectWhileActive(const char *what) const
{
    if (m_state != State::Inactive)
    {
        jzWarning() << "JZAgent: 修改" << what
                    << "被拒绝: agent 当前不处于 Inactive(已开始或结束过对话),"
                    << " 运行期改动会破坏当前会话的 KV 前缀缓存;"
                    << " 如需修改请先 init()/clear() 重置状态。";
        return true;
    }
    return false;
}

// 非 Inactive 时修改 system prompt 会改变请求前缀, 拒绝以保证前缀缓存稳定
void JZAgent::setSystemPrompt(std::string prompt)
{
    if (rejectWhileActive("system prompt"))
        return;

    m_systemPrompt = prompt;
}

std::string JZAgent::dumpToolsPrompt()
{
    std::string tools_propmpt;
    for (const auto& tool : m_tools)
    {
        tools_propmpt += tool->toolDefine().name + ": " + tool->toolDefine().description + "\n";
    }
    return tools_propmpt;
}

std::string JZAgent::dumpSystemPrompt()
{
    return m_systemPrompt + buildSkillSummary();
}

bool JZAgent::rejectWhileRunning(const char *what) const
{
    if (m_inTransaction)
        return false;   // 事务期内只入队, 提交点是 commit()
    if (!m_isActive && m_state != State::WaitingReply)
        return false;

    jzWarning() << "JZAgent: 提交" << what
                << "被拒绝: agent 正在运行中(一轮对话尚未结束), 运行期不允许提交;"
                << " 请先 stop() 或等 sigFinished 后再提交。";
    return true;
}

void JZAgent::transaction()
{
    m_inTransaction = true;
    m_transactionRequests.clear();   // 开启新的一批
}

void JZAgent::commit()
{
    // 先结束事务再判定: 否则 rejectWhileRunning 会因为"事务期只入队"而放行
    m_inTransaction = false;

    // commit() 才是事务批次的真正提交点, 与 request() 同规矩: 运行中不允许提交,
    // 报警并丢弃这批(不搬进 m_requests 缓存起来), 请先 stop() 或等 sigFinished 后再提交。
    if (rejectWhileRunning("事务批次"))
    {
        m_transactionRequests.clear();
        return;
    }

    // 整批搬到常规队列末尾(保持事务内的先后顺序), 由 llmLoop 合并成一次请求发出
    for (const auto &req : m_transactionRequests)
        m_requests.push_back(req);
    m_transactionRequests.clear();
    llmLoop();
}

// 入队: 事务期进事务队列(不触发发送), 否则进常规队列并立即驱动 llmLoop
void JZAgent::pushRequest(const JZAgentRequestPtr &req)
{
    if (m_inTransaction)
    {
        m_transactionRequests.push_back(req);
        return;
    }

    m_requests.push_back(req);
    llmLoop();
}

void JZAgent::systemRequest(std::string sys_prompt)
{
    if (rejectWhileRunning("system 消息"))
        return;

    JZAgentRequestPtr req = makeAgentParam(JZAgentRequest::SystemPrompt);
    req->systemPrompt = sys_prompt;
    pushRequest(req);
}

void JZAgent::request(std::string user_prompt)
{
    if (rejectWhileRunning("user 消息"))
        return;

    if (!m_isActive)
    {
        m_isActive = true;
        m_currentRound = 0;
        m_errorCode = AgentError::None;   // 新一轮请求: 清掉上一轮残留错误态, 否则 llmError 会静默 return
        m_error.clear();
    }

    JZAgentRequestPtr req = makeAgentParam(JZAgentRequest::UserPrompt);
    req->userPrompt = user_prompt;
    pushRequest(req);
}

void JZAgent::request(const std::string &text, const std::string &image_url)
{
    requestWithImages(text, { image_url });
}

void JZAgent::request(const std::string &text, const JZByteArray &image_base64)
{
    requestWithImages(text, { makeImageDataUrl(image_base64) });
}

void JZAgent::request(const std::string &text, const std::vector<std::string> &image_urls)
{
    requestWithImages(text, image_urls);
}

void JZAgent::requestWithImages(const std::string &text, const std::vector<std::string> &images)
{
    if (rejectWhileRunning("user 消息"))
        return;

    if (!m_isActive)
    {
        m_isActive = true;
        m_currentRound = 0;
        m_errorCode = AgentError::None;   // 新一轮请求: 清掉上一轮残留错误态, 否则 llmError 会静默 return
        m_error.clear();
    }

    JZAgentRequestPtr req = makeAgentParam(JZAgentRequest::UserPrompt);
    req->userPrompt = text;
    req->images = images;
    pushRequest(req);
}

// 运行期 pending 用户消息: 不打断当前轮, 在下一个自然提交点(工具调用完成 / LLM 回复完成)
// 由 llmLoop 并入常规队列一起提交。空闲时等价普通 request()。
void JZAgent::addPendingRequest(const std::string &user_prompt)
{
    // pending 专指"运行期排队"的消息: 空闲时没有当前轮可并, 该用 request() 提交。
    if (!m_isActive && m_state != State::WaitingReply)
    {
        jzWarning() << "JZAgent: addPendingRequest 空闲时没有当前轮, 请用 request() 提交";
        return;
    }
    JZAgentRequestPtr req = makeAgentParam(JZAgentRequest::UserPrompt);
    req->userPrompt = user_prompt;
    m_pendingRequests.push_back(req);
    llmLoop();                  // 活跃时 llmLoop 会因在途/工具未齐而早退, 无副作用
}

void JZAgent::addPendingRequest(const std::string &text, const std::vector<std::string> &image_urls)
{
    if (!m_isActive && m_state != State::WaitingReply)
    {
        jzWarning() << "JZAgent: addPendingRequest 空闲时没有当前轮, 请用 request() 提交";
        return;
    }
    JZAgentRequestPtr req = makeAgentParam(JZAgentRequest::UserPrompt);
    req->userPrompt = text;
    req->images = image_urls;
    m_pendingRequests.push_back(req);
    llmLoop();
}

const std::vector<JZAgentRequestPtr> &JZAgent::requestList() const
{
    return m_requests;
}

void JZAgent::clearRequestList()
{
    m_requests.clear();
}

void JZAgent::compressHistory()
{
    startCompressHistory();
}

const char *JZAgent::agentErrorName(AgentError e)
{
    switch (e)
    {
    case None:            return "none";
    case NoError:         return "none";
    case ConnectError:    return "connect";
    case HttpError:       return "http";
    case TimeOutError:    return "timeout";
    case ToolCallError:   return "tool";
    case UserCancelError: return "cancel";
    case MaxRoundError:   return "maxRound";
    case MaxTokenError:   return "maxToken";
    case LoopError:       return "loop";
    case CustomError:     return "custom";
    }
    return "none";
}

void JZAgent::pushErrorHistory(AgentError code, const std::string &reason)
{
    if (m_errorCode != AgentError::None)   // 一轮只记一条
        return;
    m_errorCode = code;
    m_error = reason;
    auto h = std::make_shared<LLMHistory>();
    h->role = LLMHistory::Error;
    h->content = reason;
    h->error = agentErrorName(code);
    h->at = jzAgentNowMs();
    pushHistory(h);        // 只发 sigLLMHistory: 服务端据此重建/判终态
}

void JZAgent::abortRun()
{
    // 硬中止: 关掉在途请求, 不记历史、不发信号。
    cancelNetJitterRetry();
    llmEnd(false);
}

void JZAgent::stop(AgentError code, const std::string &reason)
{
    // 外部停止和内部错误走同一条路: 记历史 + sigError + llmEnd(sigFinished)。
    // 不想被通知的调用方(如验证阶段)自己屏蔽回调。
    cancelNetJitterRetry();
    llmError(code, reason);
}

void JZAgent::cancel(const std::string &reason)
{
    stop(UserCancelError, reason.empty() ? std::string("user cancel") : reason);
}

std::string JZAgent::errorString()
{
    return m_error;
}

JZResult<SkillDefine> JZAgent::loadSkill(std::string skill_name, const std::string& skill_path)
{
    // 1. 打开并读取文件（RAII 自动关闭，无需手动 close）
    JZFile file;
    if (!file.open(skill_path, "rt"))
    {
        return JZResult<SkillDefine>::Error("Failed to open skill file: " + skill_path);
    }

    JZTextStream stream(&file);
    std::string context = stream.readAll();
    // file 会自动关闭，无需手动调用

    // 2. 初始化 SkillDefine
    SkillDefine def;
    def.name = std::move(skill_name);

    // 去掉 YAML 值两侧的成对引号（"" 或 ''）
    auto stripQuotes = [](const std::string &s) -> std::string
    {
        if (s.size() >= 2 &&
            ((s.front() == '"' && s.back() == '"') ||
             (s.front() == '\'' && s.back() == '\'')))
        {
            return str_trimmed(s.substr(1, s.size() - 2));
        }
        return s;
    };

    // 3. 技能文件统一采用标准格式：YAML front matter 包裹的 Markdown
    //    （如 .jzagent/skills/<name>/skill.md）。首行与闭合行均为 "---"，
    //    name / description 取自头部，闭合 "---" 之后的正文整体作为 usage。
    int first_line_end = str_indexOf(context, "\n", 0);
    std::string first_line = str_trimmed(first_line_end == -1 ? context : context.substr(0, first_line_end));
    if (first_line != "---")
    {
        return JZResult<SkillDefine>::Error(
            "Skill format error: file must start with '---' front matter: " + skill_path);
    }

    // 4. 逐行扫描 front matter，收集 name / description 并定位闭合行
    std::string fm_name, fm_desc;
    int body_start = -1;
    int line_start = (first_line_end == -1) ? (int)context.size() : first_line_end + 1;
    while (line_start < (int)context.size())
    {
        int line_end = str_indexOf(context, "\n", line_start);
        if (line_end == -1)
            line_end = (int)context.size();

        std::string line = str_trimmed(context.substr(line_start, line_end - line_start));
        if (line == "---")
        {
            body_start = line_end + 1;  // 闭合行之后的正文起点
            break;
        }

        if (str_startsWith(line, "name:"))
            fm_name = str_trimmed(line.substr(5));
        else if (str_startsWith(line, "description:"))
            fm_desc = str_trimmed(line.substr(12));

        line_start = line_end + 1;
    }

    if (body_start == -1)
    {
        return JZResult<SkillDefine>::Error("Skill format error: unclosed '---' front matter: " + skill_path);
    }

    // 5. name 优先取 front matter（缺省用入参）；description -> tips；正文 -> usage
    if (!fm_name.empty())
        def.name = stripQuotes(fm_name);
    def.tips = stripQuotes(fm_desc);
    def.usage = str_trimmed(context.substr(body_start));

    if (def.tips.empty())
    {
        return JZResult<SkillDefine>::Error("Skill format error: missing or invalid 'description' in front matter");
    }
    if (def.usage.empty())
    {
        return JZResult<SkillDefine>::Error("Skill format error: missing or invalid skill body");
    }

    // 6. 返回成功结果
    return JZResult<SkillDefine>::Ok(std::move(def));
}

std::string JZAgent::buildSkillSummary() const
{
    if (m_skills.size() == 0)
        return std::string();

    std::string summary = "\n## 技能列表\n";
    for (const auto& skill : m_skills)
    {
        // 拼接技能摘要（C++ string 拼接，无缓冲区溢出风险）
        summary += skill.name + ": " + skill.tips + "\n";
    }
    summary += "使用skill前先用read_skill读取技能详情";
    return summary;
}

Json::Value JZAgent::buildContext() const
{
    Json::Value messages(Json::arrayValue);

    // 添加 system 角色的消息
    Json::Value system_message;
    system_message["role"] = "system";
    system_message["content"] = m_systemPrompt + buildSkillSummary();
    messages.append(system_message);

    // 只发"最后一条上下文起点/摘要之后"的活跃部分: 历史里保留完整记录(含被压缩掉的旧消息)
    // 用于界面/持久化, 但发给模型的上下文只取该起点之后, 既控制 token 又稳定前缀 KV 缓存
    // (压缩摘要始终追加在历史末尾, 其之前的历史不动, 故前缀与压缩前完全一致, 缓存可复用)。
    size_t start = 0;
    for (size_t i = start; i < m_context.history.size(); i++)
    {
        const auto &h = m_context.history[i];
        if (!h)
            continue;
        // role=thinking / error 是纯存档消息(只给界面/重建聊天记录看), 不发给模型
        if (h->role == LLMHistory::Thinking || h->role == LLMHistory::Error)
            continue;

        // assistant 的工具轮次: history 里请求/结果配对存一条, 发给模型时展开成
        // OpenAI 形状: assistant(tool_calls) + N 条 role=tool(tool_call_id/content)。
        const bool toolRound = h->role == LLMHistory::Assistant && !h->toolRequest.empty();
        Json::Value history_msg = h->toJson();
        history_msg.removeMember("id");
        history_msg.removeMember("kind");
        history_msg.removeMember("at");
        history_msg.removeMember("tool_response");
        history_msg.removeMember("usage");   // 单轮用量只进存档, 不发给模型
        messages.append(history_msg);
        if (toolRound)
        {
            for (size_t i = 0; i < h->toolRequest.size(); i++)
            {
                Json::Value toolMsg(Json::objectValue);
                toolMsg["role"] = "tool";
                toolMsg["tool_call_id"] = h->toolRequest[i].id;
                toolMsg["content"] = i < h->toolResponse.size() ? h->toolResponse[i].result : "";
                messages.append(toolMsg);
            }
        }
    }

    return messages;
}

// 完整 payload 的指纹: 历史或工具表一变它就变, 用来精确对账"这一轮到底发了什么"。
// ⚠ **工具必须一起算**: 模型看到的是 messages + tools 两段, 只有 messages 进指纹的话,
//   换了工具(白名单/权限档/节点/工具描述/技能)这一轮和上一轮在模型眼里已经不是同一份
//   payload 了, 却会被判成"一致" —— 那是漏检(2026-12-11 用户指出)。工具表按注册顺序
//   拼装, 同一条任务链上每轮完全一致, 所以不会引入假的不一致。
std::string JZAgent::contextHash() const
{
    Json::Value payload(Json::objectValue);
    payload["messages"] = buildContext();
    payload["tools"] = buildTools();
    return hashJsonCompact(payload);
}

// 构建大模型所需的工具JSON结构（逻辑不变，序列化函数已更新）
Json::Value JZAgent::buildTools() const
{
    Json::Value tools(Json::arrayValue);
    if (m_skills.size() > 0)
    {
        Json::Value tool_def;
        tool_def["type"] = "function";
        tool_def["function"] = m_readSkill->toolDefine().toJson();
        tools.append(tool_def);
    }
    
    for (const auto& tool : m_tools)
    {
        Json::Value tool_def;
        tool_def["type"] = "function";
        tool_def["function"] = tool->toolDefine().toJson();
        tools.append(tool_def);
    }

    return tools;
}

int JZAgent::windowTokens() const
{
    const auto &hist = m_context.history;

    int anchorPrompt = 0;            // 锚点那轮的实测 prompt(= 那一刻的上下文)
    size_t tailFrom = hist.size();   // 从这条开始是"锚点之后"的消息
    size_t anchorIndex = hist.size();
    for (size_t i = hist.size(); i > 0; i--)
    {
        const auto &h = hist[i - 1];
        if (h && h->usage.prompt_tokens > 0)
        {
            anchorPrompt = h->usage.prompt_tokens;
            anchorIndex = i - 1;
            tailFrom = i;
            break;
        }
    }

    int tokens = anchorPrompt;
    return tokens;
}

void JZAgent::llmRequest()
{
    m_errorCode = AgentError::None;
    m_error.clear();
    cancelNetJitterRetry();
    if (!m_netJitterInRetry)
        m_netJitterAttempt = 0;   // 内部"继续完成任务"重试请求不清零重试计数
    m_currentRound++;
    if (m_config.maxRounds != -1 && m_currentRound > m_config.maxRounds)
    {
        if (m_config.maxRoundPolicy == JZAgentConfig::MaxRoundError)
        {
            llmError(MaxRoundError,
                     "LLM 执行轮数已达上限(" + std::to_string(m_config.maxRounds) + " 轮),任务停止");
            return;
        }
        // WrapUp: 与群聊超时收尾同款 —— 禁工具 + 注入"总结状态立刻返回"的 user 消息,
        // 让模型在这一轮正常收尾, 不报失败。只触发一次; 之后放宽轮次上限让收尾轮跑完
        // (工具已禁, 模型只会给文本, 不会继续循环)。
        if (!m_maxRoundWrapFired)
        {
            m_maxRoundWrapFired = true;
            const std::string reason =
                "已达执行轮数上限(" + std::to_string(m_config.maxRounds) + " 轮)";
            jzWarning() << "JZAgent: " << reason << ", 转总结收尾";
            disableToolCall(reason);
            const std::string prompt = m_config.maxRoundWrapUpPrompt.empty()
                ? std::string("执行时间过长，已停止调用工具。请简单总结当前任务状态、已完成的步骤与下一步计划，立即返回，不要再调用工具。")
                : m_config.maxRoundWrapUpPrompt;
            // 与 addPendingRequest 同样的"下一轮并入"语义, 但这里在 llmRequest 内部,
            // 直接调 addPendingRequest 会重入 llmLoop 再发一条请求 —— 只入队, 不驱动。
            // 在途回复回来后的 llmLoop 会把它并入历史, 模型据此收尾。
            JZAgentRequestPtr wrapReq = makeAgentParam(JZAgentRequest::UserPrompt);
            wrapReq->userPrompt = prompt;
            wrapReq->kind = LLMHistory::Hidden;   // 内部注入的收尾指令: 存档+发模型, 不进界面
            m_requests.push_back(wrapReq);
        }
    }

    // 每次请求重新累积（流式与非流式统一）
    m_replyHistory = std::shared_ptr<LLMHistory>();
    m_thinkingHistory.reset();   // 新的一轮重新攒思考(上一轮的已在收尾时落成历史)    

    // 设置 model 字段
    Json::Value request_body;
    request_body["model"] = m_config.modelName;
    if (m_streamEnabled)
    {
        request_body["stream"] = true;  // <-- 开启流式输出
        // 流式下默认不返回 usage，需显式要求，否则 token 统计恒为 0
        request_body["stream_options"]["include_usage"] = true;
    }

    // 构建消息上下文
    Json::Value messages = buildContext();
    request_body["messages"] = messages;
    // 上下文指纹: 精确到本轮 payload(system + 本代历史 + 工具表), 随 context_history 回传给 server。
    // 两者都写日志: 排查"缓存没命中/提示词被改"时直接比对相邻两轮即可。
    m_lastContextHash = contextHash();
    jzInfo().noquote() << "LLM[round " << m_currentRound << "] contextHash=" << m_lastContextHash.c_str()
                       << " messages=" << (int)messages.size()
                       << " systemBytes=" << (int)(m_systemPrompt.size() + buildSkillSummary().size());

    // 如果有注册工具，添加 tools 参数
    if (!m_tools.empty())
    {
        Json::Value tools = buildTools();
        request_body["tools"] = tools;
        request_body["tool_choice"] = "auto";
    }

    // 思考开关(三态): Auto 什么都不发 —— 由端点默认值决定, 对 OpenAI / Azure 这类
    // 严格校验的服务端最友好(它们不认 chat_template_kwargs, 发过去就是 400);
    // On/Off 才显式发 enable_thinking。见 JZAgent.h 的 ThinkMode。
    if (m_thinkMode != ThinkMode::Auto)
    {
        Json::Value chat_template_kwargs(Json::objectValue);
        chat_template_kwargs["enable_thinking"] = (m_thinkMode == ThinkMode::On);
        request_body["chat_template_kwargs"] = chat_template_kwargs;
    }
    // 调用方自定义字段(各家私有参数)最后合并, 允许覆盖上面的默认值
    if (m_config.extraBody.isObject())
    {
        for (const std::string &key : m_config.extraBody.getMemberNames())
            request_body[key] = m_config.extraBody[key];
    }

    JZNetworkRequest req;
    req.setUrl(JZUrl(m_config.modelUrl));
    req.setHeader(JZNetworkRequest::ContentTypeHeader, "application/json");
    req.setRawHeader("Authorization", "Bearer " + m_config.modelToken);
    // 不复用连接: 每条请求带 Connection: close, 服务器收完即关, 客户端也不入池复用
    if (!m_config.reuseConnection)
        req.setHeader(JZNetworkRequest::ConnectionHeader, "close");

    Json::FastWriter write;
    std::string json_str = write.write(request_body);

    JZByteArray req_buffer = str_toUtf8(json_str);
    m_llmReply = m_net->post(req, req_buffer);
    m_state = WaitingReply;   // 请求已发出：等待 LLM/工具响应（流式与非流式统一）
    connect(&m_llmReply->sigFinished, this, &JZAgent::onLLMRequest);
    if (m_streamEnabled)
    {
        // 流式响应走分块(SSE)：实时读取增量
        connect(&m_llmReply->sigReadyRead, this, &JZAgent::onLLMStreamReadyRead);
    }

    m_llmReply->setTimeOut(m_config.netTimeout);
    m_llmReqInfo = LLMRequstInfo();   // 每轮请求独立打点(出错/中止路径未必走到 onLLMRequest 的清零)
    m_llmReqInfo.requestTime = JZPlatform::getTickCountMs();
}

// 网络抖动重试(原 cliTask 自动重试逻辑的 agent 内版本):
//   连接失败/超时不能原样重发请求体(期间可能已调过工具/改过文件/上下文变了),
//   而是按旧文案提交一条"继续完成任务"的新提示, 让模型从中断处接着干;
//   多次仍失败才返回 false, 由 onLLMRequest 按原错误上报给调用方(cliTask 还有自己的重试预算)。
bool JZAgent::scheduleNetJitterRetry(AgentError code, const std::string &err)
{
    if (m_netJitterAttempt >= kNetJitterRetries)
        return false;

    ++m_netJitterAttempt;
    // 与旧 llmError 一致: 记一条 error 历史 + 裁掉不完整尾部, 但不发 sigError(不算最终失败);
    // 半截内容本来就没进历史, 直接发"继续完成任务"即可。
    pushErrorHistory(code, err);
    m_pendingToolRound.reset();
    trimIncompleteHistory(m_context);
    llmEnd(false);

    std::string e = err.empty() ? std::string("(无错误信息)") : err;
    if (e.size() > 300)
        e = e.substr(0, 300) + "…";
    const std::string prompt = "上一次请求因错误中断: " + e + "\n"
        "这是一次自动重试, 请从中断处继续完成当前任务: 已经完成的部分不要重复做, "
        "已经确认的结论直接沿用; 若任务其实已经完成, 直接给出最终结论即可。";

    const int gen = ++m_netJitterGen;
    jzWarning().noquote() << "JZAgent: 网络抖动(" << agentErrorName(code) << "), " << kNetJitterDelayMs
        << "ms 后发送继续任务提示(第 " << m_netJitterAttempt << "/" << kNetJitterRetries << " 次重试)";
    auto fire = [this, gen, prompt]()
    {
        if (gen != m_netJitterGen)
            return;
        m_netJitterInRetry = true;
        request(prompt);   // 走正常请求路径: 新消息 + 当前上下文(含已发生的工具结果)
        m_netJitterInRetry = false;
    };
    if (kNetJitterDelayMs > 0)
        JZTimer::singleShot(kNetJitterDelayMs, this, fire);
    else
        fire();
    return true;
}

void JZAgent::cancelNetJitterRetry()
{
    ++m_netJitterGen;   // 作废已排上的延时重试
}

JZAgentTool* JZAgent::getTool(const std::string &name)
{
    // read_skill 不在 m_tools 里: 它有 skill 时才对外声明(buildTools), 这里按同一口径解析调用
    if (m_skills.size() > 0 && name == m_readSkill->toolName())
        return m_readSkill;

    for (int i = 0; i < m_tools.size(); i++)
    {
        if (m_tools[i]->toolName() == name)
            return m_tools[i];
    }

    return nullptr;
}

void JZAgent::processToolCall(ToolCall& tool_call)
{
    sigToolCall.emit(tool_call);

    // 计时必须在调用工具前记: 工具不存在/参数解析失败都会同步回调 onToolCallResult。
    ToolTiming timing;
    timing.name = tool_call.function_name;
    timing.startMs = JZPlatform::getTickCountMs();
    m_pendingToolTiming[tool_call.id] = timing;

    // 先记下"这一步调用了什么" —— 结果要等工具返回才知道, 而工具可能同步回调
    // (工具不存在/参数解析失败都是同步 onToolCallResult), 所以必须在调用之前记。
    {
        PendingCall call;
        call.name = tool_call.function_name;
        call.args = tool_call.function_args;
        m_pendingCalls[tool_call.id] = call;
    }

    JZAgentTool *tool = getTool(tool_call.function_name);
    if (!tool)
    {
        ToolCallResult response;
        response.id = tool_call.id;
        response.isOk = false;
        response.result = "没有这个tool:" + tool_call.function_name;
        onToolCallResult(response);
        return;
    }

    Json::Value param;
    Json::Reader reader;
    if (!reader.parse(tool_call.function_args, param))
    {
        ToolCallResult response;
        response.id = tool_call.id;
        response.isOk = false;
        response.result = "解析json失败: " + reader.getFormattedErrorMessages();
        onToolCallResult(response);
        return;
    }

    tool_call.params = param;
    // 统一接口：把已解析的参数交给工具，工具通过 sigResult 回传结果
    m_pendingTools[tool_call.id] = tool;
    tool->call(tool_call);
}

// LLMHistory
std::string LLMHistory::roleToString(Role r)
{
    switch (r)
    {
    case User:       return "user";
    case Assistant:  return "assistant";
    case System:     return "system";
    case Thinking:   return "thinking";
    case Error:      return "error";
    }
    JZ_UNREACHABLE();
    return "";
}

bool LLMHistory::parseRole(const Json::Value& root)
{
    std::string role_str = root["role"].asString();
    if (role_str == "user")
        role = User;
    else if (role_str == "assistant")
        role = Assistant;
    else if (role_str == "system")
        role = System;
    else if (role_str == "thinking")
        role = Thinking;
    else if (role_str == "error")
        role = Error;
    else
        return false;
    return true;
}

std::string LLMHistory::kindToString(Kind k)
{
    switch (k)
    {
    case Message:      return "message";
    case ContextStart: return "context_start";
    case Summary:      return "summary";
    case Hidden:       return "hidden";
    }
    JZ_UNREACHABLE();
    return "";
}

// 容错解析：取值不认识一律按"普通消息"处理，不让坏数据把整段存档废掉。
// 兼容旧写法：这个枚举改过几次名(conversation_start / 更早的布尔键 auto_added)，
// 都认，免得中途改名的存档读不出来。
void LLMHistory::parseKind(const Json::Value& root)
{
    if (root.isMember("kind"))
    {
        std::string s = root["kind"].asString();
        if (s == "context_start" || s == "conversation_start")
            kind = ContextStart;
        else if (s == "summary")
            kind = Summary;
        else if (s == "hidden")
            kind = Hidden;
        else
            kind = Message;
        return;
    }
    // 旧的 auto_added=true 语义就是"压缩摘要"
    kind = root.get("auto_added", false).asBool() ? Summary : Message;
}

Json::Value JZAgentTokenUsage::toJson() const
{
    Json::Value u(Json::objectValue);
    u["prompt_tokens"] = prompt_tokens;
    u["completion_tokens"] = completion_tokens;
    u["total_tokens"] = total_tokens;
    u["cached_tokens"] = cached_tokens;
    u["prompt_ms"] = prompt_ms;
    u["predicted_ms"] = predicted_ms;
    u["pred_ms"] = predicted_ms;          // 兼容已有的 task_end 字段名
    u["draft_tokens"] = draft_tokens;
    u["draft_accepted_tokens"] = draft_accepted_tokens;
    // 本地打点的请求计时(本轮)
    u["first_ms"] = firstMs;
    u["total_ms"] = totalMs;
    return u;
}

void JZAgentTokenUsage::fromJson(const Json::Value& u)
{
    if (!u.isObject())
        return;
    prompt_tokens = u.get("prompt_tokens", 0).asInt();
    completion_tokens = u.get("completion_tokens", 0).asInt();
    total_tokens = u.get("total_tokens", 0).asInt();
    cached_tokens = u.get("cached_tokens", 0).asInt();
    prompt_ms = u.get("prompt_ms", 0.0).asDouble();
    predicted_ms = u.isMember("predicted_ms") ? u["predicted_ms"].asDouble()
                                              : u.get("pred_ms", 0.0).asDouble();
    draft_tokens = u.get("draft_tokens", 0).asInt();
    draft_accepted_tokens = u.get("draft_accepted_tokens", 0).asInt();
    firstMs = u.get("first_ms", 0.0).asDouble();
    totalMs = u.get("total_ms", 0.0).asDouble();
}

void JZAgentTokenUsageTotal::add(const JZAgentTokenUsage& u)
{
    prompt_tokens += u.prompt_tokens;
    completion_tokens += u.completion_tokens;
    total_tokens += u.total_tokens;
    cached_tokens += u.cached_tokens;
    prompt_ms += u.prompt_ms;
    predicted_ms += u.predicted_ms;
    draft_tokens += u.draft_tokens;
    draft_accepted_tokens += u.draft_accepted_tokens;
    // 本地打点: 有值才算一轮(0 = 没拿到首包 / 没记到整体耗时)
    firstMs += u.firstMs;
    totalMs += u.totalMs;
    if (u.firstMs > 0)
        firstCount++;
    if (u.totalMs > 0)
        totalCount++;
}

Json::Value LLMHistory::toJson() const
{
    Json::Value history_msg;
    history_msg["role"] = roleToString(role);

    // 带图片时 content 必须是数组: [{type:text,...},{type:image_url,...}]
    // 不带图片时保持原来的字符串形式, 与单模态完全一致
    if (!images.empty())
    {
        Json::Value parts(Json::arrayValue);
        if (!content.empty())
        {
            Json::Value text_part(Json::objectValue);
            text_part["type"] = "text";
            text_part["text"] = content;
            parts.append(text_part);
        }
        for (const auto &url : images)
        {
            Json::Value image_part(Json::objectValue);
            image_part["type"] = "image_url";
            image_part["image_url"]["url"] = url;
            parts.append(image_part);
        }
        history_msg["content"] = parts;
    }
    else
    {
        history_msg["content"] = content;
    }

    // 处理 assistant 角色的 tool_calls 字段
    if (role == LLMHistory::Assistant && !toolRequest.empty())
    {
        Json::Value tool_calls_array(Json::arrayValue);
        for (const auto& tc : toolRequest)
            tool_calls_array.append(tc.toJson());
        history_msg["tool_calls"] = tool_calls_array;
    }

    // 工具轮次的请求/结果配对: 只落 assistant 一条, 不单独写 role=tool
    if (role == LLMHistory::Assistant && !toolRequest.empty())
    {
        Json::Value arr(Json::arrayValue);
        for (const auto &r : toolResponse)
            arr.append(r.toJson());
        history_msg["tool_response"] = arr;
    }

    // 错误的分类(cancel/custom/...): 界面据此区分"取消"与"失败", 不发给模型
    if (role == LLMHistory::Error && !error.empty())
        history_msg["error"] = error;

    // 单轮用量/请求计时: 只进 ctx 存档(让 history 成为用量的真源), 发模型前 buildContext() 剥掉
    if (usage.prompt_tokens > 0 || usage.completion_tokens > 0 || usage.cached_tokens > 0 ||
        usage.prompt_ms > 0 || usage.predicted_ms > 0 || usage.draft_tokens > 0 ||
        usage.firstMs > 0 || usage.totalMs > 0)
        history_msg["usage"] = usage.toJson();

    // 内部标记(消息性质), 发请求前会被移除, 见 buildContext()
    history_msg["kind"] = kindToString(kind);
    history_msg["id"] = (Json::Int64)id;
    // 展示用元数据: 落进 ctx 存档后, server 靠它把上下文历史重建回聊天记录。
    // 同样不发给模型, 见 buildContext()。
    // 思考/错误/取消各自是独立的一条历史(role=thinking / error / canceled, content 就是正文),
    // 不挂在 assistant 上。
    history_msg["at"] = (Json::Int64)at;
    return history_msg;
}

bool LLMHistory::fromJson(const Json::Value& root)
{
    if (!root.isObject())
        return false;

    content.clear();
    error.clear();
    images.clear();
    toolRequest.clear();
    toolResponse.clear();
    usage = JZAgentTokenUsage();
    at = 0;

    if (!parseRole(root))
        return false;

    // 单模态是字符串, 多模态是 content 数组
    const Json::Value &c = root["content"];
    if (c.isString())
    {
        content = c.asString();
    }
    else if (c.isArray())
    {
        for (const auto &part : c)
        {
            if (!part.isObject())
                continue;

            std::string type = part.get("type", "").asString();
            if (type == "text")
                content += part.get("text", "").asString();
            else if (type == "image_url")
                images.push_back(part["image_url"].get("url", "").asString());
        }
    }

    const Json::Value &tools = root["tool_calls"];
    if (tools.isArray())
    {
        for (const auto& t : tools)
        {
            ToolCall call;
            if (call.fromJson(t))
                toolRequest.push_back(call);
        }
    }
    const Json::Value &responses = root["tool_response"];
    if (responses.isArray())
    {
        for (const auto& r : responses)
        {
            ToolCallResult resp;
            if (resp.fromJson(r))
                toolResponse.push_back(resp);
        }
    }

    parseKind(root);

    // 单轮用量(见 toJson); 老记录无该字段就是全 0
    if (root.isMember("usage"))
        usage.fromJson(root["usage"]);

    // 展示用元数据(见 toJson)
    at = (int64_t)root.get("at", (Json::Int64)0).asInt64();
    id = (int64_t)root.get("id", (Json::Int64)0).asInt64();
    error = root.get("error", "").asString();
    
    return true;
}

// ---- usage 解析：OpenAI 标准写法与 llama.cpp 写法共用一条路径 ----
// llama.cpp 的计时对象(最早见 /completion，现在也随 OpenAI 兼容接口下发)：
//   {cache_n, prompt_n, prompt_ms, prompt_per_token_ms, prompt_per_second,
//    predicted_n, predicted_ms, predicted_per_token_ms, predicted_per_second,
//    draft_n, draft_n_accepted}
// 它可能挂在根级(与 usage 同级)，也可能整个就是 usage，故两边都认。
// ⚠ 只覆盖"源里确实出现"的字段：流式下两家都会分批下发(先 prompt 后 predicted)，
// 整段覆盖会把先前收到的值清零。速率字段不存，按 Σtoken/Σms 现算(见类内注释)。
void LLMHistory::mergeUsageJson(const Json::Value &src, JZAgentTokenUsage &usage)
{
    if (!src.isObject())
        return;

    auto has = [&src](const char *k) { return src.isMember(k) && !src[k].isNull(); };
    auto intOf = [&src](const char *k) { return src[k].asInt(); };

    // 缓存命中：OpenAI 放 prompt_tokens_details.cached_tokens，llama.cpp 用 cache_n
    // (更早的 /completion 是 tokens_cached)，三者都认。
    int cached = usage.cached_tokens;
    if (has("cached_tokens"))
        cached = intOf("cached_tokens");
    else if (has("cache_n"))
        cached = intOf("cache_n");
    else if (has("tokens_cached"))
        cached = intOf("tokens_cached");
    else if (src["prompt_tokens_details"].isObject())
        cached = src["prompt_tokens_details"].get("cached_tokens", cached).asInt();

    // 输入/输出：标准字段优先。llama.cpp 的 prompt_n 只数"本次实际评估的输入"，
    // 命中缓存的 cache_n 同样属于本次输入，两者相加才是完整输入。
    if (has("prompt_tokens"))
        usage.prompt_tokens = intOf("prompt_tokens");
    else if (has("prompt_n"))
        usage.prompt_tokens = intOf("prompt_n") + cached;

    if (has("completion_tokens"))
        usage.completion_tokens = intOf("completion_tokens");
    else if (has("predicted_n"))
        usage.completion_tokens = intOf("predicted_n");

    if (has("total_tokens"))
        usage.total_tokens = intOf("total_tokens");
    else if (has("prompt_tokens") || has("prompt_n") || has("completion_tokens") || has("predicted_n"))
        usage.total_tokens = usage.prompt_tokens + usage.completion_tokens;

    usage.cached_tokens = cached;

    // 计时：优先取内嵌 timings，没有就按"当前对象自己就是 timings"处理。
    // ⚠ 这里只解析 provider 响应体里的字段; firstMs/totalMs 是 JZAgent 本地打点的(单轮),
    //   流式分片每次都会调本函数 —— 绝不能在这里把它们清掉。
    const Json::Value &t = src["timings"].isObject() ? src["timings"] : src;
    if (t.isObject())
    {
        if (t.isMember("prompt_ms"))
            usage.prompt_ms = t["prompt_ms"].asDouble();
        if (t.isMember("predicted_ms"))
            usage.predicted_ms = t["predicted_ms"].asDouble();
        if (t.isMember("draft_n"))
            usage.draft_tokens = t["draft_n"].asInt();
        if (t.isMember("draft_n_accepted"))
            usage.draft_accepted_tokens = t["draft_n_accepted"].asInt();
    }
}

// 从响应根对象里取 usage：llama.cpp 把计时放根级 timings(与 usage 平级)，
// 这里并进来，后面(流式/非流式)就都走同一条解析路径。
static Json::Value extractUsageJson(const Json::Value &root)
{
    Json::Value usage = root["usage"];
    if (root["timings"].isObject())
        usage["timings"] = root["timings"];
    return usage;
}

// LLMContext
LLMContext::LLMContext()
{
}

void LLMContext::clear()
{
    history.clear();
    usage.clear();
}

void LLMContext::recalcUsage()
{
    usage.clear();
    for (const auto& h : history)
        usage.add(h->usage);
}

Json::Value LLMContext::toJson() const
{
    Json::Value root;

    Json::Value arr(Json::arrayValue);
    for (const auto& h : history)
        arr.append(h->toJson());
    root["history"] = arr;

    Json::Value u;
    u["prompt_tokens"] = usage.prompt_tokens;
    u["completion_tokens"] = usage.completion_tokens;
    u["total_tokens"] = usage.total_tokens;
    u["cached_tokens"] = usage.cached_tokens;
    // llama.cpp 计时(无则 0)，存档带回后速率仍可现算
    u["prompt_ms"] = usage.prompt_ms;
    u["predicted_ms"] = usage.predicted_ms;
    u["draft_n"] = usage.draft_tokens;
    u["draft_n_accepted"] = usage.draft_accepted_tokens;
    // 本地打点的汇总(Σ 与轮数, 均值现算)
    u["first_ms"] = usage.firstMs;
    u["first_count"] = usage.firstCount;
    u["total_ms"] = usage.totalMs;
    u["total_count"] = usage.totalCount;
    root["usage"] = u;

    return root;
}

bool LLMContext::fromJson(const Json::Value& root)
{
    if (!root.isObject())
        return false;

    clear();

    // token
    auto& u = root["usage"];
    usage.prompt_tokens = u.get("prompt_tokens", 0).asInt();
    usage.completion_tokens = u.get("completion_tokens", 0).asInt();
    usage.total_tokens = u.get("total_tokens", 0).asInt();
    usage.cached_tokens = u.get("cached_tokens", 0).asInt();
    usage.prompt_ms = u.get("prompt_ms", 0.0).asDouble();
    usage.predicted_ms = u.get("predicted_ms", 0.0).asDouble();
    usage.draft_tokens = u.get("draft_n", 0).asInt();
    usage.draft_accepted_tokens = u.get("draft_n_accepted", 0).asInt();
    usage.firstMs = u.get("first_ms", 0.0).asDouble();
    usage.firstCount = u.get("first_count", 0).asInt();
    usage.totalMs = u.get("total_ms", 0.0).asDouble();
    usage.totalCount = u.get("total_count", 0).asInt();

    // history → 直接复用 fromJson
    auto& hist = root["history"];
    if (hist.isArray())
    {
        for (const auto& item : hist)
        {
            auto h = std::make_shared<LLMHistory>();
            h->fromJson(item);
            history.push_back(h);
        }
    }
    return true;
}

// JZAgentRequest
JZAgentRequest::JZAgentRequest(Type param_type, int param_id)
{
    type = param_type;
    id = param_id;
}

JZAgentRequestPtr JZAgent::makeAgentParam(JZAgentRequest::Type param_type)
{
    JZAgentRequestPtr req = std::make_shared<JZAgentRequest>(param_type, m_paramIdGen++);
    if (param_type == JZAgentRequest::UserPrompt && m_requestHidden)
        req->kind = LLMHistory::Hidden;
    return req;
}

void JZAgent::addTool(JZAgentTool *tool)
{
    if (rejectWhileActive("tool"))
        return;

    JZ_ASSERT(tool->parent() == nullptr);
    tool->setParent(this);
    connect(&tool->sigResult, this, &JZAgent::onToolCallResult);
    m_tools.push_back(tool);
}

bool JZAgent::removeTool(const std::string &name)
{
    if (rejectWhileActive("tool"))
        return false;

    for (auto it = m_tools.begin(); it != m_tools.end(); ++it)
    {
        if ((*it)->toolName() != name)
            continue;
        JZAgentTool *tool = *it;
        m_tools.erase(it);
        // 不能直接 delete: 调用点可能在信号回调里; deleteLater 交给事件循环收尾。
        tool->deleteLater();
        return true;
    }
    return false;
}

void JZAgent::addMcp(JZMcpClient *client)
{
    if (rejectWhileActive("mcp tool"))
        return;

    JZ_ASSERT(client->parent() == nullptr);
    // MCP 客户端是异步连接: 未就绪时 tools() 为空, 登记不到任何远端工具。
    // 使用方应在 sigReady 之后再 addMcp。
    if (!client->isReady())
    {
        jzWarning() << "JZMcpClient 尚未就绪(连接与工具列表未完成), 没有远端工具可登记:"
                    << " 请先 startXxx() 并等待 sigReady 后再 addMcp";
    }
    // 客户端及其代理工具都归本 agent 所有
    client->setParent(this);
    connect(&client->sigDestroyed, this, &JZAgent::onMcpDestroyed);

    McpEntry entry;
    entry.client = client;
    for (auto *tool : client->tools())
    {
        if (getTool(tool->toolName()))
        {
            jzWarning() << "mcp tool name conflict, skipped:" << tool->toolName();
            continue;
        }

        // 工具归 client 所有, 这里只登记调用入口
        connect(&tool->sigResult, this, &JZAgent::onToolCallResult);
        m_tools.push_back(tool);
        entry.tools.push_back(tool);
    }
    m_mcpEntries.push_back(entry);
}

// client 被单独销毁时(其代理工具已随之析构), 把残留指针从工具表里摘掉。
// 注意: 此时不能再访问 client 的任何成员, 只能比对指针。
void JZAgent::onMcpDestroyed(JZObject *obj)
{
    for (auto it = m_mcpEntries.begin(); it != m_mcpEntries.end(); ++it)
    {
        if (it->client != obj)
            continue;

        for (auto *tool : it->tools)
        {
            for (auto ti = m_tools.begin(); ti != m_tools.end(); ++ti)
            {
                if (*ti == tool)
                {
                    m_tools.erase(ti);
                    break;
                }
            }
        }
        m_mcpEntries.erase(it);
        return;
    }
}

const JZAgentTool* JZAgent::tool(const std::string &name) const
{
    if (m_skills.size() > 0 && name == m_readSkill->toolName())
        return m_readSkill;

    for (int i = 0; i < m_tools.size(); i++)
    {
        if (m_tools[i]->toolName() == name)
            return m_tools[i];
    }
    return nullptr;
}

void JZAgent::onToolCallResult(const ToolCallResult &response)
{
    // 晚到/已补发终态的结果: 丢弃。否则入队 + llmLoop 会把已结束的对话重新跑起来。
    // 同步失败(processToolCall 里 tool 不存在/参数错)还没进 m_pendingTools, 但已登记 timing;
    // 工具被禁用时的合成结果没调工具, 但 id 已在 m_pendingToolRound 里登记。
    const bool known = m_pendingTools.find(response.id) != m_pendingTools.end() ||
                       m_pendingToolTiming.find(response.id) != m_pendingToolTiming.end() ||
                       (m_pendingToolRound && m_pendingToolRound->indexById.count(response.id) != 0);
    if (!known)
        return;

    // 工具耗时按工具名累加: 只算拿到结果的调用(取消/中止没回来的不计),
    // 结果 id 只会消费一次, 避免同步回调+外部补发重复计数。
    auto timingIt = m_pendingToolTiming.find(response.id);
    if (timingIt != m_pendingToolTiming.end())
    {
        int64_t ms = JZPlatform::getTickCountMs() - timingIt->second.startMs;
        if (ms < 0)
            ms = 0;
        JZAgentToolStat &stat = m_toolStats[timingIt->second.name];
        ++stat.count;
        stat.totalMs += ms;
        if (ms > stat.maxMs)
            stat.maxMs = ms;
        stat.lastMs = ms;
        m_pendingToolTiming.erase(timingIt);
    }

    auto it = m_pendingTools.find(response.id);
    if(it != m_pendingTools.end())
    {
        m_pendingTools.erase(it);
    }

    // 本轮已经因为错误/取消结束(llmError -> llmEnd, 含循环检测中止与 stop()):
    // 这个结果是上一轮的尾巴(工具晚回来/被 cancel 时的回调), 丢弃 —— 入队会驱动
    // llmLoop 把已经结束的对话重新跑起来。
    if (m_errorCode != AgentError::None)
    {
        m_pendingToolRound.reset();
        return;
    }

    // 循环检测: 命中即 llmError 中止本轮, 不把结果再喂回去(否则又驱动下一轮)
    if (checkToolLoop(response.id, response.result))
    {
        m_pendingToolRound.reset();
        return;
    }

    // 直接写入 assistant 的 toolResponse, 等这一轮所有工具结果到齐后整条入 history。
    if (m_pendingToolRound)
    {
        auto it = m_pendingToolRound->indexById.find(response.id);
        if (it == m_pendingToolRound->indexById.end() && response.id.empty()
                && m_pendingToolRound->results.size() == 1)
            it = m_pendingToolRound->indexById.begin();
        if (it != m_pendingToolRound->indexById.end() && it->second < m_pendingToolRound->results.size())
        {
            m_pendingToolRound->results[it->second] = response;
            m_pendingToolRound->received[it->second] = true;
        }
    }

    JZAgentRequestPtr req = makeAgentParam(JZAgentRequest::ToolCallResultPrompt);
    req->toolCallResult = response;
    m_requests.push_back(req);
    sigToolResult.emit(response);
    JZTimer::singleShot(0, this, [this]{
        llmLoop();
    });
}

// 登记一步工具调用并判定是否在原地打转。
//   返回 true = 已中止本轮(llmError 已发, 调用方直接 return)。
bool JZAgent::checkToolLoop(const std::string &toolId, const std::string &result)
{
    PendingCall call;
    auto it = m_pendingCalls.find(toolId);
    if (it != m_pendingCalls.end())
    {
        call = it->second;
        m_pendingCalls.erase(it);
    }
    if (call.name.empty())
        return false;

    // 轮询类工具(terminal_query / terminal_list ...)用放宽的阈值: 同参数反复查进度是正常用法
    const JZAgentTool *t = tool(call.name);
    JZToolLoopEvent ev = m_loopDetector.step(call.name, call.args, result, t && t->isPollTool());
    if (!ev.loop)
        return false;

    jzWarning() << "JZAgent: " << ev.message;
    llmError(LoopError, ev.message);   // -> sigError(LoopError) -> llmEnd
    return true;
}

void JZAgent::addSkill(const SkillDefine& tool)
{
    if (rejectWhileActive("skill"))
        return;

    m_skills.push_back(tool);
}

const SkillDefine* JZAgent::skill(const std::string& name)
{
    for (int i = 0; i < m_skills.size(); i++)
    {
        if (m_skills[i].name == name)
            return &m_skills[i];
    }
    return nullptr;
}

void JZAgent::llmError(AgentError error, std::string error_string)
{
    if (m_errorCode != AgentError::None)
        return;
    pushErrorHistory(error, error_string);   // 设置 m_errorCode/m_error 并记一条历史(只发 sigLLMHistory)
    sigError.emit(error_string);

    m_pendingToolRound.reset();          // assistant 还没入 history, 整批丢弃即可
    trimIncompleteHistory(m_context);   // 出错后裁掉不自洽的末尾, 避免下次把坏历史发出去
    llmEnd();
}

void JZAgent::llmEnd(bool notify)
{
    // 工具通知完整性: 结束时尚在途的工具调用, 先补一条终态结果给观察者
    // (JZAgentCliTask::onToolResult 据此推 tool_result, 网页 tool_call 才不会一直"等待结果")。
    // ⚠ 只 emit 信号, 不走 onToolCallResult —— 那会入队 ToolCallResultPrompt 并驱动 llmLoop。
    if (!m_pendingTools.empty())
    {
        std::vector<std::string> ids;
        ids.reserve(m_pendingTools.size());
        for (const auto &kv : m_pendingTools)
            ids.push_back(kv.first);
        for (const auto &id : ids)
        {
            ToolCallResult r;
            r.id = id;
            r.isOk = false;
            r.result = "工具调用已取消";
            sigToolResult.emit(r);
        }
    }

    auto tool_it = m_pendingTools.begin();
    while(tool_it != m_pendingTools.end())
    {
        tool_it->second->cancel(tool_it->first);
        tool_it++;
    }
    m_pendingTools.clear();

    if (m_llmReply)
    {
        auto reply = m_llmReply;
        m_llmReply = nullptr;
        reply->close();
        reply->deleteLater();
    }

    if (m_compressReply)
    {
        auto creply = m_compressReply;
        m_compressReply = nullptr;
        creply->close();
        creply->deleteLater();
    }

    m_currentRound = 0;
    m_isActive = false;
    m_inTransaction = false;
    m_maxRoundWrapFired = false; // 一次连续工作结束: 下一轮 request 重新判定轮数上限策略
    m_pendingRequests.clear();   // 本轮结束(成功/错误/停止): 未消费的 pending 一并丢弃

    // 一次连续工作结束(含被循环检测中止): 循环窗口清零, 下次 request 重新开始统计。
    // 同一个模型的同一个坏习惯不该跨任务累积 —— 新任务里重复调用同一个工具的前几次
    // 完全可能是正常的(比如"按上次的失败重新读一遍文件")。
    m_loopDetector.reset();
    m_textLoop.reset();
    m_pendingCalls.clear();
    m_pendingToolTiming.clear();   // 没回来的工具不计入耗时
    m_pendingToolRound.reset();

    m_state = State::Idle;
    if (notify)
        sigFinished.emit();
}

// 统一的响应增量处理
void JZAgent::processResponseDelta(const std::string &content,
                                   const std::string &thinking,
                                   const Json::Value &tool_calls,
                                   const Json::Value &usage)
{
    // 本轮已经结束(循环检测/解析错误等已 llmError -> llmEnd): 后面的分片不再累积
    if (m_errorCode != AgentError::None)
        return;

    // 单次回复对应唯一一条 assistant 历史，首次增量时创建
    if (!m_replyHistory)
    {
        m_replyHistory = std::make_shared<LLMHistory>();
        m_replyHistory->role = LLMHistory::Assistant;
    }
    LLMHistory& reply = *m_replyHistory;

    // 首包延迟: 本轮第一次拿到"有内容"的增量时打点(心跳/纯 usage 结尾包不算)。
    // requestTime 在 llmRequest() 发出请求时打点; 0 = 没发过请求, 不记。
    // firstMs==0 兼作"本轮已记过"的闸门 —— 同一轮后续分片不再覆盖。
    if (reply.usage.firstMs == 0 && m_llmReqInfo.requestTime > 0 &&
        (!content.empty() || !thinking.empty() || (tool_calls.isArray() && !tool_calls.empty())))
    {
        reply.usage.firstMs = double(JZPlatform::getTickCountMs() - m_llmReqInfo.requestTime);
    }

    // 思考增量先于正式回复上抛：流式按到达顺序自然如此，
    // 非流式单包也借此保证 thinking 排在 content 之前（首个 sigReply 即代表思考结束）。
    if (!thinking.empty())
    {
        // 与回复对称: 思考也先攒成一条 LLMHistory(role=Thinking), 收尾时整条入历史。
        if (!m_thinkingHistory)
        {
            m_thinkingHistory = std::make_shared<LLMHistory>();
            m_thinkingHistory->role = LLMHistory::Thinking;
        }
        m_thinkingHistory->content += thinking;
        sigThinking.emit(thinking);   // 思考过程实时增量上抛（与 sigReply 并行）

        // 思考在原地打转(同一句翻来覆去): 让它继续只会白烧输出 token —— 直接中止本轮。
        JZTextLoopEvent ev = m_textLoop.check(m_thinkingHistory->content, "思考");
        if (ev.loop)
        {
            jzWarning() << "JZAgent: " << ev.message;
            llmError(LoopError, ev.message);
            return;
        }
    }

    if (!content.empty())
    {
        reply.content += content;
        sigReply.emit(content);   // 首次 sigReply 即代表思考阶段结束，进入正式回复

        JZTextLoopEvent ev = m_textLoop.check(reply.content, "回复");
        if (ev.loop)
        {
            jzWarning() << "JZAgent: " << ev.message;
            llmError(LoopError, ev.message);
            return;
        }
    }

    // 累积 tool_calls：流式按 index 合并增量片段，非流式无 index 时直接追加
    if (tool_calls.isArray())
    {
        for (const auto& tc : tool_calls)
        {
            int index = tc.get("index", (int)reply.toolRequest.size()).asInt();
            if (index < 0)
                index = 0;
            if (index >= (int)reply.toolRequest.size())
                reply.toolRequest.resize(index + 1);

            ToolCall& call = reply.toolRequest[index];
            if (tc.isMember("id") && !tc["id"].asString().empty())
                call.id = tc["id"].asString();
            if (tc.isMember("type") && !tc["type"].asString().empty())
                call.type = tc["type"].asString();
            if (tc.isMember("function"))
            {
                const Json::Value& fn = tc["function"];
                if (fn.isMember("name") && !fn["name"].asString().empty())
                    call.function_name = fn["name"].asString();
                if (fn.isMember("arguments"))
                    call.function_args += fn["arguments"].asString();
            }
        }
    }

    // 记录本轮请求的 token 用量：reply 恒为 Assistant，usage 仅来自回复。
    // ⚠ 这里存的是**请求级**的量(prompt 是整段 prompt)，不是这条回复自身的 token 数。
    // context.usage 不再在此累加，而是由 history 重算得到，避免裁剪历史后无法回落。
    // 解析兼容 OpenAI 与 llama.cpp(见 mergeUsageJson)，前面已把根级 timings 并进 usage。
    if (usage.isObject())
        LLMHistory::mergeUsageJson(usage, reply.usage);
}

void JZAgent::finalizeResponse()
{
    if (!m_replyHistory)
        return;

    auto reply = m_replyHistory;
    if (!reply->toolRequest.empty())
    {
        // LLM 下发的 tool_call 元数据必须齐全: id / type=function / function.name。
        // 流式分片缺失时不要静默补占位 id 或拿空名字继续执行 —— 坏调用落进历史后,
        // 下一轮发回上游(如 DeepSeek 只接受 type="function")会直接 422。
        for (size_t i = 0; i < reply->toolRequest.size(); ++i)
        {
            const ToolCall &call = reply->toolRequest[i];
            std::string bad;
            if (call.id.empty()) bad += "id 为空; ";
            if (call.type != "function") bad += "type='" + call.type + "'; ";
            if (call.function_name.empty()) bad += "function.name 为空; ";
            if (!bad.empty())
            {
                llmError(ParseError, "LLM 返回的 tool_call 格式不合法(第 "
                    + std::to_string(i + 1) + "/" + std::to_string(reply->toolRequest.size())
                    + " 条): " + bad + "argsBytes=" + std::to_string(call.function_args.size()));
                return;
            }
        }

        // assistant 先暂存, 不进 history: 带 tool_calls 的 assistant 必须和它的
        // tool result 一起成为一条完整对话, 不能留下"工具还没跑完"的中间态。
        auto batch = std::make_shared<PendingToolRound>();
        batch->assistant = reply;
        batch->results.resize(reply->toolRequest.size());
        batch->received.assign(reply->toolRequest.size(), false);
        for (size_t i = 0; i < reply->toolRequest.size(); ++i)
            batch->indexById[reply->toolRequest[i].id] = i;
        m_pendingToolRound = batch;
        for (auto &call : reply->toolRequest)
        {
            if (m_toolCallEnabled)
            {
                processToolCall(call);
            }
            else
            {
                // 工具已禁用(超时总结等): 不执行, 回一条"已禁用"结果, 让模型直接回复/总结。
                // 仍先把模型实际发出的 tool_call 落进事件流(id/name/args), 否则网页只收到
                // 一条无名 tool_result, 会显示成空名字的孤立工具块(见 JZAgentCliTask::onToolCall)。
                sigToolCall.emit(call);
                ToolCallResult r;
                r.id = call.id;
                r.isOk = false;
                r.result = "工具调用已禁用";
                if (!m_toolCallDisableReason.empty())
                    r.result += "：" + m_toolCallDisableReason;
                onToolCallResult(r);
            }
        }
        // 工具可能全部同步失败/返回; 交给 llmLoop 统一 flush, 避免重入。
        JZTimer::singleShot(0, this, [this]{ llmLoop(); });
    }
    else
    {
        if (!reply->content.empty())
        {
            emitThinkingHistory();   // 思考先单独入一条历史(不发给模型)
            reply->at = jzAgentNowMs();
            pushHistory(reply);
        }

        m_context.recalcUsage();  // reply 已并入历史，重算累计 usage
        // 还有 pending(运行期新消息) 就不算这一轮结束: 由 llmLoop 并入下一轮继续提交。
        if (m_requests.empty() && m_pendingRequests.empty())
            llmEnd();
        else
            llmLoop();
    }
}

bool JZAgent::startCompressHistory()
{
    JZ_ASSERT(!m_compressReply && !m_llmReply);

    Json::Value request_body;
    request_body["model"] = m_config.modelName;
    if (m_config.extraBody.isObject())
    {
        for (const std::string &key : m_config.extraBody.getMemberNames())
            request_body[key] = m_config.extraBody[key];
    }

    // 构建消息上下文
    Json::Value messages = buildContext();

    // 总结指令
    Json::Value userMsg(Json::objectValue);
    userMsg["role"] = "user";
    userMsg["content"] = "请基于以上背景，协助用户总结之前的所有任务、完成情况，以及最近的请求，"
        "整理成一段可作为下一轮输入的摘要。"
        "不要调用工具，不要编造信息，只输出摘要本身，不要输出任何解释或多余文字。开始总结";
    messages.append(userMsg);

    request_body["messages"] = messages;

    // 如果有注册工具，添加 tools 参数
    if (!m_tools.empty())
    {
        Json::Value tools = buildTools();
        request_body["tools"] = tools;
        request_body["tool_choice"] = "auto";
    }

    Json::FastWriter writer;
    JZNetworkRequest req;
    req.setUrl(JZUrl(m_config.modelUrl));
    req.setHeader(JZNetworkRequest::ContentTypeHeader, "application/json");
    req.setRawHeader("Authorization", "Bearer " + m_config.modelToken);
    // 不复用连接: 同 llmRequest, 带 Connection: close 强制用完即关
    if (!m_config.reuseConnection)
        req.setHeader(JZNetworkRequest::ConnectionHeader, "close");

    m_compressReply = m_net->post(req, str_toUtf8(writer.write(request_body)));
    connect(&m_compressReply->sigFinished, this, &JZAgent::onCompressFinished);
    m_compressReply->setTimeOut(10 * 60 * 1000);
    return true;
}

void JZAgent::onCompressFinished()
{
    auto reply = m_compressReply;
    m_compressReply = nullptr;
    if (!reply)
        return;
    reply->deleteLater();

    if (reply->error() != JZNetworkReply::NoError)
    {
        llmError(HttpError, "历史压缩请求失败: " + reply->errorString());
        return;
    }

    std::string json_str = str_fromUtf8(reply->readAll());
    Json::Value result;
    Json::Reader reader;
    if (!reader.parse(json_str, result)
        || !result.isMember("choices")
        || !result["choices"].isArray()
        || result["choices"].size() == 0)
    {
        llmError(ParseError, "历史压缩返回格式错误: " + json_str.substr(0, 500));
        return;
    }
    std::string summary = result["choices"][0]["message"]["content"].asString();
    if (summary.empty())
    {
        llmError(ParseError, "历史压缩返回为空");
        return;
    }

    auto& hist = m_context.history;

    // 把整段返回作为下一轮的用户输入（user 消息）追加到历史末尾
    auto sum = std::make_shared<LLMHistory>();
    sum->role = LLMHistory::User;
    sum->content = summary;
    sum->kind = LLMHistory::Summary;   // 内部摘要: 不进界面, 但同样是新的上下文起点
    sum->at = jzAgentNowMs();

    // 清空 history 前把压缩前用量快照发出去: task_end 里的 usage 只是压缩后的那一段,
    // 计费侧把本事件与终态 usage 相加才是整任务用量。
    sigContextCompress.emit(m_context.usage);

    hist.clear();
    pushHistory(sum);         // 摘要也是一条新入历史的消息(同时是新上下文起点)

    m_context.recalcUsage();  // 历史已压缩，重算累计 usage 使其回落

    int window_tokens = windowTokens();
    if (window_tokens > m_config.maxToken - contextTokenReserve(m_config.maxToken))
        llmError(MaxTokenError, "上下文压缩失败,还剩余" + std::to_string(window_tokens));
    else
        llmLoop();                // 重新进入循环：若仍超预算会继续压缩，否则走正常请求流程
}

// 思考过程单独存一条历史消息(kind=Thinking): 只给界面/聊天记录重建用, 不发给模型。
// 存完把 assistant 上的 thinking 清掉, 免得同一段思考在存档里出现两份。
void JZAgent::pushHistory(const std::shared_ptr<LLMHistory> &h)
{
    if (!h)
        return;
    // 已有 id 的(从 ctx 存档读回)沿用原号, 新消息才发号 —— 发号器只增不减。
    if (h->id <= 0)
        h->id = m_historyIdSeed++;
    m_context.history.push_back(h);
    sigLLMHistory.emit(h);
}

void JZAgent::emitThinkingHistory()
{
    if (!m_thinkingHistory || m_thinkingHistory->content.empty())
    {
        m_thinkingHistory.reset();
        return;
    }
    m_thinkingHistory->at = jzAgentNowMs();
    pushHistory(m_thinkingHistory);   // 独立 role=Thinking: content 就是思考全文
    m_thinkingHistory.reset();
}

void JZAgent::llmLoop()
{
    if (m_inTransaction)
        return;
    // 运行期 pending 的自然提交点: 并入常规队列后与工具结果/下一轮一起提交
    // (工具完成后的 llmLoop、回复完成后的 llmLoop 都会先到这里)。
    if (!m_pendingRequests.empty())
    {
        for (auto &req : m_pendingRequests)
            m_requests.push_back(req);
        m_pendingRequests.clear();
    }
    if (m_requests.empty())
        return;
    //正在请求 
    if (m_llmReply)
        return;
    if (!m_pendingTools.empty())
        return;
    // 压缩请求在途，等 onCompressFinished 重新驱动 llmLoop，期间不重入
    if (m_compressReply)
        return;

    // 上一轮 assistant(tool_calls) 的所有 tool result 已到齐: 整批入 history。
    // 这样 history 里不会留下"工具还没跑完"的 assistant 中间态。
    if (m_pendingToolRound && m_pendingToolRound->complete())
    {
        auto batch = m_pendingToolRound;
        emitThinkingHistory();   // 思考先单独入一条历史(不发给模型)
        batch->assistant->toolResponse = batch->results;
        batch->assistant->at = jzAgentNowMs();
        pushHistory(batch->assistant);
        m_context.recalcUsage();
        m_pendingToolRound.reset();
    }

    // 预算按"实际发给模型"的活跃窗口(token 用量来自窗口内消息)判定,
    // 而非完整存档(完整存档含被压缩的旧消息, 不发给模型)。
    // windowTokens() = "下一次请求实际会发出的上下文"估算 —— 别再 Σ history[i].usage:
    // 那条数的是每轮的整段 prompt, 累加等于把同一段历史重复计入轮数遍, 预算会被提前顶爆。
    int window_tokens = windowTokens();
    const int budget = m_config.maxToken - contextTokenReserve(m_config.maxToken);

    if (window_tokens > budget)
    {
        // 超出预算(已扣内部预留)：按配置的策略处理历史
        if (m_config.tokenStrategy == JZAgentConfig::TokenCompress)
        {
            // 压缩：把最旧一段历史发给大模型做摘要，异步进行，期间阻塞重入
            if (!startCompressHistory())
            {
                llmError(MaxTokenError, "token out of limit (无法继续压缩): " + std::to_string(window_tokens));
                return;
            }
            return;  // 等待 onCompressFinished 重新驱动 llmLoop
        }
        // TokenError 直接报错终止
        llmError(MaxTokenError, "token out of limit: " + std::to_string(window_tokens));
        return;
    }

    try
    {
        std::vector<JZAgentRequestPtr> request_list = m_requests;
        m_requests.clear();

        // 历史里是否已有 user 消息：没有的话，本轮这条就是"上下文的第一条"。
        // (压缩后历史里留着那条摘要，所以不会重复标。)
        bool hasUser = false;
        for (const auto &h : m_context.history)
        {
            if (h && h->role == LLMHistory::User)
            {
                hasUser = true;
                break;
            }
        }

        // 处理响应
        for (int i = 0; i < request_list.size(); i++)
        {
            auto req = request_list[i];

            auto chat = std::make_shared<LLMHistory>();
            if (req->type == JZAgentRequest::UserPrompt)
            {
                chat->role = LLMHistory::User;
                chat->content = req->userPrompt;
                chat->images = req->images;
                chat->kind = req->kind;
                if (!hasUser)
                {
                    if (chat->kind == LLMHistory::Message)
                        chat->kind = LLMHistory::ContextStart;   // 上下文的第一条 user 消息
                    hasUser = true;
                }
            }
            else if (req->type == JZAgentRequest::SystemPrompt)
            {
                chat->role = LLMHistory::System;
                chat->content = req->systemPrompt;
            }
            else if (req->type == JZAgentRequest::ToolCallResultPrompt)
            {
                continue;   // 结果已随 assistant 的 toolResponse 入 history, 这里只驱动下一轮
            }
            else if (req->type == JZAgentRequest::Stop)
            {
                llmEnd();
                return;
            }
            else
            {
                JZ_UNREACHABLE();
            }

            chat->at = jzAgentNowMs();
            pushHistory(chat);   // 增量通知(用户 / 系统 / 工具返回消息)
        }

        llmRequest();
    }
    catch (const std::exception& e)
    {
        llmError(NoError, std::string("内部错误:") + e.what());
    }
}

void JZAgent::onLLMStreamReadyRead()
{
    auto net_reply = (JZNetworkReply*)sender();
    if (net_reply != m_llmReply)
        return;

    JZByteArray data = net_reply->readAll();
    if (data.isEmpty())
        return;

    // readAll 已返回完整数据（可能包含一个或多个 SSE 事件），直接按事件边界切分处理
    std::string buffer = str_fromUtf8(data);    
    size_t pos = 0;
    while (true)
    {
        size_t sep = buffer.find("\n\n", pos);
        if (sep == std::string::npos)
            break;
        std::string event = buffer.substr(pos, sep - pos);
        pos = sep + 2;
        processSSEEvent(event);

        // 处理中已中止(循环检测等 llmError -> llmEnd 关掉了回复): 同一批里的后续分片不再处理
        if (!m_llmReply)
            break;
    }
}

void JZAgent::processSSEEvent(const std::string& event)
{
    std::istringstream iss(event);
    std::string line;
    while (std::getline(iss, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.compare(0, 5, "data:") != 0)
            continue;   // 跳过 :ping / event: 等非 data 行
        std::string payload = line.substr(5);
        size_t p = payload.find_first_not_of(' ');
        if (p != std::string::npos)
            payload = payload.substr(p);
        processSSEData(payload);
    }
}

void JZAgent::processSSEData(const std::string& payload)
{
    if (payload.empty())
        return;   // 空 data 行：SSE keep-alive 心跳，无内容，跳过
    if (payload == "[DONE]")
        return;

    Json::Value result;
    Json::Reader reader;
    if (!reader.parse(payload, result))
    {
        std::string body = payload;
        if (body.size() > 500)
            body = body.substr(0, 500) + "...(truncated)";
        llmError(ParseError, "SSE数据解析错误: " + reader.getFormattedErrorMessages()
                            + " payload=[" + body + "]");
        return;
    }

    // provider 在流式下也可能直接返回错误体（如欠费 Arrearage），
    // 必须识别并终止，否则会当作空 SSE 静默空转挂死。
    if (result.isMember("error"))
    {
        Json::Value err = result["error"];
        std::string code = err.isMember("code") ? err["code"].asString() : "";
        std::string type = err.isMember("type") ? err["type"].asString() : "";
        std::string msg  = err.isMember("message") ? err["message"].asString() : "";
        if (msg.empty())
            msg = payload;
        std::string detail = msg;
        if (!code.empty() || !type.empty())
            detail += " (code=" + code + ", type=" + type + ")";
        llmError(HttpError, "LLM错误: " + detail);
        return;
    }

    // 流式收尾常带一个 choices=[] 但含 usage 的结尾包（需 stream_options.include_usage=true）。
    // 必须先提取 usage，避免被下面的空 choices 提前 return 吞掉，否则 token 统计恒为 0。
    // llama.cpp 的计时在根级 timings(与 usage 平级)，extractUsageJson 一并并进来。
    Json::Value usage = extractUsageJson(result);

    Json::Value choices = result["choices"];
    if (!choices.isArray() || choices.size() == 0)
    {
        // 仅 usage 的结尾包：把本轮 token 用量并入累积（reply 已因前面的内容包存在）
        if (usage.isObject())
            processResponseDelta("", "", Json::Value(Json::arrayValue), usage);
        return;
    }

    Json::Value delta = choices[0]["delta"];
    std::string content = delta["content"].asString();
    std::string thinking = extractThinking(delta);

    Json::Value tool_calls(Json::arrayValue);
    if (delta.isMember("tool_calls") && delta["tool_calls"].isArray())
        tool_calls = delta["tool_calls"];

    processResponseDelta(content, thinking, tool_calls, usage);
}

void JZAgent::onLLMRequest()
{
    auto net_reply = (JZNetworkReply*)sender();
    net_reply->deleteLater();
    if (net_reply != m_llmReply)
        return;
    m_llmReply = nullptr;

    // 单次请求整体耗时: 发出请求 → 收到完整响应(网络 sigFinished), 与首包同源本地打点。
    int64_t llm_delay = m_llmReqInfo.requestTime > 0
        ? JZPlatform::getTickCountMs() - m_llmReqInfo.requestTime : 0;
    m_llmReqInfo = LLMRequstInfo();

    if (net_reply->error() != JZNetworkReply::NoError)
    {
        AgentError errCode = NoError;
        switch (net_reply->error())
        {
            case JZNetworkReply::ConnectError:    errCode = ConnectError; break;
            case JZNetworkReply::HttpError:       errCode = HttpError; break;
            case JZNetworkReply::TimeOutError:    errCode = TimeOutError; break;
            case JZNetworkReply::UserCancelError: errCode = UserCancelError; break;
            default:                              errCode = ConnectError; break;
        }
        // 网络抖动: 连接失败/超时先按"继续完成任务"重试(见 scheduleNetJitterRetry),
        // 多次仍失败才走下面的 llmError 上报给调用方
        if ((errCode == ConnectError || errCode == TimeOutError) &&
            scheduleNetJitterRetry(errCode, net_reply->errorString()))
            return;
        // HTTP 层错误(4xx/5xx 等) 才有有效状态码，body 里常藏着真正原因（如阿里云欠费 Arrearage）；
        // 连接失败/超时/取消等“非 HTTP 错误”没有有效 HTTP 状态码，不应再打印 "(HTTP x)" 造成混淆。
        bool is_http_error = (net_reply->error() == JZNetworkReply::HttpError);
        int http_code = net_reply->httpStatusCode();
        std::string body = str_fromUtf8(net_reply->readAll());

        if (is_http_error)
        {
            // 优先解析 body 中的 error 结构，给出更详细的错误原因。
            Json::Value result;
            Json::Reader reader;
            if (!body.empty() && reader.parse(body, result) && result.isMember("error"))
            {
                Json::Value err = result["error"];
                std::string ecode = err.isMember("code")    ? err["code"].asString()    : "";
                std::string etype = err.isMember("type")    ? err["type"].asString()    : "";
                std::string emsg  = err.isMember("message") ? err["message"].asString() : "";
                if (emsg.empty())
                    emsg = body;
                std::string detail = emsg;
                if (!ecode.empty() || !etype.empty())
                    detail += " (code=" + ecode + ", type=" + etype + ")";
                llmError(errCode, "HTTP " + std::to_string(http_code) + " 错误: " + detail);
                return;
            }
            // 有状态码但 body 无法解析：保留 "HTTP <code> 错误:" 前缀(httpErrorMode 靠它判重试档位)。
            // errorString() 形如 "HttpError 422"，拼上去与状态码重复且对用户无意义；上游没给 body 时
            // 直接说明，避免页面出现 "HTTP 422 错误: HttpError 422" 这种看不出原因的文案。
            std::string extra;
            if (body.empty())
                extra = "上游未返回错误详情，请检查模型配置、请求参数或提示词内容";
            else
            {
                extra = body;
                if (extra.size() > 500)
                    extra = extra.substr(0, 500) + "…";
            }
            llmError(errCode, "HTTP " + std::to_string(http_code) + " 错误: " + extra);
        }
        else
        {
            // 非 HTTP 错误（连接失败 / 超时 / 用户取消等）：无有效 HTTP 状态码，只显示错误原因。
            llmError(errCode, net_reply->errorString());
        }
        return;
    }

    // 成功拿到响应: 挂到本轮 assistant 的 usage 上(finalizeResponse 随即并入历史)。
    // 错误/无回复的轮次不记 —— 汇总时按该值 > 0 才算一轮。
    if (m_errorCode == AgentError::None && m_replyHistory && llm_delay > 0)
        m_replyHistory->usage.totalMs = double(llm_delay);

    // 流式模式：增量已通过 sigReadyRead -> processResponseDelta 累积进
    // m_replyHistory；仅在累积为空时（provider 忽略 stream 返回整包）降级按非流式整包解析。
    if (!m_streamEnabled || !m_replyHistory)
    {        
        std::string json_message = str_fromUtf8(net_reply->readAll());        

        Json::Value result;
        Json::Reader reader;
        if (!reader.parse(json_message, result))
        {
            // 把原始 body 片段一并带出，便于排查到底是空响应、HTML 错误页还是其他乱码
            std::string body = json_message;
            if (body.size() > 500)
                body = body.substr(0, 500) + "...(truncated)";
            llmError(ParseError, "json解析错误:" + reader.getFormattedErrorMessages()
                                + " body=[" + body + "]");
            return;
        }

        // provider 可能返回错误体（如阿里云欠费 code=Arrearage）：HTTP 仍是 200，
        // 但 body 是 {"error":{...}} 没有 choices。优先识别错误体，
        // 把真实原因（欠费/限流/鉴权等）暴露出来，而不是笼统的"返回格式错误"。
        if (result.isMember("error"))
        {
            Json::Value err = result["error"];
            std::string code = err.isMember("code") ? err["code"].asString() : "";
            std::string type = err.isMember("type") ? err["type"].asString() : "";
            std::string msg  = err.isMember("message") ? err["message"].asString() : "";
            if (msg.empty())
                msg = json_message;
            std::string detail = msg;
            if (!code.empty() || !type.empty())
                detail += " (code=" + code + ", type=" + type + ")";
            llmError(HttpError, "LLM错误: " + detail);
            return;
        }

        Json::Value choices = result["choices"];
        if (!choices.isArray() || choices.size() == 0)
        {
            llmError(HttpError, "LLM返回格式错误(无 choices): " + json_message);
            return;
        }

        Json::Value message = result["choices"][0]["message"];
        std::string content = message["content"].asString();
        std::string thinking = extractThinking(message);

        Json::Value tool_calls(Json::arrayValue);
        if (message.isMember("tool_calls") && message["tool_calls"].isArray())
            tool_calls = message["tool_calls"];

        Json::Value usage = extractUsageJson(result);
        processResponseDelta(content, thinking, tool_calls, usage);
    }

    // 解析过程中已中止(循环检测等): 半截回复不再入历史, 也不驱动下一轮
    if (m_errorCode != AgentError::None)
        return;

    // 流式与非流式统一收尾
    finalizeResponse();
}
