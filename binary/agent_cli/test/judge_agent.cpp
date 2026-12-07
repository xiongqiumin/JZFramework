// judge_agent.cpp —— 页面设计评测器(进程内类实现)
//
// 由独立 exe 改为类(2026-12-07): 不再有自己的 main, 被 agent_server_test 链接,
// 在评测进程的事件循环里给页面打分。

#define _CRT_SECURE_NO_WARNINGS

#include "judge_agent.h"

#include <fstream>
#include <sstream>

#include "JZAgent.h"

// 默认评分标准(页面设计): 维度 0-100, 总分加权平均, 要求只输出 JSON。
const char *kJudgeDefaultCriteria = R"(你是资深网页设计评审。请对下面这段 HTML 页面源码打分。
评分维度(各 0-100):
- layout      布局与信息结构
- visual      视觉设计与美观
- content     内容传达与文案语义
- interaction 交互体验
- code_quality 代码质量与自包含(不依赖外部资源)
总分 score = 各维度加权平均(0-100)。
只输出一个 JSON 对象, 不要输出任何其他文字:
{"score":<0-100>,"dimensions":{"layout":..,"visual":..,"content":..,"interaction":..,"code_quality":..},"comment":"<一段中文评语, 指出亮点与不足>"})";

static std::string readFileText(const std::string &path, bool *ok)
{
    std::ifstream ifs(path, std::ios::binary);
    std::stringstream ss;
    ss << ifs.rdbuf();
    if (ok)
        *ok = !ifs.fail();
    return ss.str();
}

JZJudgeAgent::JZJudgeAgent(JZObject *parent)
    : JZObject(parent)
{
}

JZJudgeAgent::~JZJudgeAgent()
{
    if (m_agent)
        m_agent->deleteLater();
}

bool JZJudgeAgent::score(const std::string &pageHtml, const std::string &criteria,
                         const JZAgentConfig &cfg, Done done)
{
    if (m_busy || pageHtml.empty() || cfg.modelUrl.empty() || cfg.modelName.empty())
        return false;

    m_busy = true;
    m_done = done;
    m_reply.clear();

    // criteria: 是文件路径(存在)就读文件, 否则当内联文本
    std::string prompt = criteria;
    {
        bool ok = false;
        std::string text = readFileText(criteria, &ok);
        if (ok && !text.empty())
            prompt = text;
    }

    m_agent = new JZAgent(this);
    if (!m_agent->init(cfg))
    {
        m_agent->deleteLater();
        m_agent = nullptr;
        m_busy = false;
        Done cb = m_done;
        m_done = Done();
        if (cb)
            cb(false, Json::Value(Json::nullValue), "JZAgent init 失败");
        return true;
    }
    m_agent->setSystemPrompt(prompt);

    connect(&m_agent->sigReply, this, [this](const std::string &t) { m_reply += t; });
    connect(&m_agent->sigFinished, this, [this]() { finish(std::string()); });
    connect(&m_agent->sigError, this, [this](const std::string &e) { finish(e); });

    m_agent->request("请评审下面这个页面(HTML 源码):\n" + pageHtml);
    return true;
}

void JZJudgeAgent::parseResult(Json::Value &out)
{
    out = Json::Value(Json::objectValue);
    // 模型可能夹带解释文字: 取第一个 '{' 到最后一个 '}' 之间的片段
    size_t a = m_reply.find('{');
    size_t b = m_reply.rfind('}');
    if (a == std::string::npos || b == std::string::npos || b < a)
        return;
    std::string frag = m_reply.substr(a, b - a + 1);
    Json::Value j;
    Json::Reader reader;
    if (!reader.parse(frag, j) || !j.isObject())
        return;
    out = j;
}

void JZJudgeAgent::finish(const std::string &err)
{
    Json::Value result(Json::objectValue);
    parseResult(result);
    result["raw"] = m_reply;

    Done cb = m_done;
    m_done = Done();
    m_busy = false;
    if (m_agent)
    {
        m_agent->deleteLater();
        m_agent = nullptr;
    }
    if (cb)
        cb(err.empty(), result, err);
}
