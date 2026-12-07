// judge_agent.h —— 页面设计评测器(进程内类, 供 agent_server_test 链接)
//
// 用 JZAgent(真实 LLM)对给定页面 HTML 打分: 宿主读页面源码 + 评分标准,
// 本类异步输出 JSON 分数 {score, dimensions, comment}。
// 需要调用方的事件循环在转(内部走 JZAgent 的 sigFinished 信号回调)。
// 模型配置由调用方传入 JZAgentConfig(与 agent_server_test 的 test_llm.json 同源)。

#ifndef JZ_JUDGE_AGENT_H_
#define JZ_JUDGE_AGENT_H_

#include <functional>
#include <string>

#include "JZObject.h"
#include "json/json.h"

class JZAgent;
struct JZAgentConfig;

class JZJudgeAgent : public JZObject
{
public:
    typedef std::function<void(bool ok, const Json::Value &result, const std::string &err)> Done;

    explicit JZJudgeAgent(JZObject *parent = nullptr);
    ~JZJudgeAgent() override;

    // 打分: pageHtml = 页面源码, criteria = 评分标准(文件路径则读文件, 否则当内联文本),
    // cfg = 模型配置。完成后回调 result = {score, dimensions{...}, comment, raw(原始回复)}。
    // 返回 false = 未发起(无事件循环 / 参数缺失), 不会回调。
    bool score(const std::string &pageHtml, const std::string &criteria,
               const JZAgentConfig &cfg, Done done);

    bool busy() const { return m_busy; }

private:
    void finish(const std::string &err);
    void parseResult(Json::Value &out);

    JZAgent *m_agent = nullptr;
    std::string m_reply;
    Done m_done;
    bool m_busy = false;
};

#endif // !JZ_JUDGE_AGENT_H_
