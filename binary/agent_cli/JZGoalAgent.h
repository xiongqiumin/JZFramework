#ifndef JZ_GOAL_AGENT_H_
#define JZ_GOAL_AGENT_H_

#include <functional>
#include <string>

#include "JZAgent.h"
#include "JZObject.h"

// ---------------------------------------------------------------------------
// JZGoalAgent —— Goal/验收用的"进程内 agent"(不是独立 exe)。
//
// 原 JZVerifySubAgent: 每次 evaluate() 新建 JZAgent(无历史), 只做一次性评测。
// 现在 Goal 与 Verify 合并: 内部 JZAgent **跨轮保留**, 有自己的独立上下文(它自己的 LLMContext) ——
//   1) 首次: 把主 agent 当前 history 压缩成摘要, 作为 goal 的第一条上下文(seedContext);
//   2) goal 输出(计划/结论)交给主 agent 当输入;
//   3) 主 agent 每轮完成后, 最后一轮回复回流进 goal 上下文(seedContext 追加);
//   4) goal 基于自己的上下文继续评判, 输出 {passed,reason,advice}。
//
// 提示词约定模型回一段 JSON: {"passed":bool,"reason":"...","advice":"..."}。
//
// 为什么独立上下文: judge 不能被主 agent 自己的解释带偏, 也不能让 goal 消息混进主 agent
// 的 contextHash(那会破坏指纹校验)。
// ---------------------------------------------------------------------------
struct JZGoalResult
{
    bool passed = false;
    std::string reason;
    std::string advice;
    std::string raw;        // 模型原始回复(排查解析失败用)
};

class JZGoalAgent : public JZObject
{
public:
    typedef std::function<void(bool ok, const JZGoalResult &result, const std::string &err)> Done;

    explicit JZGoalAgent(JZObject *parent = nullptr);
    ~JZGoalAgent() override;

    // 运行前新建并初始化内部 JZAgent(不发起请求): 调用方随后可通过 agent() 装配工具/工作区。
    // 返回 false = 正忙/已准备好/配置缺失(见 error)。
    bool prepare(const JZAgentConfig &cfg, std::string &error);

    // 把一段文本作为 goal 自己的历史消息灌进去(不发起 LLM 请求)。
    // 首次: 压缩后的主 agent 上下文摘要; 之后: 主 agent 每轮最后一轮回复。
    // 需要先 prepare()。消息以 user 角色入库, 不进界面、只进 goal agent 的上下文。
    void appendContext(const std::string &text);

    // 设置评测契约(system prompt): prompt 为空用内置默认契约, 有工具时用带工具核验的版本。
    // 常驻 agent 在任务开始时设一次即可; 只在文本变化时才真正下发给内部 agent。
    void setSystemPrompt(const std::string &prompt);

    // evidence  : 给 judge 看的本轮材料(任务要求 + 主 agent 回复 + 上次验证输出, 由调用方拼好)
    //             本轮材料作为**临时用户输入**发给模型; 模型回复与它会一起进 goal 的独立 history。
    // 模型和契约在 prepare()/setSystemPrompt() 时已定, 这里只提交本轮材料。
    // 返回 false = 未发起(正忙 / 材料为空), 不会回调; true = 异步进行中, 完成走 done。
    bool evaluate(const std::string &evidence, Done done);

    // 内部 JZAgent 的原始指针。prepare() 之后、evaluate() 完成/abort 之前非空;
    // 所有权归本类, 完成/abort 后失效, 调用方只能借用, 不得 delete/跨轮保存。
    JZAgent *agent() const { return m_agent; }

    bool busy() const { return m_busy; }

    // 丢弃在途评测(任务被取消/重置时)。不会触发 done 回调。
    void abort();

    // 复位到新任务: 丢弃在途评测、清空 goal 自己的上下文, 回 Inactive,
    // **保留内部 JZAgent 与已装配的工具/工作区**(工具只在 prepare 时装一次)。
    // 不会触发 done 回调。
    void reset();

private:
    void finish(const std::string &err);
    static JZGoalResult parseResult(const std::string &reply);

    JZAgent *m_agent = nullptr;
    std::string m_reply;
    std::string m_lastSystemPrompt;   // 上次设给内部 agent 的 system prompt, 避免每轮重复设置
    Done m_done;
    bool m_busy = false;
};

#endif // !JZ_GOAL_AGENT_H_
