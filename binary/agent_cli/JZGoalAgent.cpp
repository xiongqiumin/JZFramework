// JZGoalAgent.cpp —— 进程内 Goal/验收 agent(内部 JZAgent, 按提示词产出评测结论)
#include "JZGoalAgent.h"

#include "JZDateTime.h"
#include "JZStd.h"            // str_toLower
#include "json/json.h"

namespace {

// 用户没给提示词时的默认评测契约。要点: 用 verdict 工具交结论, 别写 JSON、别过程复述。
const char *kDefaultVerifyPrompt =
    "你是任务验收评审。根据下面的【运行信息】【任务要求】和【执行结果】, 判断任务是否完成。\n"
    "核验完之后调用 verdict 工具给出结论: passed(是否通过) + comment(一段话: 判定理由,\n"
    "未通过时说清缺什么、下一步该怎么改)。comment 就是你唯一要说的话, 不要另起一段复述过程。\n"
    "passed=true 只在你确信任务已完成时给出; 拿不准就判 false 并说明缺什么。";

// 评审拿到与主 agent 相同的工具和工作区时: 允许自行核验, 但只做验收不替主 agent 改产物。
const char *kDefaultVerifyToolPrompt =
    "你是任务验收评审。根据下面的【运行信息】【任务要求】和【执行结果】, 判断任务是否完成。\n"
    "你可以使用与执行者相同的工具、在同一个工作区里核验: 不要只相信回复文字,"
    "应按需读取文件或运行只读检查/测试来确认声明属实。\n"
    "你只做验收, 不要替执行者修改工作区产物。核验完调用 verdict 工具给出结论: "
    "passed(是否通过) + comment(一段话: 引用你实际核验到的证据作为判定理由; "
    "未通过时说清缺什么、下一步该怎么改)。\n"
    "passed=true 只在你确信任务已完成时给出; 拿不准就判 false 并说明缺什么。";

// 用户给了提示词就用用户的(契约由提示词自己负责写清); 没给则按"评审手上有没有工具"选内置版本。
std::string buildSystemPrompt(const std::string &userPrompt, bool hasTools)
{
    if (userPrompt.empty())
        return hasTools ? kDefaultVerifyToolPrompt : kDefaultVerifyPrompt;
    return userPrompt;
}

// 本轮材料(评审 prompt)在历史里的标记: 每轮都带一个自增序号, 让每轮的 user 消息
// **互不相同**。goal agent 跨轮复用同一个 JZAgent, 而 JZAgent 的循环检测按"一次连续
// 工作"计窗口 —— 评审"交一次 verdict 就结束"恰好走 llmEnd(清窗口), 于是窗口跨轮累积:
//   · 文本循环: 每轮一模一样的材料 => 同一段重复 3 次 => LoopError, 整轮评测被中止;
//   · 工具循环: 签名 = 工具名 + 参数(不含 id) => 每轮同样的 verdict 参数连续 5 次 => LoopError。
// 真模型的 comment 每轮本来就不同, 所以 mock/真实两条路都得让每轮材料有差别。
std::string tagEvidence(int64_t seq)
{
    return "[verify-round " + std::to_string(seq) + "]\n";
}

} // namespace

// ---------------------------------------------------------------------------
// JZVerdictTool —— 评审交结论的**唯一出口**(只挂在 goal agent 上)。
// 一次 tool_call = 一次判定: passed(bool) + comment(string)。
// 之所以用工具而不是让模型写 JSON: tool_call 的参数是模型本来就要产出的结构,
// 不需要它再遵守"只输出一个 JSON 对象"这类文字约定(话痨一句就解析不出来)。
// ---------------------------------------------------------------------------
JZVerdictTool::JZVerdictTool()
{
    ToolDefine def;
    def.name = "verdict";
    def.description =
        "交出本轮验收结论(核验完就调它, 一次评测调一次)。"
        "comment 写一段话: 判定理由(引用你实际核验到的证据); "
        "未通过时还要说清缺什么、下一步该怎么改。";
    ParamSchema p;
    p.name = "passed";
    p.description = "任务是否完成(确信完成才 true; 拿不准就 false)";
    p.type = ParamType::Boolean;
    def.parameters.push_back(p);
    ParamSchema c;
    c.name = "comment";
    c.description = "评审意见: 判定理由 + 未通过时的改进建议(一段话)";
    c.type = ParamType::String;
    def.parameters.push_back(c);
    def.required_parameters.push_back("passed");
    def.required_parameters.push_back("comment");
    setToolDefine(def);
}

void JZVerdictTool::clear()
{
    m_verdict = JZGoalResult();
    m_has = false;
}

JZGoalResult JZVerdictTool::takeVerdict()
{
    JZGoalResult out = m_verdict;
    clear();   // 一轮只取一次: 下一次 evaluate 前不会再拿到旧结论
    return out;
}

void JZVerdictTool::call(const ToolCall &params)
{
    m_verdict = JZGoalResult();
    m_has = true;

    const Json::Value &v = params.params;
    if (v.isObject())
    {
        if (v.isMember("passed"))
        {
            if (v["passed"].isBool())
                m_verdict.passed = v["passed"].asBool();
            else if (v["passed"].isString())
            {
                const std::string s = str_toLower(v["passed"].asString());
                m_verdict.passed = (s == "true" || s == "1" || s == "yes");
            }
        }
        if (v["comment"].isString())
            m_verdict.comment = v["comment"].asString();
    }
    // 工具结果只回一句确认: 评审的注意力该回到"还有没有别的要核验", 不必复读自己的话。
    ToolCallResult r;
    r.id = params.id;
    r.isOk = true;
    r.result = std::string(m_verdict.passed ? "verdict: passed" : "verdict: not passed")
        + "(结论已收下, 本轮评测结束)";
    sigResult.emit(r);
}

JZGoalAgent::JZGoalAgent(JZObject *parent)
    : JZObject(parent)
{
}

JZGoalAgent::~JZGoalAgent()
{
    abort();
}

void JZGoalAgent::abort()
{
    m_busy = false;
    Done cb = m_done;
    m_done = Done();
    m_reply.clear();
    if (m_agent)
    {
        // stop() 会触发 sigError/sigFinished; 先摘掉 done, finish() 里看到 m_done 空就不会回调。
        m_agent->stop(JZAgent::CustomError, "verify_abort");
        m_agent->deleteLater();
        m_agent = nullptr;
        // 工具随 agent 一起销毁(所有权在 agent), 引用必须丢掉, 否则 finish()/reset() 会读到野指针。
        m_verdictTool = nullptr;
    }
    m_lastSystemPrompt.clear();
    (void)cb;   // 故意不回调: 取消/重置时调用方不期待结果
}

void JZGoalAgent::reset()
{
    m_busy = false;
    Done cb = m_done;
    m_done = Done();
    m_reply.clear();
    if (m_verdictTool)
        m_verdictTool->clear();
    if (m_agent)
    {
        // ⚠ 先 abortRun 把在途请求落到结束态(WaitReply -> Idle):
        //   若本次 reset 是在内部 agent 的 sigError 回调链里被调用的(评审出错 -> finish ->
        //   调用方收尾 -> killVerify -> reset), 此时内部 agent 还停在 WaitingReply,
        //   直接 reset() 会撞 JZAgent::reset 的 JZ_ASSERT(abort 后不再发信号, 无副作用)。
        m_agent->abortRun();
        // stop() 触发 sigError/sigFinished -> finish(), 但 m_done 已摘空不回调,
        // 也不会 deleteLater: 内部 JZAgent 与工具/工作区跨任务保留。
        m_agent->stop(JZAgent::CustomError, "verify_reset");
        m_agent->reset();   // 回 Inactive、清 goal 自己的 history/usage, 保留 tools/systemPrompt
    }
    // 复位后恢复工具调用(上一轮可能因超轮次被禁过), 否则下一轮评测连 verdict 都调不了。
    if (m_agent)
        m_agent->enableToolCall();
    // 注意不清 m_verdictTool: 它的所有权在内部 agent(addTool 时 setParent), reset() 不销毁 agent,
    // 所以指针一直有效; 清空由 evaluate() 每轮做。只有 abort() 销毁 agent 时才置空它。
    // system prompt 在 reset() 后允许重写, 清掉缓存让下一轮按新任务提示词设置。
    m_lastSystemPrompt.clear();
    (void)cb;
}

bool JZGoalAgent::prepare(const JZAgentConfig &cfg, std::string &error)
{
    error.clear();
    if (m_busy)
    {
        error = "正忙";
        return false;
    }
    if (m_agent)
    {
        return true;   // 已准备好: 跨轮复用, 保留 goal 自己的上下文
    }
    if (cfg.modelUrl.empty() || cfg.modelName.empty())
    {
        error = "模型配置为空";
        return false;
    }
    JZAgent *a = new JZAgent(this);
    if (!a->init(cfg))
    {
        a->deleteLater();
        error = "JZAgent init 失败";
        return false;
    }
    m_agent = a;
    // verdict 工具在 prepare 时装(与别的工具同一时机): 之后 addTool 会撞
    // JZAgent 的 rejectWhileActive —— 评测跑过一轮就不再是 Inactive。
    // 所有权交给内部 agent(addTool 会 setParent), 这里只留裸指针读结论, 不 delete。
    m_verdictTool = new JZVerdictTool();
    a->addTool(m_verdictTool);
    // 信号只连一次(跨轮复用): 之前每轮 evaluate 都 connect, 但 finish 不销毁 agent 后
    // 会累积多份连接, 一轮完成触发多次回调。
    connect(&m_agent->sigReply, this, [this](const std::string &t) { m_reply += t; });
    connect(&m_agent->sigFinished, this, [this]() { finish(std::string()); });
    connect(&m_agent->sigError, this, [this](const std::string &e) { finish(e); });
    return true;
}

void JZGoalAgent::appendContext(const std::string &text)
{
    if (!m_agent || text.empty())
        return;
    auto h = std::make_shared<LLMHistory>();
    h->role = LLMHistory::User;
    h->kind = LLMHistory::Hidden;   // 进 goal agent 自己的上下文, 不进界面
    h->content = text;
    h->at = JZDateTime::currentMSecsSinceEpoch();
    LLMContext ctx = m_agent->saveContext();
    ctx.history.push_back(h);
    m_agent->loadContext(ctx);
}

void JZGoalAgent::setSystemPrompt(const std::string &prompt)
{
    if (!m_agent)
        return;
    // 只在文本变化时设一次: 工具在 prepare 时已装好, 同一任务内提示词不变,
    // 避免每轮 setSystemPrompt 撞 JZAgent"运行期禁止改前缀"而被拒(刷警告且首轮后不生效)。
    // 有工具时(评审能自己核验)用带核验说明的那版契约。
    const std::string sysPrompt = buildSystemPrompt(prompt, !m_agent->toolNames().empty());
    if (sysPrompt != m_lastSystemPrompt)
    {
        m_agent->setSystemPrompt(sysPrompt);
        m_lastSystemPrompt = sysPrompt;
    }
}

bool JZGoalAgent::evaluate(const std::string &evidence, Done done)
{
    if (m_busy || !m_agent || evidence.empty())
        return false;

    m_busy = true;
    m_done = done;
    m_reply.clear();
    // 上一轮的结论必须清掉: 否则这轮评审没调 verdict 工具时, finish() 会拿旧结论当本轮的。
    if (m_verdictTool)
        m_verdictTool->clear();
    // 上一轮可能因超轮次被 disableToolCall 过 —— 不复位的话这轮连 verdict 都调不了。
    m_agent->enableToolCall();
    // 每轮材料加一个自增标记(见 tagEvidence): 否则跨轮累积的循环检测会把"每轮同样的材料"
    // 判成原地打转, 第 3 轮起整轮评测被 LoopError 中止。
    m_agent->request(tagEvidence(++m_evidenceSeq) + evidence);
    return true;
}

void JZGoalAgent::finish(const std::string &err)
{
    JZGoalResult result;
    result.raw = m_reply;
    std::string failErr = err;

    if (m_verdictTool && m_verdictTool->hasVerdict())
    {
        // 正常路径: 评审调了 verdict 工具, 结论就是它交上来的那份。
        result = m_verdictTool->takeVerdict();
    }
    else
    {
        // 没调工具就收尾(轮数用尽 / 模型忘了调): **不猜**结论, 当这轮评测失败 ——
        // 调用方按错误处理(主 agent 报个错), 文字只当排查材料带过去。
        if (failErr.empty())
        {
            failErr = m_reply.empty()
                ? std::string("评审没有给出结论(没调 verdict 工具, 也没有文字回复)")
                : std::string("评审没有调用 verdict 工具交结论(文字回复不作为判定依据)");
        }
        result.comment = m_reply;   // 只带过去给人看; passed 保持默认的 false
    }

    Done cb = m_done;
    m_done = Done();
    m_busy = false;
    // 不再 deleteLater: goal agent 跨轮保留自己的上下文(内部 JZAgent 的 history)。
    // 只在 abort()/析构里销毁。
    if (cb)
        cb(failErr.empty(), result, failErr);
}
