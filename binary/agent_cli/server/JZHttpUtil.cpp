// JZHttpUtil 的实现 —— 见 JZHttpUtil.h 的说明。
#include "JZHttpUtil.h"

#include "JZStd.h"            // str_toLower / str_trimmed
#include "JZApplication.h"
#include "JZObjectPointer.h"
#include "JZThread.h"
#include "JZThreadPool.h"

#include <fstream>
#include <sstream>

using namespace std;

// 动态 JSON 响应的 gzip 等级: 高并发下 CPU 争用主要来自每个响应各自 gzip,
// level 3 走 tdefl 贪心解析、吞吐约翻倍而体积仅略增, 只降 server 回包不影响其它模块。
static const int kJsonGzipLevel = 3;

// ---------------------------------------------------------------------------
// 回包
// ---------------------------------------------------------------------------
void respondJson(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                 const Json::Value &v, const JZHttpCookie *cookie)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(code);

    // 错误响应统一成 {"error": "..."}(见头文件说明)
    Json::Value body = v;
    if (code >= 400 && v.isString())
    {
        body = Json::Value(Json::objectValue);
        body["error"] = v;
    }
    resp.setJson(Json::FastWriter().write(body));
    if (cookie)
        resp.setCookie(*cookie);
    resp.applyContentEncoding(req.header("Accept-Encoding"), kJsonGzipLevel);
    client->response(resp.toByteArray());
}

void respondJsonAsync(JZHttpServerClient *client, int code, const Json::Value &v,
                      const string &acceptEncoding)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setJson(Json::FastWriter().write(v));
    resp.applyContentEncoding(acceptEncoding, kJsonGzipLevel);
    client->response(resp.toByteArray());
}

void respondJsonPooled(JZThreadPool *pool, JZHttpServerClient *client,
                       const string &acceptEncoding, int code,
                       const Json::Value &v, const JZHttpCookie *cookie)
{
    if (!pool || !client)
    {
        respondJsonAsync(client, code, v, acceptEncoding);
        return;
    }
    // 主线程拷走所有需要的不可变数据(Json::Value 已构造完, 不再碰共享状态)
    JZObjectPointer guard = client->guardPointer();   // client 中途断开则跳过回包
    JZHttpReqTimer *timer = client->reqTimer();
    Json::Value body = v;
    if (code >= 400 && body.isString())
    {
        Json::Value e(Json::objectValue);
        e["error"] = body.asString();
        body = e;
    }
    JZHttpRespone resp;
    resp.setStatusCode(code);
    if (cookie)
        resp.setCookie(*cookie);

    // worker: 纯 CPU 的 FastWriter + gzip, 不碰任何 server 共享状态 / JZHttpServerClient
    pool->start([guard, timer, resp, body, acceptEncoding]() {
        JZHttpRespone r = resp;
        r.setJson(Json::FastWriter().write(body));
        r.applyContentEncoding(acceptEncoding, kJsonGzipLevel);
        JZByteArray bytes = r.toByteArray();
        // socket 写入和计时打点必须回主线程(client 线程亲和; timer 无锁)
        runOnThread(jzApp->mainThread(), [guard, timer, bytes]() {
            if (!guard)
                return;
            if (timer)
                timer->mark("serialize");
            JZHttpServerClient *c = static_cast<JZHttpServerClient *>(guard.object());
            c->response(bytes);   // -> write(...,true) -> sendFinished -> finishReqTimer
        });
    });
}

void respondText(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                 const string &text, const string &ctype, const string &cacheControl,
                 const string &vary)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setContentType(ctype);
    if (!cacheControl.empty())
        resp.setHeader("Cache-Control", cacheControl);
    // 同一 URL 按 UA 返回不同 HTML: 中间有代理/缓存时必须声明 Vary
    if (!vary.empty())
        resp.setHeader("Vary", vary);
    resp.setBody(text);
    client->response(resp, req);
}

void redirectToLogin(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(302);
    resp.setHeader("Location", "/login?next=" + req.path());
    resp.setText("需要登录，正在跳转…");
    client->response(resp, req);
}

bool requirePost(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!client)
        return req.method() == JZHttpRequest::POST;
    if (req.method() == JZHttpRequest::POST)
        return true;

    JZHttpRespone resp;
    resp.setStatusCode(405);
    resp.setHeader("Allow", "POST");
    resp.setJson(Json::FastWriter().write(Json::Value(
        "该接口只接受 POST(收到 " + req.methodString() + ")")));
    client->response(resp, req);
    return false;
}

// ---------------------------------------------------------------------------
// 来源判定
// ---------------------------------------------------------------------------
bool isClientHttps(const JZHttpRequest &req, bool backendTls)
{
    if (backendTls)
        return true;

    string proto = req.header("X-Forwarded-Proto");
    const size_t comma = proto.find(',');
    if (comma != string::npos)
        proto = proto.substr(0, comma);
    return str_toLower(str_trimmed(proto)) == "https";
}

static bool looksLikeIpAddress(const string &s)
{
    if (s.empty() || s.size() > 45)   // IPv6 文本形式最长 45 字符
        return false;
    for (size_t i = 0; i < s.size(); i++)
    {
        const char c = s[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F') || c == '.' || c == ':';
        if (!ok)
            return false;
    }
    return true;
}

string clientIpOf(const JZHttpRequest &req, const string &peerIp, bool trustProxy)
{
    if (!trustProxy)
        return peerIp;

    const string xff = req.header("X-Forwarded-For");
    if (xff.empty())
        return peerIp;

    const size_t comma = xff.find(',');
    const string first = str_trimmed((comma == string::npos) ? xff : xff.substr(0, comma));
    return looksLikeIpAddress(first) ? first : peerIp;
}

bool isCrossSiteRequest(const JZHttpRequest &req)
{
    const string sfs = str_toLower(str_trimmed(req.header("Sec-Fetch-Site")));
    if (!sfs.empty())
        return sfs == "cross-site";

    const string host = str_toLower(str_trimmed(req.header("Host")));
    static const char *kSourceHeaders[] = {"Origin", "Referer"};
    for (const char *name : kSourceHeaders)
    {
        const string v = str_toLower(str_trimmed(req.header(name)));
        if (v.empty())
            continue;
        const size_t scheme = v.find("://");
        if (scheme == string::npos)
            continue;      // "null"(sandbox iframe) 之类: 判不出来, 交给 token
        const size_t slash = v.find('/', scheme + 3);
        const string src = v.substr(scheme + 3,
                                    (slash == string::npos ? v.size() : slash) - scheme - 3);
        if (!src.empty() && src != host)
            return true;
        if (!src.empty())
            return false;  // 同源, 不用再看下一个头
    }
    return false;
}

// ---------------------------------------------------------------------------
// SSE
// ---------------------------------------------------------------------------
string makeSseFrame(const string &event, const string &payload)
{
    string frame;
    if (!event.empty())
        frame += "event: " + event + "\n";
    string data;
    data.reserve(payload.size());
    for (char c : payload)
        data += (c == '\n' || c == '\r') ? ' ' : c;   // SSE 帧里 data 必须单行
    frame += "data: " + data + "\n\n";
    return frame;
}

string sseChunk(const string &frame)
{
    char head[32];
    snprintf(head, sizeof(head), "%x\r\n", (unsigned)frame.size());
    return string(head) + frame + "\r\n";
}

// ---------------------------------------------------------------------------
// JSON 小工具
// ---------------------------------------------------------------------------
bool parseJsonText(const string &text, Json::Value &out)
{
    Json::Reader reader;
    return reader.parse(text, out) && !out.isNull();
}

string toJsonLine(const Json::Value &v)
{
    string s = Json::FastWriter().write(v);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

// hub 包里的 data 可能是 JSON 对象/字符串, 也可能被上游裁过而不合法; 一律归成 Value,
// 文本太长就截断(事件序列要落库, 一条巨型日志会撑爆 payload_json)。
Json::Value looseJson(const string &text)
{
    if (text.empty())
        return Json::Value(Json::objectValue);
    Json::Value v;
    if (parseJsonText(text, v))
        return v;
    return Json::Value(text.size() > 4000 ? text.substr(0, 4000) + "…" : text);
}

Json::Value jsonStringArray(const vector<string> &items)
{
    Json::Value arr(Json::arrayValue);
    for (const auto &s : items)
    {
        Json::Value v;
        arr.append(parseJsonText(s, v) ? v : Json::Value(s));
    }
    return arr;
}

Json::Value jsonStringArrayFrom(const vector<string> &items, size_t begin, size_t end)
{
    Json::Value arr(Json::arrayValue);
    if (end > items.size())
        end = items.size();
    for (size_t i = begin; i < end; ++i)
    {
        Json::Value v;
        arr.append(parseJsonText(items[i], v) ? v : Json::Value(items[i]));
    }
    return arr;
}

string messageText(const Json::Value &body)
{
    const Json::Value &msg = body.get("message", Json::Value::null);
    if (msg.isObject())
    {
        const Json::Value &parts = msg.get("parts", Json::Value::null);
        if (parts.isArray())
        {
            string text;
            for (Json::ArrayIndex i = 0; i < parts.size(); ++i)
            {
                const string one = parts[i].get("text", "").asString();
                if (!text.empty() && !one.empty()) text += "\n";
                text += one;
            }
            return text;
        }
    }
    return string();
}

bool readTextFile(const string &path, string &out)
{
    out.clear();
    ifstream ifs(path, ios::binary);
    if (!ifs)
        return false;
    stringstream ss;
    ss << ifs.rdbuf();
    out = ss.str();
    return !out.empty();
}