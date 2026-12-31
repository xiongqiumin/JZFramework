#ifndef JZ_WEB_FETCH_TOOL_H_
#define JZ_WEB_FETCH_TOOL_H_

#include <map>
#include <memory>
#include <string>

#include "JZCodeTools.h"      // JZCodeTool / ToolCall

class JZNetworkAccessManager;
class JZNetworkReply;

// ------------------------------------------------------------------
// web_fetch: 抓取网页正文
//   给定 URL，GET 后把 HTML 转成纯文本返回（截断到 max_chars），
//   与 web_search 配合：search 给摘要 + 链接，fetch 取某条链接的正文。
//   仅允许 http/https；网络访问管理器由调用方注入（与 web_search 共享同一个，
//   代理统一在管理器上设置一次），工具本身不持有所有权、不单独配置代理。
// ------------------------------------------------------------------
class JZWebFetchTool : public JZCodeTool
{
public:
    JZWebFetchTool();

    // 注入共享的网络访问管理器（非拥有）；代理由调用方在管理器上统一设置
    void setNetworkAccessManager(JZNetworkAccessManager *net);

    virtual void call(const ToolCall &params) override;
    // 取消某次调用：只关掉**它自己**在途的请求，不碰别的调用
    virtual void cancel(const std::string &id) override;

private:
    // 与 web_search 同理：每次调用一份上下文，支持同一工具被并行调用
    // (以前共享 m_reply 且"新调用取消上一次" ⇒ 一眼看去像串行工具, 并发就会互相踩)
    struct FetchCall
    {
        int ctxId = 0;
        ToolCall call;
        int maxChars = 20000;
        JZNetworkReply *reply = nullptr;
    };

    void handleReply(const std::shared_ptr<FetchCall> &ctx, JZNetworkReply *reply);
    void finishFetch(const std::shared_ptr<FetchCall> &ctx, bool ok, const std::string &text);

    JZNetworkAccessManager *m_net = nullptr;   // 非拥有，来自外部注入
    std::map<int, std::shared_ptr<FetchCall>> m_calls;
    int m_ctxIdGen = 0;
};

#endif // !JZ_WEB_FETCH_TOOL_H_
