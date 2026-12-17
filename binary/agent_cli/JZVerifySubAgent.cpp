// JZVerifySubAgent.cpp —— 进程内验证 agent(内部 JZAgent, 按提示词产出评测结论)
#include "JZVerifySubAgent.h"

#include "json/json.h"

namespace {

// 用户没给提示词时的默认评测契约。要点: 只输出 JSON + passed/reason/advice 三个字段,
// advice 是"给执行者的下一步改进建议" —— 这是脚本判据给不了的东西。
const char *kDefaultVerifyPrompt =
    "你是任务验收评审。根据下面的【任务要求】和【执行结果】, 判断任务是否完成。\n"
    "只输出一个 JSON 对象, 不要输出任何其他文字:\n"
    "{\"passed\":<true|false>,\"reason\":\"<判定理由, 引用执行结果里的证据>\","
    "\"advice\":\"<未通过时给执行者的具体改进建议; 通过时为空字符串>\"}\n"
    "passed=true 只在你确信任务已完成时给出; 拿不准就判 false 并说明缺什么。";

std::string buildSystemPrompt(const std::string &userPrompt)
{
    if (userPrompt.empty())
        return kDefaultVerifyPrompt;
    return userPrompt;   // 用户给了就用用户的(契约由提示词自己负责写清)
}

} // namespace

JZVerifySubAgent::JZVerifySubAgent(JZObject *parent)
    : JZObject(parent)
{
}

JZVerifySubAgent::~JZVerifySubAgent()
{
    abort();
}

void JZVerifySubAgent::abort()
{
    m_busy = false;
    Done cb = m_done;
    m_done = Done();
    if (m_agent)
    {
        // stop() 会触发 sigError/sigFinished; 先摘掉 done, finish() 里看到 m_done 空就不会回调。
        m_agent->stop(JZAgent::CustomError, "verify_abort");
        m_agent->deleteLater();
        m_agent = nullptr;
    }
    (void)cb;   // 故意不回调: 取消/重置时调用方不期待结果
}

bool JZVerifySubAgent::evaluate(const std::string &prompt, const std::string &evidence,
                                const JZAgentConfig &cfg, Done done)
{
    if (m_busy || cfg.modelUrl.empty() || cfg.modelName.empty() || evidence.empty())
        return false;

    m_busy = true;
    m_done = done;
    m_reply.clear();

    m_agent = new JZAgent(this);
    if (!m_agent->init(cfg))
    {
        m_agent->deleteLater();
        m_agent = nullptr;
        m_busy = false;
        Done cb = m_done;
        m_done = Done();
        if (cb)
            cb(false, JZVerifyResult(), "JZVerifySubAgent: JZAgent init 失败");
        return true;
    }
    m_agent->setSystemPrompt(buildSystemPrompt(prompt));

    connect(&m_agent->sigReply, this, [this](const std::string &t) { m_reply += t; });
    connect(&m_agent->sigFinished, this, [this]() { finish(std::string()); });
    connect(&m_agent->sigError, this, [this](const std::string &e) { finish(e); });

    m_agent->request(evidence);
    return true;
}

JZVerifyResult JZVerifySubAgent::parseResult(const std::string &reply)
{
    JZVerifyResult out;
    out.raw = reply;
    // 模型可能夹带解释/代码围栏: 取第一个 '{' 到最后一个 '}' 之间的片段(与 judge_agent 同口径)。
    size_t a = reply.find('{');
    size_t b = reply.rfind('}');
    if (a == std::string::npos || b == std::string::npos || b <= a)
        return out;
    Json::Value j;
    Json::Reader reader;
    if (!reader.parse(reply.substr(a, b - a + 1), j) || !j.isObject())
        return out;
    if (j["passed"].isBool())
        out.passed = j["passed"].asBool();
    else if (j["passed"].isString())
    {
        std::string s = j["passed"].asString();
        out.passed = (s == "true" || s == "1" || s == "yes");
    }
    if (j["reason"].isString())
        out.reason = j["reason"].asString();
    if (j["advice"].isString())
        out.advice = j["advice"].asString();
    return out;
}

void JZVerifySubAgent::finish(const std::string &err)
{
    JZVerifyResult result = parseResult(m_reply);
    // 没解析出 JSON 就算失败(判据必须明确), 别把"模型说了句我完成了"当成 passed。
    bool ok = err.empty() && !result.raw.empty()
        && (result.raw.find("\"passed\"") != std::string::npos);
    std::string failErr = err;
    if (ok && result.reason.empty() && result.advice.empty() && !result.passed)
        failErr = "verify agent 返回缺少 reason/advice";

    Done cb = m_done;
    m_done = Done();
    m_busy = false;
    if (m_agent)
    {
        m_agent->deleteLater();
        m_agent = nullptr;
    }
    if (cb)
        cb(ok && failErr.empty(), result, failErr);
}
