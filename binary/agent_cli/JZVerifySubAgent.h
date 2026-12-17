#ifndef JZ_VERIFY_SUB_AGENT_H_
#define JZ_VERIFY_SUB_AGENT_H_

#include <functional>
#include <string>

#include "JZAgent.h"
#include "JZObject.h"

// ---------------------------------------------------------------------------
// JZVerifySubAgent —— 验证用的"子进程内 agent"(不是独立 exe)。
//
// 内部每次 evaluate() 新建一个 JZAgent(无历史), 把"评测提示词"当 system prompt,
// 把"任务要求 + 主 agent 的产出"当 user 消息, 让模型按提示词输出评测结论。
// 提示词约定模型回一段 JSON: {"passed":bool,"reason":"...","advice":"..."}。
//
// 为什么每次新建: judge 必须是**新鲜上下文**, 不能继承主 agent 的历史(否则它会被主 agent
// 自己的解释带偏)。默认不注册工具; 调用方可先 prepare() 建好 agent, 再通过 agent()
// 拿到内部 JZAgent 原始指针装配工具/工作区, 最后 evaluate() 发起请求。
//
// 用法(调用方保证事件循环在转):
//   JZVerifySubAgent judge;
//   judge.prepare(cfg, err);          // 可选: 先建好, 再通过 judge.agent() 装工具
//   judge.evaluate(prompt, evidence, cfg,
//       [](bool ok, const JZVerifyResult& r, const string& err){...});
// ---------------------------------------------------------------------------
struct JZVerifyResult
{
    bool passed = false;
    std::string reason;
    std::string advice;
    std::string raw;        // 模型原始回复(排查解析失败用)
};

class JZVerifySubAgent : public JZObject
{
public:
    typedef std::function<void(bool ok, const JZVerifyResult &result, const std::string &err)> Done;

    explicit JZVerifySubAgent(JZObject *parent = nullptr);
    ~JZVerifySubAgent() override;

    // 运行前新建并初始化内部 JZAgent(不发起请求): 调用方随后可通过 agent() 装配工具/工作区。
    // 返回 false = 正忙/已准备好/配置缺失(见 error)。
    bool prepare(const JZAgentConfig &cfg, std::string &error);

    // prompt    : 评测提示词(用户给的"一段提示词", 可为空 = 用内置默认契约)
    // evidence  : 给 judge 看的材料(任务 prompt + 主 agent 回复 + 上一轮输出, 由调用方拼好)
    // cfg       : judge 自己的模型配置(url/name/token/contextWindow 来自调用方选的模型);
    //             未 prepare() 时内部按它新建 agent, 已 prepare() 时直接复用已建好的 agent
    // 返回 false = 未发起(正忙 / 参数缺失), 不会回调; true = 异步进行中, 完成走 done。
    bool evaluate(const std::string &prompt, const std::string &evidence,
                  const JZAgentConfig &cfg, Done done);

    // 内部 JZAgent 的原始指针。prepare() 之后、evaluate() 完成/abort 之前非空;
    // 所有权归本类, 完成/abort 后失效, 调用方只能借用, 不得 delete/跨轮保存。
    JZAgent *agent() const { return m_agent; }

    bool busy() const { return m_busy; }

    // 丢弃在途评测(任务被取消/重置时)。不会触发 done 回调。
    void abort();

private:
    void finish(const std::string &err);
    static JZVerifyResult parseResult(const std::string &reply);

    JZAgent *m_agent = nullptr;
    std::string m_reply;
    Done m_done;
    bool m_busy = false;
};

#endif // !JZ_VERIFY_SUB_AGENT_H_
