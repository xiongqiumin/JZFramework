#include "JZWebFetchTool.h"

#include <cctype>
#include <string>

#include "JZByteArray.h"
#include "JZHtmlText.h"
#include "JZNetworkAccessManager.h"
#include "JZNetworkRequest.h"
#include "JZStd.h"
#include "JZUrl.h"

using namespace std;

// ==================== JZWebFetchTool ====================
// 把一段响应字节按声明的字符集转成 UTF-8：
//   - utf-8 / 未声明：直接按 UTF-8 解码
//   - 其它（gbk / gb2312 / big5 等）：经 str_local_to_utf8 按系统本地代码页转 UTF-8
//     （中文系统本地代码页为 936，可正确解 gbk；非中文系统为尽力而为）
// 注：本文件包含 JZAgentTool.h（其枚举已改为 enum class ParamType::Boolean，原先与 <winnt.h>
//     的 BOOLEAN 冲突已消除）；这里仍复用 JZStd 的 str_local_to_utf8（windows 调用在独立 TU）。
static string fetchDecode(const JZByteArray &body, const string &charset)
{
    int n = body.size();
    if (n == 0)
        return string();

    string lower = charset;
    for (char &c : lower)
        c = (char)::tolower((unsigned char)c);

    bool utf8 = lower.empty() || lower.find("utf-8") != string::npos ||
                lower.find("utf8") != string::npos;
    if (utf8)
        return str_fromUtf8(JZByteArray(body.data(), n));

    // 非 UTF-8：按系统本地代码页尽力转换（中文系统可正确解 gbk）
    string local((const char *)body.data(), n);
    return str_local_to_utf8(local);
}

JZWebFetchTool::JZWebFetchTool()
{
    ToolDefine def;
    def.name = "web_fetch";
    def.description = "抓取网页正文并以纯文本返回（按 max_bytes 截断，不是原始 HTML）。仅 http/https。";
    def.parameters.push_back(makeParam("url", ParamType::String, "要抓取的网页 URL（http/https）"));
    def.parameters.push_back(makeParam("max_bytes", ParamType::Number,
                                       "返回正文的最大字节数（UTF-8 字节），默认 20000，最多 200000；"
                                       "中文 1 字 3 字节"));
    def.required_parameters.push_back("url");
    setToolDefine(def);
}

void JZWebFetchTool::setNetworkAccessManager(JZNetworkAccessManager *net)
{
    m_net = net;
}

void JZWebFetchTool::call(const ToolCall &params)
{
    string url = str_trimmed(params.params.get("url", "").asString());
    if (url.empty())
    {
        finish(params, false, "参数 url 不能为空");
        return;
    }

    JZUrl u(url);
    if (!u.isValid())
    {
        finish(params, false, "url:\"" + url + "\" 无效");
        return;
    }

    string scheme = u.scheme();
    for (char &c : scheme) c = (char)::tolower((unsigned char)c);
    if (scheme != "http" && scheme != "https")
    {
        finish(params, false, "仅支持 http/https 链接，不支持: " + (scheme.empty() ? "(无协议)" : scheme));
        return;
    }

    int maxBytes = params.params.get("max_bytes", 20000).asInt();
    if (maxBytes < 500) maxBytes = 500;
    if (maxBytes > 200000) maxBytes = 200000;

    // 每次调用一份上下文（并行安全）。⚠ 以前这里是"取消上一次仍在进行中的请求"：
    //   模型一轮里并发抓多个链接时，后一个会把前一个的请求 close 掉 ⇒ 前一个的结果丢了
    //   ⇒ agent 一直等它 ⇒ 整轮停住。现在各调用各有各的 ctx/reply, 谁也不取消谁。
    auto ctx = std::make_shared<FetchCall>();
    ctx->ctxId = ++m_ctxIdGen;
    ctx->call = params;
    ctx->maxBytes = maxBytes;
    m_calls[ctx->ctxId] = ctx;

    // 共享管理器必须由调用方注入（setNetworkAccessManager），未注入属于非法使用
    JZ_ASSERT(m_net);

    JZNetworkRequest req(url);
    req.setHeader(JZNetworkRequest::UserAgentHeader, "JZCodeAgent/1.0");
    req.setHeader(JZNetworkRequest::AcceptHeader, "text/html,application/xhtml+xml,application/xml,text/plain;q=0.9,*/*;q=0.8");

    JZNetworkReply *reply = m_net->get(req);
    if (!reply)
    {
        finishFetch(ctx, false, "创建网络请求失败");
        return;
    }
    ctx->reply = reply;
    reply->setFollowRedirects(true);
    reply->setRedirectPolicy(JZNetworkReply::AllAllowed);
    reply->setMaxRedirects(5);
    reply->setTimeOut(30000);

    connect(&reply->sigFinished, this, [this, ctx, reply]()
    {
        if (ctx->reply != reply)   // 本次调用已被取消：忽略这条旧回调
            return;
        ctx->reply = nullptr;
        handleReply(ctx, reply);
    });
}

// 取消某次调用：只关掉它自己的在途请求
void JZWebFetchTool::cancel(const std::string &id)
{
    for (auto it = m_calls.begin(); it != m_calls.end(); ++it)
    {
        if (it->second->call.id != id)
            continue;
        auto ctx = it->second;
        m_calls.erase(it);
        if (ctx->reply)
        {
            auto reply = ctx->reply;
            ctx->reply = nullptr;
            reply->close();
        }
        return;
    }
    JZCodeTool::cancel(id);
}

void JZWebFetchTool::finishFetch(const std::shared_ptr<FetchCall> &ctx, bool ok, const std::string &text)
{
    finish(ctx->call, ok, text);
    m_calls.erase(ctx->ctxId);
}

void JZWebFetchTool::handleReply(const std::shared_ptr<FetchCall> &ctx, JZNetworkReply *reply)
{
    JZNetworkReply::NetworkError err = reply->error();
    if (err != JZNetworkReply::NoError && err != JZNetworkReply::None)
    {
        finishFetch(ctx, false, "网页抓取失败: " + reply->errorString());
        return;
    }
    int code = reply->httpStatusCode();
    if (code < 200 || code >= 300)
    {
        finishFetch(ctx, false, "网页返回 HTTP " + to_string(code) +
               (code == 0 ? "（无法连接，请检查网络/代理设置）" : string()));
        return;
    }

    string ctype = reply->header("content-type");
    string mime = ctype;
    size_t sc = mime.find(';');
    if (sc != string::npos)
        mime = mime.substr(0, sc);
    for (char &c : mime) c = (char)::tolower((unsigned char)c);

    if (!mime.empty())
    {
        bool binary = mime.find("image/") == 0 || mime.find("audio/") == 0 ||
                      mime.find("video/") == 0 || mime == "application/pdf" ||
                      mime == "application/zip" || mime == "application/octet-stream" ||
                      mime.find("font/") == 0;
        if (binary)
        {
            finishFetch(ctx, false, "不支持抓取该类型的资源: " + mime);
            return;
        }
    }

    JZByteArray raw = reply->readAll();
    const int kMaxRaw = 5 * 1024 * 1024;   // 5MB 上限，避免大文件撑爆内存
    if (raw.size() > kMaxRaw)
        raw = raw.left(kMaxRaw);

    // 取 charset（去除首尾引号）
    string charset;
    size_t cpos = ctype.find("charset=");
    if (cpos != string::npos)
        charset = ctype.substr(cpos + 8);
    charset = str_trimmed(charset);
    if (!charset.empty() && (charset.front() == '"' || charset.front() == '\''))
        charset = charset.substr(1);
    if (!charset.empty() && (charset.back() == '"' || charset.back() == '\''))
        charset.pop_back();

    string text = fetchDecode(raw, charset);

    // 仅对 html/xml 做标签清洗；纯文本/json 等原样返回
    bool isHtml = mime.find("html") != string::npos ||
                  mime.find("xml") != string::npos ||
                  text.find("<!doctype") != string::npos ||
                  text.find("<html") != string::npos;
    if (isHtml)
        text = JZHtmlText::toText(text);   // 清洗实现见 JZHtmlText(注释/script 丢弃 + JZXml 取文本)

    // 截断: 按**字节**, 但落点必须退回码点边界 —— 直接 substr 会留半个汉字,
    // 进 json/模型就是 U+FFFD(显示成 ? 或 �)。str_utf8_truncate 就是干这个的。
    bool cut = false;
    if ((int)text.size() > ctx->maxBytes)
    {
        text = str_utf8_truncate(text, (size_t)ctx->maxBytes);
        cut = true;
    }

    if (text.empty())
    {
        finishFetch(ctx, true, "页面未解析出可读文本内容（可能是纯脚本页面或需要登录）。");
        return;
    }

    string header = "网页正文（来自 " + ctx->call.params.get("url", "").asString() +
                    "，约 " + to_string(text.size()) + " 字节）:\n";
    if (cut)
        header += "（已达 max_bytes 上限 " + to_string(ctx->maxBytes) + " 字节，后面还有内容未取）\n";
    finishFetch(ctx, true, header + text);
}
