#include "JZKnowledgeModule.h"

#include "JZAgentCliServer.h"     // agentOf(conn) / sendPack(回 ack)
#include "JZAgentHttpServer.h"    // auth()->adminGuard
#include "JZAuthModule.h"
#include "JZHttpServer.h"         // JZHttpServerClient / JZHttpRequest
#include "JZHttpUtil.h"           // respondJson / respondJsonAsync / requirePost / parseJsonText
#include "JZHtmlText.h"           // 网页正文清洗(与 web_fetch 同一份实现)
#include "JZNetworkAccessManager.h"
#include "JZNetworkReply.h"
#include "JZNetworkRequest.h"
#include "JZUrl.h"
#include "JZDebug.h"
#include "JZPlatform.h"           // getTickCountMs(抓网页的兜底巡检)
#include "JZStd.h"

#include <cstdint>
#include <string>
#include <vector>

using namespace std;

namespace {

// 网页抓取的原始响应上限: 与 web_fetch 同一口径(5MB)。再大就不是"正文"了, 存进去只会
// 让后续每一条检索都白扫。
const int kMaxRawBytes = 5 * 1024 * 1024;
// 入库正文上限: 知识库是"人挑过的文档", 不是爬虫落盘。超过它多半是整站抓下来了 ——
// 拒绝并说清原因, 别把库撑成垃圾场(要的不是"能存", 是"搜得到")。
const int kMaxBodyBytes = 4 * 1024 * 1024;
// 网页抓取超时: 与 web_fetch 一致(30s)。
const int kFetchTimeoutMs = 30000;

string bodyText(const JZHttpRequest &req)
{
    const JZByteArray &b = req.body();
    return string(b.constData(), b.size());
}

// 响应字节 -> UTF-8 文本。
//   utf-8 / 未声明: 原样(页面就是 UTF-8, 不做无谓转换);
//   其它(GBK/GB2312/BIG5…): 按系统本地代码页尽力转换 —— 中文 Windows 的 ACP 就是 936,
//   正好能解 GBK; 非中文系统上只能尽力而为(与 web_fetch 的 fetchDecode 同一取舍)。
string decodeBody(const JZByteArray &body, const string &charset)
{
    const int64_t n = body.size();
    if (n <= 0)
        return string();

    string lower = charset;
    for (char &c : lower)
        c = (char)::tolower((unsigned char)c);

    const bool utf8 = lower.empty() || lower.find("utf-8") != string::npos ||
                      lower.find("utf8") != string::npos;
    if (utf8)
        return string(body.constData(), (size_t)n);

    return str_local_to_utf8(string(body.constData(), (size_t)n));
}

// content-type 里的 charset 取值(去掉首尾引号)
string charsetOf(const string &contentType)
{
    string charset;
    const size_t pos = contentType.find("charset=");
    if (pos == string::npos)
        return charset;
    charset = str_trimmed(contentType.substr(pos + 8));
    if (!charset.empty() && (charset.front() == '"' || charset.front() == '\''))
        charset.erase(charset.begin());
    if (!charset.empty() && (charset.back() == '"' || charset.back() == '\''))
        charset.pop_back();
    return charset;
}

string mimeOf(const string &contentType)
{
    string mime = contentType;
    const size_t sc = mime.find(';');
    if (sc != string::npos)
        mime = mime.substr(0, sc);
    mime = str_trimmed(mime);
    for (char &c : mime)
        c = (char)::tolower((unsigned char)c);
    return mime;
}

// 这个 mime 是不是"没法当正文读"的二进制
bool isBinaryMime(const string &mime)
{
    if (mime.empty())
        return false;
    return mime.find("image/") == 0 || mime.find("audio/") == 0 ||
           mime.find("video/") == 0 || mime == "application/pdf" ||
           mime == "application/zip" || mime == "application/octet-stream" ||
           mime.find("font/") == 0;
}

// 正文里明显是 HTML 就清洗一遍(纯文本/markdown 原样)。
// 为什么要清洗: 存进去的是"给人读的正文", 标签进库既占空间又会污染关键词打分
// (标签名会被当成词命中); 纯文本判定宽松点没关系 —— JZHtmlText 对无标签文本是幂等的。
string cleanIfHtml(const string &text)
{
    const string head = text.substr(0, 4096);
    const bool looksHtml = head.find("<!doctype") != string::npos ||
                           head.find("<html") != string::npos ||
                           head.find("<body") != string::npos;
    return looksHtml ? JZHtmlText::toText(text) : text;
}

Json::Value docJson(const JZKbDoc &d)
{
    Json::Value o(Json::objectValue);
    o["id"] = d.id;
    o["kind"] = d.kind;
    o["kindName"] = JZKnowledgeStore::kindName(d.kind);
    o["title"] = d.title;
    o["source"] = d.source;      // web = 源 URL; text = 入库时的本地路径(可空)
    o["url"] = d.url;
    o["chars"] = d.chars;
    o["chunks"] = d.chunks;
    o["createdAt"] = (Json::Int64)d.createdAt;
    o["updatedAt"] = (Json::Int64)d.updatedAt;
    return o;
}

// 一条命中 -> JSON。HTTP 回包与 cli 回包来自同一个 jz_hub::KnowledgeHit 结构
// (fillSearchResult 是唯一转换点), 所以这里只有这一份字段口径。
Json::Value hitJson(const jz_hub::KnowledgeHit &h)
{
    Json::Value o(Json::objectValue);
    o["docId"] = h.docId;
    o["seq"] = h.seq;
    o["docTitle"] = h.docTitle;
    o["kind"] = h.kind;
    o["source"] = h.source;
    o["chunkTitle"] = h.chunkTitle;
    o["snippet"] = h.snippet;
    o["score"] = h.score;
    return o;
}

} // namespace

JZKnowledgeModule::JZKnowledgeModule(JZServerContext *ctx, JZAgentHttpServer *srv,
                                     JZObject *parent)
    : JZServerModule(ctx, srv, parent)
{
}

JZKnowledgeModule::~JZKnowledgeModule()
{
    // 在途的网页抓取: **先整体摘表**, 再收 reply。顺序不能反 —— close() 会同步触发
    // sigFinished -> onWebFetched, 表里还在它就会顺手 deleteLater 掉 reply, 这里再 delete
    // 就是二次释放。摘空之后回调查不到上下文, 直接返回。
    map<int, WebFetchCtx> waits;
    waits.swap(m_webFetches);
    for (auto &kv : waits)
    {
        if (!kv.second.reply)
            continue;
        // 这里不 deleteLater: 对象正在析构, 投递删除事件没意义(还要等事件循环转一圈)
        kv.second.reply->close();
        delete kv.second.reply;
    }

    delete m_store;
    m_store = nullptr;
}

bool JZKnowledgeModule::openStore(string &error)
{
    if (m_store)
        return true;
    m_store = new JZKnowledgeStore(m_ctx->dataDir());
    if (!m_store->open(&error))
    {
        delete m_store;
        m_store = nullptr;
        // 知识库是可选的: 不让整台 server 起不来(见头文件注释)
        jzWarning() << "知识库未启用:" << error.c_str();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 检索 / 取全文的取值口径(cli 回包与 HTTP 回包共用)
// ---------------------------------------------------------------------------

void JZKnowledgeModule::fillSearchResult(const string &query, int limit,
                                         jz_hub::KnowledgeResult &out) const
{
    out = jz_hub::KnowledgeResult();
    out.action = "search";
    if (!m_store || !m_store->isOpen())
    {
        out.error = "知识库未打开(服务端 knowledge.db 不可用)";
        return;
    }
    if (str_trimmed(query).empty())
    {
        out.error = "query 不能为空";
        return;
    }
    const vector<JZKbHit> hits = m_store->search(query, limit, 0);
    out.found = !hits.empty();
    for (size_t i = 0; i < hits.size(); ++i)
    {
        jz_hub::KnowledgeHit h;
        h.docId = hits[i].docId;
        h.seq = hits[i].seq;
        h.docTitle = hits[i].docTitle;
        h.kind = hits[i].kind;
        h.source = hits[i].source;
        h.chunkTitle = hits[i].chunkTitle;
        h.snippet = hits[i].snippet;
        h.score = hits[i].score;
        out.hits.push_back(h);
    }
}

void JZKnowledgeModule::fillFetchResult(int docId, int seq, int maxBytes,
                                        jz_hub::KnowledgeResult &out) const
{
    out = jz_hub::KnowledgeResult();
    out.action = "fetch";
    if (!m_store || !m_store->isOpen())
    {
        out.error = "知识库未打开(服务端 knowledge.db 不可用)";
        return;
    }
    if (docId <= 0)
    {
        out.error = "docId 必须给(检索结果里的 docId)";
        return;
    }
    if (maxBytes <= 0)
        maxBytes = 8000;
    if (maxBytes > 200000)
        maxBytes = 200000;

    JZKbDoc d;
    if (!m_store->fetchDoc(docId, d))
    {
        out.found = false;
        out.error = "没有这篇知识(docId=" + to_string(docId) + "), 可能已被删除";
        return;
    }

    out.found = true;
    out.docId = d.id;
    out.docTitle = d.title;
    out.kind = d.kind;
    out.source = d.source;
    out.chunks = d.chunks;

    if (seq >= 0)
    {
        // 取某一块: 检索命中里带 seq, 想知道"这一块完整讲了什么"时用
        string title, text;
        if (!m_store->fetchChunk(docId, seq, title, text))
        {
            out.found = false;
            out.error = "没有这一块(docId=" + to_string(docId) + ", seq=" + to_string(seq) +
                        ", 共 " + to_string(d.chunks) + " 块)";
            return;
        }
        out.chunkTitle = title;
        out.text = text;
    }
    else
    {
        out.text = d.body;
    }

    // 截断: 回包要过控制面(单包 10MB), 而且工具结果会整段进上下文 ——
    // 必须给模型一个"看到的就是全部"的确定边界, 而不是偶尔被包大小静默掐掉。
    // 按**字节**截, 但落点退回码点边界(直接 substr 会留半个汉字 ⇒ json 里变成 U+FFFD 乱码)。
    if ((int)out.text.size() > maxBytes)
    {
        out.text = str_utf8_truncate(out.text, (size_t)maxBytes);
        out.truncated = true;
    }
}

// ---------------------------------------------------------------------------
// cli 工具: 控制面 knowledgeReq -> knowledgeAck
// ---------------------------------------------------------------------------

void JZKnowledgeModule::onCliKnowledgeReq(uint64_t conn, const string &reqId,
                                          const jz_hub::KnowledgeReq &req)
{
    JZHubPackKnowledgeAck ack;
    ack.reqId = reqId;

    // 归属校验: 控制面口令是所有 cli 共用的一份, 不认身份。知识库是这台 server 的
    // 全量知识(可能含内部文档), 只允许**已登记在线的 agent** 查(与 group_info 同一道门)。
    const JZCliServerOnlineAgent *ag = m_ctx->cliLink ? m_ctx->cliLink->agentOf(conn) : nullptr;
    if (!ag || ag->agentId.empty())
    {
        ack.ok = false;
        ack.error = "无法识别发起查询的 agent";
        if (m_ctx->cliLink)
            m_ctx->cliLink->sendPack(conn, &ack);
        return;
    }

    const string action = str_trimmed(req.action);
    if (action == "search")
    {
        fillSearchResult(req.query, req.limit, ack.result);
    }
    else if (action == "fetch")
    {
        fillFetchResult(req.docId, req.seq, req.maxBytes, ack.result);
    }
    else
    {
        ack.result.action = action;
        ack.result.error = "不认识的 action: " + action + "(只支持 search / fetch)";
    }

    // 查询本身失败(error 非空)也回 ok=true + 带 error 的 result: 让模型拿到"为什么没查到"
    // 这句话去回答用户, 而不是只看到一条链路层的通用失败。
    ack.ok = true;
    ack.error.clear();
    m_ctx->cliLink->sendPack(conn, &ack);
}

// ---------------------------------------------------------------------------
// 管理 API
// ---------------------------------------------------------------------------

void JZKnowledgeModule::onApiKnowledge(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/knowledge");
    if (!m_srv->auth()->adminGuard(client, req))
        return;
    if (!m_store || !m_store->isOpen())
    {
        respondJson(client, req, 503, Json::Value("知识库未打开(服务端 knowledge.db 不可用)"));
        return;
    }

    const vector<JZKbDoc> docs = m_store->listDocs();
    Json::Value arr(Json::arrayValue);
    for (size_t i = 0; i < docs.size(); ++i)
        arr.append(docJson(docs[i]));
    Json::Value j(Json::objectValue);
    j["docs"] = arr;
    j["count"] = (int)docs.size();
    j["dbFile"] = m_store->dbFile();
    respondJson(client, req, 200, j);
}

void JZKnowledgeModule::onApiKnowledgeSearch(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/knowledge/search");
    if (!m_srv->auth()->adminGuard(client, req))
        return;

    // 关键词可以走 query 也可以走 POST body(都支持: 网页用 GET 简单, 脚本可能带 body)
    string query = req.queryParam("query");
    int limit = str_toInt(req.queryParam("limit"));
    if (req.methodString() == "POST" && !bodyText(req).empty())
    {
        Json::Value body;
        if (parseJsonText(bodyText(req), body) && body.isObject())
        {
            if (query.empty())
                query = body.get("query", "").asString();
            if (limit <= 0)
                limit = body.get("limit", 0).asInt();
        }
    }

    jz_hub::KnowledgeResult r;
    fillSearchResult(query, limit, r);
    if (!r.error.empty())
    {
        respondJson(client, req, 400, Json::Value(r.error));
        return;
    }
    Json::Value hits(Json::arrayValue);
    for (size_t i = 0; i < r.hits.size(); ++i)
        hits.append(hitJson(r.hits[i]));
    Json::Value j(Json::objectValue);
    j["query"] = query;
    j["hits"] = hits;
    j["count"] = (int)r.hits.size();
    respondJson(client, req, 200, j);
}
void JZKnowledgeModule::onApiKnowledgeFetch(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/knowledge/fetch");
    if (!m_srv->auth()->adminGuard(client, req))
        return;

    int docId = str_toInt(req.queryParam("docId"));
    // 不给 seq = 取全文(seq 默认 -1); 给了 0 才是"取第 0 块"
    int seq = req.queryParam("seq").empty() ? -1 : str_toInt(req.queryParam("seq"));
    int maxBytes = str_toInt(req.queryParam("maxBytes"));
    if (req.methodString() == "POST" && !bodyText(req).empty())
    {
        Json::Value body;
        if (parseJsonText(bodyText(req), body) && body.isObject())
        {
            if (docId <= 0)
                docId = body.get("docId", 0).asInt();
            if (body.isMember("seq"))
                seq = body.get("seq", -1).asInt();
            if (maxBytes <= 0)
                maxBytes = body.get("maxBytes", 0).asInt();
        }
    }

    jz_hub::KnowledgeResult r;
    fillFetchResult(docId, seq, maxBytes, r);
    if (!r.found)
    {
        respondJson(client, req, 404, Json::Value(r.error));
        return;
    }
    Json::Value j(Json::objectValue);
    j["docId"] = r.docId;
    j["docTitle"] = r.docTitle;
    j["kind"] = r.kind;
    j["source"] = r.source;
    j["chunks"] = r.chunks;
    j["chunkTitle"] = r.chunkTitle;
    j["text"] = r.text;
    j["truncated"] = r.truncated;
    respondJson(client, req, 200, j);
}

void JZKnowledgeModule::onApiKnowledgeAdd(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/knowledge/add");
    if (!m_srv->auth()->adminGuard(client, req))
        return;
    if (!requirePost(client, req))
        return;
    if (!m_store || !m_store->isOpen())
    {
        respondJson(client, req, 503, Json::Value("知识库未打开(服务端 knowledge.db 不可用)"));
        return;
    }

    Json::Value body;
    if (!parseJsonText(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }

    const string kind = str_trimmed(body.get("kind", "text").asString());
    const string title = body.get("title", "").asString();
    const string source = body.get("source", "").asString();   // text: 来源文件路径(可选)
    const string url = body.get("url", "").asString();
    const string text = body.get("body", "").asString();

    string error;
    int docId = 0;
    if (kind == "text")
    {
        if (!text.empty())
        {
            // 直接给正文(脚本/网页粘贴的场景)
            docId = m_store->addTextDoc(title, source, cleanIfHtml(text), error);
        }
        else
        {
            // 给本地路径: 由 server 自己读盘(admin 专用接口, 与 /api/fs* 同一条信任线)
            const string path = source.empty() ? body.get("path", "").asString() : source;
            if (str_trimmed(path).empty())
            {
                respondJson(client, req, 400,
                            Json::Value("文本知识需要 body(直接给正文)或 source/path(本地文件路径)"));
                return;
            }
            string raw;
            if (!readTextFile(path, raw))
            {
                respondJson(client, req, 400,
                            Json::Value("读不到这个文件(或内容为空): " + path));
                return;
            }
            docId = m_store->addTextDoc(title.empty() ? path : title, path,
                                        cleanIfHtml(raw), error);
        }
    }
    else if (kind == "web")
    {
        if (str_trimmed(url).empty())
        {
            respondJson(client, req, 400, Json::Value("网页知识需要 url(源地址)"));
            return;
        }
        // 网页正文必须由 server 抓一次再存: 存的是"入库那一刻的正文"(网页会变/会 404),
        // 这样检索不依赖外网 —— 搜一次就发一次 HTTP 又慢又不稳, 而且结果会漂。
        if (!text.empty())
        {
            docId = m_store->addWebDoc(title, url, cleanIfHtml(text), error);
        }
        else
        {
            // 没给正文: 由 server 去抓。抓取是异步的, 回包由回调 onWebFetched 负责,
            // 这里无论如何都直接返回(fetchWebThenStore 返回 false 时它自己已经回过包)。
            fetchWebThenStore(client, req, url, title);
            return;
        }
    }
    else
    {
        respondJson(client, req, 400,
                    Json::Value("kind 只能是 text 或 web, 收到: " + kind));
        return;
    }

    if (docId <= 0)
    {
        respondJson(client, req, 400, Json::Value(error.empty() ? string("入库失败") : error));
        return;
    }
    JZKbDoc d;
    m_store->fetchDoc(docId, d);
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["doc"] = docJson(d);
    respondJson(client, req, 200, j);
}

void JZKnowledgeModule::onApiKnowledgeDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/knowledge/delete");
    if (!m_srv->auth()->adminGuard(client, req))
        return;
    if (!requirePost(client, req))
        return;
    if (!m_store || !m_store->isOpen())
    {
        respondJson(client, req, 503, Json::Value("知识库未打开(服务端 knowledge.db 不可用)"));
        return;
    }

    int docId = str_toInt(req.queryParam("docId"));
    Json::Value body;
    if (parseJsonText(bodyText(req), body) && body.isObject())
    {
        if (docId <= 0)
            docId = body.get("docId", 0).asInt();
    }
    if (docId <= 0)
    {
        respondJson(client, req, 400, Json::Value("docId 必须给"));
        return;
    }
    if (!m_store->deleteDoc(docId))
    {
        respondJson(client, req, 404, Json::Value("没有这篇知识(docId=" + to_string(docId) + ")"));
        return;
    }
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["docId"] = docId;
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// 网页抓取(异步) -> 入库
// ---------------------------------------------------------------------------

void JZKnowledgeModule::fetchWebThenStore(JZHttpServerClient *client, const JZHttpRequest &req,
                                          const string &url, const string &title)
{
    JZUrl u(url);
    if (!u.isValid())
    {
        respondJson(client, req, 400, Json::Value("url 无效: " + url));
        return;
    }
    string scheme = u.scheme();
    for (char &c : scheme)
        c = (char)::tolower((unsigned char)c);
    if (scheme != "http" && scheme != "https")
    {
        respondJson(client, req, 400,
                    Json::Value("只支持 http/https 链接, 收到: " +
                                (scheme.empty() ? string("(无协议)") : scheme)));
        return;
    }

    if (!m_net)
    {
        // 代理: server 的 config.json 里目前没有 proxy 段(cli 侧的 network.proxy 是另一处配置),
        // 所以这里直连。部署环境要出网才能抓网页时, 是配在机器级(系统代理)还是给 server 加
        // 一个 proxy 字段 —— 那是一个独立决定, 不在知识库这一版里顺手加。
        m_net = new JZNetworkAccessManager(this);
    }

    // 每次入库一份上下文(并行安全: 管理员连点两次不会互相取消)
    const int ctxId = ++m_webSeq;
    WebFetchCtx ctx;
    ctx.client = client;
    ctx.guard = client ? client->guardPointer() : JZObjectPointer();
    ctx.acceptEncoding = req.header("Accept-Encoding");
    ctx.url = url;
    ctx.title = title;
    // 抓取超时 30s + 20s 余量: 到点还没回调就由巡检收尾(见 reapStuckWebFetches)
    ctx.deadline = JZPlatform::getTickCountMs() + kFetchTimeoutMs + 20000;
    m_webFetches[ctxId] = ctx;

    JZNetworkRequest nreq(url);
    nreq.setHeader(JZNetworkRequest::UserAgentHeader, "JZKnowledgeIndexer/1.0");
    nreq.setHeader(JZNetworkRequest::AcceptHeader,
                   "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");

    JZNetworkReply *reply = m_net->get(nreq);
    if (!reply)
    {
        m_webFetches.erase(ctxId);
        respondJson(client, req, 500, Json::Value("创建网络请求失败"));
        return;
    }
    reply->setFollowRedirects(true);
    reply->setRedirectPolicy(JZNetworkReply::AllAllowed);
    reply->setMaxRedirects(5);
    reply->setTimeOut(kFetchTimeoutMs);
    m_webFetches[ctxId].reply = reply;

    connect(&reply->sigFinished, this, [this, ctxId, reply]()
    {
        onWebFetched(ctxId, reply);
    });
}

// 抓取的统一收尾: 从表里摘掉上下文, 回一个失败回包(或交给调用方自定义)。
//   httpCode <= 0 表示"不回包"(页面已经关了) —— 但上下文照样要摘掉, 否则泄漏。
void JZKnowledgeModule::dropWebFetch(int ctxId, int httpCode, const string &error)
{
    auto it = m_webFetches.find(ctxId);
    if (it == m_webFetches.end())
        return;
    WebFetchCtx ctx = it->second;
    m_webFetches.erase(it);
    // ⚠ 先摘表再 close: close() 会**同步**触发 sigFinished -> onWebFetched, 那时表里
    //   已经没有这条上下文, 它只返回不动 reply(见那边的注释) —— 否则会 deleteLater 两次
    //   (deleteLater 不幂等, 投两个删除事件就是 double free)。
    if (ctx.reply)
    {
        ctx.reply->close();
        ctx.reply->deleteLater();
    }
    if (httpCode <= 0)
        return;
    // 页面已经关掉(guard 失效)就不再回包: 往一个死了的 socket 写没有意义
    JZHttpServerClient *client = ctx.guard ? ctx.client : nullptr;
    if (!client)
        return;
    if (client->reqTimer())
        client->reqTimer()->mark("wait_web");
    respondJsonAsync(client, httpCode, Json::Value(error), ctx.acceptEncoding);
}

void JZKnowledgeModule::onWebFetched(int ctxId, JZNetworkReply *reply)
{
    auto it = m_webFetches.find(ctxId);
    if (it == m_webFetches.end())
    {
        // 表里没有 = 这个上下文已经被别人收过尾(巡检 dropWebFetch / 模块析构)。
        // 收尾方负责把 reply 收掉, 这里**不能**再 deleteLater 一次。
        return;
    }
    WebFetchCtx ctx = it->second;
    m_webFetches.erase(it);

    // 本函数里所有"失败路径"都走 finish 回调: 摘表已在上面做过, 这里只负责回包。
    auto finish = [&](int code, const Json::Value &v)
    {
        if (reply)
            reply->deleteLater();
        JZHttpServerClient *client = ctx.guard ? ctx.client : nullptr;
        if (!client)
            return;                     // 页面已经关了, 没人收这条回包
        if (client->reqTimer())
            client->reqTimer()->mark("wait_web");
        respondJsonAsync(client, code, v, ctx.acceptEncoding);
    };

    if (!reply)
    {
        finish(500, Json::Value("网页抓取上下文丢失"));
        return;
    }

    const JZNetworkReply::NetworkError err = reply->error();
    if (err != JZNetworkReply::NoError && err != JZNetworkReply::None)
    {
        finish(502, Json::Value("抓取失败: " + reply->errorString()));
        return;
    }
    const int code = reply->httpStatusCode();
    if (code < 200 || code >= 300)
    {
        finish(502, Json::Value("抓取失败: 网页返回 HTTP " + to_string(code) +
                               (code == 0 ? "（无法连接，请检查网络设置）" : string())));
        return;
    }

    const string ctype = reply->header("content-type");
    const string mime = mimeOf(ctype);
    if (isBinaryMime(mime))
    {
        finish(400, Json::Value("不支持入库该类型的资源: " + mime));
        return;
    }

    JZByteArray raw = reply->readAll();
    if (raw.size() > kMaxRawBytes)
        raw = raw.left(kMaxRawBytes);
    string text = decodeBody(raw, charsetOf(ctype));

    // 正文清洗: content-type 说 html/xml 就走 JZHtmlText(与 web_fetch 同一份实现);
    // 说不准的时候看内容像不像 HTML —— 存进去的是"给人读的正文", 标签进库既占空间
    // 也会污染关键词打分(标签名会被当成词命中)。
    const bool declaredHtml = mime.find("html") != string::npos ||
                              mime.find("xml") != string::npos;
    text = declaredHtml ? JZHtmlText::toText(text) : cleanIfHtml(text);

    if ((int)text.size() > kMaxBodyBytes)
        text = text.substr(0, (size_t)kMaxBodyBytes);

    if (str_trimmed(text).empty())
    {
        finish(400, Json::Value("网页未解析出可读正文(可能是纯脚本页面或需要登录), 没有可索引的内容"));
        return;
    }
    if (!m_store || !m_store->isOpen())
    {
        finish(503, Json::Value("知识库未打开(服务端 knowledge.db 不可用)"));
        return;
    }

    string error;
    const int docId = m_store->addWebDoc(ctx.title.empty() ? ctx.url : ctx.title,
                                         ctx.url, text, error);
    if (docId <= 0)
    {
        finish(400, Json::Value(error.empty() ? string("入库失败") : error));
        return;
    }

    JZKbDoc d;
    m_store->fetchDoc(docId, d);
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["doc"] = docJson(d);
    finish(200, j);
}

void JZKnowledgeModule::reapStuckWebFetches()
{
    // reply 自己有 30s 超时, 正常路径一定会回调 onWebFetched —— 这里只兜"回调没来"
    // 这种不该发生的情况: 挂着的上下文攒着不放, 客户端也永远收不到回包。
    if (m_webFetches.empty())
        return;
    const int64_t now = JZPlatform::getTickCountMs();
    vector<int> dead;
    for (auto &kv : m_webFetches)
        if (kv.second.deadline > 0 && now > kv.second.deadline)
            dead.push_back(kv.first);
    for (size_t i = 0; i < dead.size(); ++i)
        dropWebFetch(dead[i], 504, "抓取网页超时(服务端没有拿到响应)");
}
