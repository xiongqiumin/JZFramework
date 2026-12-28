// JZFsModule 实现 —— 见 JZFsModule.h。
#include "JZFsModule.h"

#include "JZAgentHttpServer.h"
#include "JZAgentCliServer.h"     // spaceRootDir / connOf / sendPack
#include "JZAgentHubPacket.h"     // JZHubPackFsReq / FsRes / GroupInfoAck
#include "JZAuthModule.h"         // sessionOf
#include "JZChatModule.h"         // chatSpaceOfChannel / findBot(群信息归属校验)
#include "JZHttpUtil.h"
#include "JZHubJson.h"
#include "JZHttpServer.h"
#include "JZFileOps.h"            // 本机执行的文件操作(与远端 cli 同一套语义)
#include "JZCodeTools.h"          // codeNormalizePath
#include "JZDir.h"
#include "JZFileInfo.h"
#include "JZFile.h"
#include "JZPlatform.h"
#include "JZDebug.h"
#include "JZStd.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

using namespace std;

const char *kChatPublicSpaceId = "public";

// 群空间目录扫描: 递归列出 <dir> 下所有文件, rel 是相对群目录的路径("default/x.html")。
// left 是剩余条数预算(调用方给的硬上限), 到 0 就停 —— 结果要进提示词, 不能无界。
static void collectSpaceFiles(const string &dir, const string &rel, Json::Value &out, int &left)
{
    if (left <= 0)
        return;
    JZDir d(dir);
    if (!d.exists())
        return;
    vector<JZFileInfo> list =
        d.entryInfoList(JZDir::Files | JZDir::Dirs | JZDir::NoDotAndDotDot);
    for (size_t i = 0; i < list.size() && left > 0; ++i)
    {
        const string name = list[i].fileName();
        if (name.empty() || name[0] == '.')
            continue;                       // 隐藏文件/临时文件不进清单
        const string childRel = rel.empty() ? name : rel + "/" + name;
        if (list[i].isDir())
        {
            collectSpaceFiles(list[i].filePath(), childRel, out, left);
            continue;
        }
        if (!list[i].isFile())
            continue;
        Json::Value o(Json::objectValue);
        o["path"] = childRel;
        o["size"] = list[i].size();
        o["mtime"] = (Json::Int64)list[i].lastModified();
        out.append(o);
        --left;
    }
}

// 绝对路径 -> 相对群空间根的路径("" = 根本身)。不在根内返回空。
static string spaceRelOf(const string &root, const string &abs)
{
    if (abs.size() <= root.size())
        return string();
    return abs.substr(root.size() + 1);
}

JZFsModule::JZFsModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent)
    : JZServerModule(ctx, srv, parent)
{
}

JZFsModule::~JZFsModule()
{
}

// ---------------------------------------------------------------------------
// 远端文件操作: 把 op 转给 cli, 等它回包(fsRes)再回 HTTP
// ---------------------------------------------------------------------------
bool JZFsModule::fsForward(const string &agentId, const string &op, const Json::Value &body,
                           JZHttpServerClient *client, const string &kind, string &error,
                           const string &acceptEncoding, const PendingFs *pending,
                           const string &data)
{
    error.clear();

    const uint64_t conn = m_ctx->cliLink->connOf(agentId);
    if (conn == 0 || !m_ctx->cliLink->hasHub())
    {
        error = "没有在线的 agent: " + agentId;
        return false;
    }
    JZHubPackFsReq req;
    req.reqId = "fs" + to_string(++m_fsSeq) + "-" + to_string(JZPlatform::getTickCountMs());
    req.op = op;
    {
        // jz_hub_protocol_pb 的 JSON operator>> 是按**必填成员**读的: 少一个字段就 makeError,
        // 后面字段全不读。HTTP 侧每个 op 只带自己要用的字段(如 rename 不带 maxBytes),
        // 直接喂给生成器会让 root/dir/name 全丢 —— 表现就是远端 rename/create 报"缺少 root/path/name"。
        // 这里先把 FsReqBody 的全部字段补齐(缺省值), 再走同一份生成代码。
        Json::Value full(body);
        if (!full.isObject())
            full = Json::Value(Json::objectValue);
        if (!full.isMember("path")) full["path"] = "";
        if (!full.isMember("defaultDir")) full["defaultDir"] = "";
        if (!full.isMember("maxBytes")) full["maxBytes"] = (Json::Int64)0;
        if (!full.isMember("offset")) full["offset"] = (Json::Int64)0;
        if (!full.isMember("root")) full["root"] = "";
        if (!full.isMember("dir")) full["dir"] = "";
        if (!full.isMember("name")) full["name"] = "";
        if (!full.isMember("kind")) full["kind"] = "";
        JZJsonStream bs(&full);
        bs >> req.body;
        if (bs.isError())
        {
            error = "文件操作参数序列化失败: " + bs.errorString();
            return false;
        }
    }
    if (!data.empty())
        req.data = JZByteArray(data.data(), (int)data.size());

    PendingFs p = pending ? *pending : PendingFs();
    p.op = op;
    p.agentId = agentId;
    p.client = client;
    p.kind = kind;
    p.acceptEncoding = acceptEncoding;
    p.deadline = JZPlatform::getTickCountMs() + 15000;  // 远端 cli 可能正在跑任务或分块读, 给 15s
    m_pendingFs[req.reqId] = p;

    // 提交方提前断开: 只丢回包通道, 别把悬空指针留到回包那一刻。
    // raw 续传沿用首次挂的监视(它遍历整个 m_pendingFs, 覆盖新 reqId), 不重复连。
    const bool isContinuation = pending && pending->kind == "raw" && pending->raw.phase > 0;
    if (client && !isContinuation)
    {
        connect(static_cast<JZSignal<JZObject*>*>(&client->sigDestroyed), this, [this](JZObject *obj)
        {
            for (auto &kv : m_pendingFs)
                if (kv.second.client == static_cast<JZHttpServerClient *>(obj))
                    kv.second.client = nullptr;
        });
    }

    jzInfo().noquote().nospace() << "远端文件操作: " << op << " -> " << agentId
                                 << "  req=" << req.reqId;
    m_ctx->cliLink->sendPack(conn, &req);
    return true;
}

int JZFsModule::fsRoute(JZHttpServerClient *client, const JZHttpRequest *req,
                        const string &agentId, const string &op, const Json::Value &body,
                        const string &kind, const PendingFs *pending)
{
    // 统一的报错出口: 有 req 走同步 JSON, 续传时 req 已销毁走异步 buffer
    auto fail = [&](int code, const string &msg)
    {
        if (req)
            respondJson(client, *req, code, Json::Value(msg));
        else
        {
            Json::Value e(Json::objectValue);
            e["error"] = msg;
            respondJsonAsync(client, code, e, pending ? pending->acceptEncoding : string());
        }
    };
    // 没指定 agent: 文件就在 server 本机, 直接读盘
    if (agentId.empty())
        return 0;

    // 指定了 agent 就必须在**它那台机器**上执行: 离线不能悄悄回落到 server 本机的同名路径
    // (内置/外置 cli 都是经 hub 连上来的, 一视同仁走同一条 fsForward)
    if (m_ctx->cliLink->connOf(agentId) == 0)
    {
        fail(503, "agent 不在线: " + agentId);
        return 2;
    }

    const string acceptEncoding = req ? req->header("Accept-Encoding")
                                      : (pending ? pending->acceptEncoding : string());
    string error;
    if (!fsForward(agentId, op, body, client, kind, error, acceptEncoding, pending))
    {
        fail(503, error);
        return 2;
    }
    return 1;                        // 已转发, 等 fsRes 回包
}

void JZFsModule::onHubFsRes(const JZHubPackFsRes &res)
{
    auto it = m_pendingFs.find(res.reqId);
    if (it == m_pendingFs.end())
        return;                     // 已经超时回过 504, 或提交方断了
    PendingFs p = it->second;
    m_pendingFs.erase(it);
    if (!p.client)
        return;
    if (p.client->reqTimer())
        p.client->reqTimer()->mark("wait_fs");

    const string body(res.body.constData(), res.body.size());

    if (p.kind == "raw")
    {
        onRawChunk(p, res.ok, body, (int64_t)res.size, (int64_t)res.mtime, res.error);
        return;
    }

    if (!res.ok)
    {
        Json::Value e(Json::objectValue);
        e["error"] = res.error.empty() ? string("远端文件操作失败") : res.error;
        respondJsonAsync(p.client, 404, e, p.acceptEncoding);
        return;
    }

    // list / create / rename / delete: 回包是结构体的 JZDataStream 二进制, 在这里解成网页要的 JSON
    Json::Value j(Json::objectValue);
    JZByteArray buf(res.body.constData(), res.body.size());
    JZDataStream ds(&buf);
    if (p.op == "list")
    {
        jz_hub::FsListResult list;
        ds >> list;
        j = hubJsonOf(list);
    }
    else if (p.op == "write" || p.op == "upload")
    {
        jz_hub::FsChangeResult change;
        ds >> change;
        j["ok"] = true;
        j["path"] = change.path;
        j["size"] = (Json::Int64)res.size;
    }
    else
    {
        jz_hub::FsChangeResult change;
        ds >> change;
        j["ok"] = true;
        j["path"] = change.path;
        j["kind"] = change.kind;
    }
    if (ds.isError())
    {
        Json::Value e(Json::objectValue);
        e["error"] = "cli 返回的文件结果解不开(协议不匹配?)";
        respondJsonAsync(p.client, 502, e, p.acceptEncoding);
        return;
    }
    respondJsonAsync(p.client, 200, j, p.acceptEncoding);
}

// 超时清扫(由 5s 巡检调用): 远端 cli 掉线/卡住时不能把 HTTP 请求一直挂着
void JZFsModule::reapStuckFs()
{
    if (m_pendingFs.empty())
        return;

    const int64_t now = JZPlatform::getTickCountMs();
    vector<string> dead;
    for (auto &kv : m_pendingFs)
        if (kv.second.deadline > 0 && now > kv.second.deadline)
            dead.push_back(kv.first);

    for (const auto &id : dead)
    {
        auto it = m_pendingFs.find(id);
        if (it == m_pendingFs.end())
            continue;
        JZHttpServerClient *c = it->second.client;
        const string acceptEncoding = it->second.acceptEncoding;
        m_pendingFs.erase(it);
        if (!c)
            continue;
        if (c->reqTimer())
            c->reqTimer()->mark("wait_fs");
        Json::Value e(Json::objectValue);
        e["error"] = "远端 agent 响应超时(可能正在跑任务或已掉线)";
        respondJsonAsync(c, 504, e, acceptEncoding);
    }
}

// ---------------------------------------------------------------------------
// 管理台文件树(/api/fs*, 仅 admin)
// ---------------------------------------------------------------------------
// 目录浏览: GET /api/fs?path=C:/xxx —— 给网页上的"切换目录"用。
void JZFsModule::onApiFs(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs");

    const string agentId = req.queryParam("agentId");
    const string path = req.queryParam("path");

    // 目标 agent 在别的机器上 => 让那台 cli 自己列(控制面转发)
    {
        Json::Value body(Json::objectValue);
        body["path"] = path;
        body["defaultDir"] = string();
        if (fsRoute(client, &req, agentId, "list", body, "json") != 0)
            return;
    }

    // 本机(没指定 agentId / agent 已离线): 直接读盘
    const string def;
    string error;
    JZFileOps::ListResult r;
    if (!JZFileOps::list(path, def, r, error))
    {
        respondJson(client, req, 404, Json::Value(error));
        return;
    }
    // 目录树回包的 JSON 形状(与远端 cli 回包同一份口径)
    Json::Value j(Json::objectValue);
    j["path"] = r.path;
    j["parent"] = r.parent;
    if (!r.home.empty())
        j["home"] = r.home;
    Json::Value dirs(Json::arrayValue);
    for (const auto &d : r.dirs)
    {
        Json::Value one(Json::objectValue);
        one["name"] = d.name;
        one["path"] = d.path;
        dirs.append(one);
    }
    j["dirs"] = dirs;
    Json::Value files(Json::arrayValue);
    for (const auto &f : r.files)
    {
        Json::Value one(Json::objectValue);
        one["name"] = f.name;
        one["path"] = f.path;
        one["size"] = (Json::Int64)f.size;
        one["mtime"] = (Json::Int64)f.mtime;
        files.append(one);
    }
    j["files"] = files;
    Json::Value drives(Json::arrayValue);
    for (const auto &d : r.drives)
        drives.append(d);
    j["drives"] = drives;
    respondJson(client, req, 200, j);
}

// 工作区文件字节通道常量: 远端每次 fsReq read 一块, 受控制面单包 10MB 约束留足余量。
static const int64_t kFsRawProbe = 512 * 1024;   // 首段探总长(预览一次给够)
static const int64_t kFsRawChunk = 4 * 1024 * 1024;  // 下载/Range 续传每块

static string fsRawContentType(const string &path)
{
    const string lower = str_toLower(path);
    auto endsWith = [&lower](const char *suffix)
    {
        const size_t n = strlen(suffix);
        return lower.size() >= n && lower.compare(lower.size() - n, n, suffix) == 0;
    };
    if (endsWith(".html") || endsWith(".htm")) return "text/html; charset=utf-8";
    if (endsWith(".js")) return "text/javascript; charset=utf-8";
    if (endsWith(".css")) return "text/css; charset=utf-8";
    if (endsWith(".json")) return "application/json; charset=utf-8";
    if (endsWith(".txt") || endsWith(".md")) return "text/plain; charset=utf-8";
    if (endsWith(".csv")) return "text/csv; charset=utf-8";
    if (endsWith(".png")) return "image/png";
    if (endsWith(".jpg") || endsWith(".jpeg")) return "image/jpeg";
    if (endsWith(".svg")) return "image/svg+xml";
    if (endsWith(".gif")) return "image/gif";
    if (endsWith(".webp")) return "image/webp";
    if (endsWith(".pdf")) return "application/pdf";
    if (endsWith(".zip")) return "application/zip";
    if (endsWith(".gz") || endsWith(".tar.gz")) return "application/gzip";
    if (endsWith(".mp3")) return "audio/mpeg";
    if (endsWith(".m4a")) return "audio/mp4";
    if (endsWith(".wav")) return "audio/wav";
    if (endsWith(".mp4")) return "video/mp4";
    if (endsWith(".webm")) return "video/webm";
    return "application/octet-stream";
}

static bool fsRawInlineOk(const string &ctype)
{
    return ctype.compare(0, 6, "image/") == 0 || ctype.compare(0, 6, "audio/") == 0 ||
           ctype.compare(0, 6, "video/") == 0 || ctype.compare(0, 5, "text/") == 0 ||
           ctype == "application/pdf" || ctype == "application/json";
}

// 解析 Range 头: 返回 0=无/无效(全量), 1=有效(start-end), 2=后缀 -N
// 结合 total 后算出真正的 [start, end]; start>=total 时由调用方回 416。
static int fsRawParseRange(const string &range, int64_t &a, int64_t &b)
{
    if (range.size() < 6 || range.compare(0, 6, "bytes=") != 0)
        return 0;
    const string spec = range.substr(6);
    if (spec.find(',') != string::npos)     // 多范围不支持: 回退全量
        return 0;
    const size_t dash = spec.find('-');
    if (dash == string::npos)
        return 0;
    const string sStart = spec.substr(0, dash);
    const string sEnd = spec.substr(dash + 1);
    if (sStart.empty())
    {
        const int64_t n = atoll(sEnd.c_str());
        if (n <= 0) return 0;
        a = n; b = -1;
        return 2;
    }
    a = atoll(sStart.c_str());
    if (a < 0) return 0;
    b = sEnd.empty() ? -1 : atoll(sEnd.c_str());
    return 1;
}

// 结合总长把 Range 原始解析值(mode/a/b)换算成绝对区间 [start, end](含)。
// 返回 false 表示区间越界(调用方回 416)。
static bool fsRawResolveRange(int mode, int64_t a, int64_t b, int64_t total,
                              int64_t &start, int64_t &end)
{
    if (mode == 0) { start = 0; end = total - 1; }
    else if (mode == 1) { start = a; end = b < 0 ? total - 1 : std::min(b, total - 1); }
    else { start = std::max<int64_t>(0, total - a); end = total - 1; }
    return total > 0 && start < total && end >= start;
}

// 拼最终响应(200 全量 / 206 Range): 支持字节续传, 网页既能下载也能直接预览/播放(拖进度条)。
static void fsRawRespond(JZHttpServerClient *client, const string &data, const string &path,
                         const string &name, int64_t total, int64_t mtime, int64_t start,
                         int64_t end, bool isRange, bool download, bool truncated)
{
    const string ctype = fsRawContentType(path);
    JZHttpRespone resp;
    resp.setStatusCode(isRange ? 206 : 200);
    resp.setContentType(ctype);
    resp.setHeader("Cache-Control", "no-store");
    resp.setHeader("Accept-Ranges", "bytes");
    resp.setHeader("X-File-Size", to_string(total));
    resp.setHeader("X-File-Mtime", to_string(mtime));
    if (truncated)
        resp.setHeader("X-File-Truncated", "1");
    if (isRange)
        resp.setHeader("Content-Range",
                       "bytes " + to_string(start) + "-" + to_string(end) + "/" + to_string(total));
    string safeName = name.empty() ? path : name;
    for (char &c : safeName)
        if (c == '"' || c == '\r' || c == '\n' || c == '\\') c = '_';
    resp.setHeader("Content-Disposition",
                   (download || !fsRawInlineOk(ctype))
                       ? ("attachment; filename=\"" + safeName + "\"")
                       : "inline");
    resp.setBody(data);
    client->response(resp.toByteArray());
}

// 拉一块工作区文件: 与其他 fs 接口一样走 fsRoute —— 指定 agent(内置/外置不区分)走网络,
// 未指定则直读 server 本机盘; 结果统一进 onRawChunk。
void JZFsModule::fsRawFetch(PendingFs &p, int64_t offset, int64_t maxBytes,
                            const JZHttpRequest *req)
{
    const RawState &r = p.raw;
    Json::Value body(Json::objectValue);
    body["path"] = r.path;
    body["offset"] = (Json::Int64)offset;
    body["maxBytes"] = (Json::Int64)maxBytes;
    const int rc = fsRoute(p.client, req, p.agentId, "read", body, "raw", &p);
    if (rc != 0)
        return;                     // 已转发等 fsRes, 或已回错误

    // 本机(没指定 agent): 直接读盘, 与远端走同一套 onRawChunk
    string data, error;
    int64_t size = 0, mtime = 0;
    bool truncated = false;
    const bool ok = JZFileOps::readFile(r.path, maxBytes, data, size, mtime, truncated,
                                        error, offset);
    onRawChunk(p, ok, data, size, mtime, error);
}

void JZFsModule::onRawChunk(PendingFs &p, bool ok, const string &data,
                            int64_t total, int64_t mtime, const string &error)
{
    if (!ok)
    {
        Json::Value e(Json::objectValue);
        e["error"] = error.empty() ? string("工作区文件读取失败") : error;
        respondJsonAsync(p.client, 404, e, p.acceptEncoding);
        return;
    }

    RawState &r = p.raw;
    const bool isRange = r.rangeMode != 0;
    if (r.phase == 0)
    {
        // 首段拿到文件总长, 结合 Range 算出绝对区间
        r.total = total;
        r.phase = 1;
        if (!fsRawResolveRange(r.rangeMode, r.a, r.b, total, r.start, r.end))
        {
            if (total <= 0)
                fsRawRespond(p.client, "", r.path, r.name, 0, mtime, 0, -1, false,
                             r.download, false);
            else
            {
                JZHttpRespone resp;
                resp.setStatusCode(416);
                resp.setHeader("Content-Range", "bytes */" + to_string(total));
                p.client->response(resp.toByteArray());
            }
            return;
        }
        // 预览(无 Range 且非下载): 首段够预览即可, 不把整份大文件拉回来
        const bool previewOnly = !isRange && !r.download && (int64_t)data.size() < total;
        if (previewOnly)
            r.end = r.start + (int64_t)data.size() - 1;
        // 首段若正好覆盖起点, 直接收下, 省一次往返(按 end 截断, 避免小区间 Range 收超)
        if (r.start == 0 && !data.empty())
        {
            const int64_t take = std::min<int64_t>((int64_t)data.size(), r.end - r.start + 1);
            r.acc = data.substr(0, (size_t)take);
        }
        if (r.next() > r.end)
        {
            fsRawRespond(p.client, r.acc, r.path, r.name, total, mtime, r.start, r.end,
                         isRange, r.download, previewOnly);
            return;
        }
    }
    else
    {
        r.acc += data;
    }

    if (r.next() <= r.end && !data.empty())
    {
        // 还有区间没拉完: 带上同一份 raw 状态再拉一块(续传时原 req 已销毁)
        fsRawFetch(p, r.next(), std::min<int64_t>(kFsRawChunk, r.end - r.next() + 1), nullptr);
        return;
    }

    fsRawRespond(p.client, r.acc, r.path, r.name, r.total, mtime, r.start, r.end,
                 isRange, r.download, false);
}

void JZFsModule::onApiFsRaw(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/raw");

    const string agentId = req.queryParam("agentId");
    const string path = req.queryParam("path");
    const string name = req.queryParam("name");
    if (path.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 path"));
        return;
    }

    int64_t a = 0, b = -1;
    PendingFs p;
    p.agentId = agentId;
    p.client = client;
    p.kind = "raw";
    p.acceptEncoding = req.header("Accept-Encoding");
    p.raw.path = path;
    p.raw.name = name;
    p.raw.download = req.queryParam("download") == "1";
    p.raw.rangeMode = fsRawParseRange(req.header("Range"), a, b);
    p.raw.a = a;
    p.raw.b = b;

    // 首段探总长, 后续 onRawChunk 按 Range/整文件续传, 全程不落中转文件
    fsRawFetch(p, 0, kFsRawProbe, &req);
}

// 上传: POST /api/fs/upload {agentId?, root?, path?, dir?, name?, offset?, data: "<base64>"}
// 与 /api/fs/raw(下载)对称: 指定 agentId 就经 fsReq write 在 cli 本机落盘, 否则 server 本机直写。
// 单次解码后上限 7MB(控制面单包 10MB 留余量); 更大文件由调用方按 offset 分块写。
void JZFsModule::onApiFsUpload(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/upload");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }

    // 两种类型: kind="task" = 任务上传(落 cli 工作区 .jzagent/upload/<taskId>/);
    // 其余(默认 / "path") = 固定路径上传(文件树右键, 按 path/root 落盘)。
    const string uploadKind = body.get("kind", "").asString();
    const string agentId = body.get("agentId", "").asString();
    const string root = body.get("root", "").asString();
    string path = body.get("path", "").asString();
    if (uploadKind != "task" && path.empty())
    {
        const string dir = body.get("dir", root).asString();
        const string name = body.get("name", "").asString();
        if (dir.empty() || !JZFileOps::validEntryName(name))
        {
            respondJson(client, req, 400, Json::Value("缺少 path 或 dir/name 不合法"));
            return;
        }
        path = dir + "/" + name;
    }
    const int64_t offset = body.get("offset", (Json::Int64)0).asInt64();
    if (offset < 0)
    {
        respondJson(client, req, 400, Json::Value("offset 不能为负"));
        return;
    }

    const string b64 = body.get("data", "").asString();
    if (b64.size() > 10 * 1024 * 1024)
    {
        respondJson(client, req, 413, Json::Value("单次上传过大(上限 7MB)"));
        return;
    }
    JZByteArray bytes = JZByteArray::fromBase64(JZByteArray(b64.data(), (int)b64.size()));
    if (!b64.empty() && bytes.size() == 0)
    {
        respondJson(client, req, 400, Json::Value("data 不是合法的 base64"));
        return;
    }
    if (bytes.size() > 7 * 1024 * 1024)
    {
        respondJson(client, req, 413, Json::Value("单次上传过大(上限 7MB)"));
        return;
    }

    const string decoded(bytes.constData(), bytes.size());

    // 任务上传(kind="task"): 固定落 <cli rootDir>/.jzagent/upload/<taskId>/<name>,
    // 目录由 cli 按需创建, 不接受调用方指定路径。
    if (uploadKind == "task")
    {
        const string taskId = body.get("taskId", "").asString();
        if (taskId.empty() || !JZFileOps::validEntryName(taskId))
        {
            respondJson(client, req, 400, Json::Value("taskId 不合法"));
            return;
        }
        string agent = agentId;
        if (agent.empty() && m_ctx->cliLink->onlineCount() == 1)
            agent = m_ctx->cliLink->onlineByConn().begin()->second.agentId;
        if (agent.empty())
        {
            respondJson(client, req, 400, Json::Value("缺少 agentId"));
            return;
        }
        const string name = body.get("name", "").asString();
        if (!JZFileOps::validEntryName(name))
        {
            respondJson(client, req, 400, Json::Value("name 不合法"));
            return;
        }
        if (m_ctx->cliLink->connOf(agent) == 0)
        {
            respondJson(client, req, 503, Json::Value("agent 不在线: " + agent));
            return;
        }
        body["defaultDir"] = taskId;   // cli 侧复用为 taskId
        body["name"] = name;
        body["offset"] = (Json::Int64)offset;
        string error;
        if (!fsForward(agent, "upload", body, client, "json", error,
                       req.header("Accept-Encoding"), nullptr, decoded))
        {
            respondJson(client, req, 503, Json::Value(error));
        }
        return;                     // 等 fsRes 回包(onHubFsRes)
    }

    if (!agentId.empty())
    {
        if (m_ctx->cliLink->connOf(agentId) == 0)
        {
            respondJson(client, req, 503, Json::Value("agent 不在线: " + agentId));
            return;
        }
        body["path"] = path;
        body["offset"] = (Json::Int64)offset;
        string error;
        if (!fsForward(agentId, "write", body, client, "json", error,
                       req.header("Accept-Encoding"), nullptr, decoded))
        {
            respondJson(client, req, 503, Json::Value(error));
        }
        return;                     // 等 fsRes 回包(onHubFsRes)
    }

    if (root.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 root"));
        return;
    }
    string outPath, error;
    int64_t size = 0;
    if (!JZFileOps::writeFile(root, path, decoded, offset, outPath, size, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = outPath;
    out["size"] = (Json::Int64)size;
    respondJson(client, req, 200, out);
}

// 新建: POST /api/fs/create {agentId?, root, dir, name, kind}
//
// 边界 = **工作区内**(与 cli 的区域模型一致: 全盘可读, 工作区可写, 授信目录只读)。
// root 由前端带: 网页上切工作区只写浏览器的 localStorage, server 并不知道"这个人
// 现在看的是哪个目录"。root 只用来做前缀判定, 不参与别的逻辑。
void JZFsModule::onApiFsCreate(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/create");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }

    const string agentId = body.get("agentId", "").asString();
    if (fsRoute(client, &req, agentId, "create", body, "json") != 0)
        return;

    const bool isDir = body.get("kind", "dir").asString() != "file";
    string outPath, error;
    if (!JZFileOps::create(body.get("root", "").asString(), body.get("dir", "").asString(),
                           body.get("name", "").asString(), isDir, outPath, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = outPath;
    out["kind"] = isDir ? "dir" : "file";
    respondJson(client, req, 200, out);
}

void JZFsModule::onApiFsRename(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/rename");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }

    const string agentId = body.get("agentId", "").asString();
    if (fsRoute(client, &req, agentId, "rename", body, "json") != 0)
        return;

    string outPath, error;
    if (!JZFileOps::renamePath(body.get("root", "").asString(), body.get("path", "").asString(),
                               body.get("name", "").asString(), outPath, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = outPath;
    respondJson(client, req, 200, out);
}

// 工作区文件变更统一入口: op = rename/delete/copy/move, 走同一个 fsReq/fsRes 包
void JZFsModule::onApiFsOp(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/op");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string op = body.get("op", "").asString();
    if (op != "rename" && op != "delete" && op != "copy" && op != "move")
    {
        respondJson(client, req, 400, Json::Value("不支持的文件操作: " + op));
        return;
    }

    const string agentId = body.get("agentId", "").asString();
    if (fsRoute(client, &req, agentId, op, body, "json") != 0)
        return;

    // 本机(内置 cli / 没指定 agentId): 直接落盘; 远端已由 fsRoute 异步转发。
    const string root = body.get("root", "").asString();
    const string path = body.get("path", "").asString();
    const string dir = body.get("dir", "").asString();
    const string name = body.get("name", "").asString();
    string outPath, error, kind;
    bool ok = false;
    if (op == "rename")
    {
        ok = JZFileOps::renamePath(root, path, name, outPath, error);
        kind = JZFileInfo(outPath).isDir() ? "dir" : "file";
    }
    else if (op == "delete")
    {
        ok = JZFileOps::remove(root, path, error);
        outPath = path;
    }
    else if (op == "copy")
        ok = JZFileOps::copyTo(root, path, dir, name, outPath, error);
    else if (op == "move")
        ok = JZFileOps::moveTo(root, path, dir, name, outPath, error);
    if (!ok)
    {
        respondJson(client, req, 400, Json::Value(error.empty() ? "文件操作失败" : error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = outPath;
    if (!kind.empty())
        out["kind"] = kind;
    respondJson(client, req, 200, out);
}

void JZFsModule::onApiFsDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/fs/delete");

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }

    const string agentId = body.get("agentId", "").asString();
    if (fsRoute(client, &req, agentId, "delete", body, "json") != 0)
        return;

    string error;
    if (!JZFileOps::remove(body.get("root", "").asString(), body.get("path", "").asString(), error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    respondJson(client, req, 200, out);
}

void JZFsModule::onApiWorkspace(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = m_srv->auth()->sessionOf(req);
    if (!s.valid)
    {
        Json::Value v(Json::objectValue);
        v["error"] = "未登录";
        v["reason"] = "none";
        respondJson(client, req, 401, v);
        return;
    }
    if (req.methodString() != "POST" || !m_ctx->cliLink)
    {
        Json::Value v(Json::objectValue);
        v["error"] = "只支持 POST";
        respondJson(client, req, req.methodString() == "POST" ? 503 : 405, v);
        return;
    }

    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        Json::Value v(Json::objectValue);
        v["error"] = "请求体必须是 JSON 对象";
        respondJson(client, req, 400, v);
        return;
    }
    const string agentId = body.get("agentId", "").asString();
    const string dir = body.get("dir", "").asString();
    if (agentId.empty())
    {
        Json::Value v(Json::objectValue);
        v["error"] = "缺少 agentId";
        respondJson(client, req, 400, v);
        return;
    }

    // userId 只认会话, 不读请求体: 一个用户改不了别人的工作区/监视表。
    m_ctx->cliLink->pushWorkspace(s.userId, agentId, dir);   // 离线也记着, 等 cli 下次 hello 再推

    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["agentId"] = agentId;
    out["userId"] = s.userId;
    out["dir"] = dir;
    respondJson(client, req, 200, out);
}

// ---------------------------------------------------------------------------
// 群文件空间(浏览器侧): 群成员在群聊里看 / 传 / 管文件。
// 复用 JZFileOps(与管理台文件树同一份实现), 区别只在 root 的来源 —— 不是前端给的,
// 而是 <dataDir>/spaces/<channelId>。普通成员没有 /api/fs* 的管理台权限, 也不允许
// 借这几条接口读写本群空间以外的东西。
// 路径约定: 对外一律是**相对路径**("default/report.html"), 与 /space/<channelId>/<rel> 对齐。
// ---------------------------------------------------------------------------
void JZFsModule::onApiSpaceFiles(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files");

    const JZChatSession s = m_srv->auth()->sessionOf(req);
    const string cid = req.queryParam("channelId");
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权查看该群文件(仅群成员或管理员)"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string dirAbs = chatSpaceAbs(cid, req.queryParam("dir"));
    if (dirAbs.empty())
    {
        respondJson(client, req, 400, Json::Value("dir 非法(只能是群空间内的相对路径)"));
        return;
    }

    // 列目录: 与 /api/fs 同一形状, 但 path 一律换成相对路径(前端不能借它跳到空间外)
    const string def;
    string error;
    JZFileOps::ListResult r;
    if (!JZFileOps::list(dirAbs, def, r, error))
    {
        respondJson(client, req, 404, Json::Value(error));
        return;
    }
    Json::Value j(Json::objectValue);
    j["path"] = r.path;
    j["parent"] = r.parent;
    Json::Value dirs(Json::arrayValue);
    for (const auto &d : r.dirs)
    {
        Json::Value one(Json::objectValue);
        one["name"] = d.name;
        one["path"] = spaceRelOf(root, d.path);
        dirs.append(one);
    }
    j["dirs"] = dirs;
    Json::Value files(Json::arrayValue);
    for (const auto &f : r.files)
    {
        Json::Value one(Json::objectValue);
        one["name"] = f.name;
        one["path"] = spaceRelOf(root, f.path);
        one["size"] = (Json::Int64)f.size;
        one["mtime"] = (Json::Int64)f.mtime;
        files.append(one);
    }
    j["files"] = files;
    respondJson(client, req, 200, j);
}

void JZFsModule::onApiSpaceFileUpload(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files/upload");

    const JZChatSession s = m_srv->auth()->sessionOf(req);
    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权上传到该群文件(仅群成员或管理员)"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string dirAbs = chatSpaceAbs(cid, body.get("dir", "").asString());
    if (dirAbs.empty())
    {
        respondJson(client, req, 400, Json::Value("dir 非法(只能是群空间内的相对路径)"));
        return;
    }
    const string name = body.get("name", "").asString();
    if (!JZFileOps::validEntryName(name))
    {
        respondJson(client, req, 400, Json::Value("文件名不合法(不能带路径分隔符, 也不能是 . / ..)"));
        return;
    }

    // JSON + base64: 没有 multipart 解析, 大文件走不了流式。24MB 原始数据(≈32MB body)
    // 对"群里传个文档/图片/小压缩包"够用, 再大就该用 file_sync 的目录同步。
    const string data = body.get("data", "").asString();
    if (data.size() > 24u * 1024u * 1024u)
    {
        respondJson(client, req, 413, Json::Value("文件太大(单次上限 24MB)"));
        return;
    }
    JZByteArray bytes = JZByteArray::fromBase64(JZByteArray(data.data(), (int)data.size()));
    if (!data.empty() && bytes.size() == 0)
    {
        respondJson(client, req, 400, Json::Value("data 不是合法的 base64"));
        return;
    }

    // 目录不存在就建(第一次上传时群里还没有 default/)
    if (!JZFileInfo(dirAbs).exists())
    {
        JZDir mk;
        if (!mk.mkpath(dirAbs))
        {
            respondJson(client, req, 400, Json::Value("创建目录失败: " + spaceRelOf(root, dirAbs)));
            return;
        }
    }
    const string target = codeNormalizePath(dirAbs + "/" + name);
    if (!JZFileOps::pathInRoot(root, target))
    {
        respondJson(client, req, 400, Json::Value("目标路径越界"));
        return;
    }
    JZFileInfo ti(target);
    if (ti.exists() && ti.isDir())
    {
        respondJson(client, req, 400, Json::Value("同名目录已存在: " + name));
        return;
    }

    JZFile f;
    if (!f.open(target, "wb"))
    {
        respondJson(client, req, 400, Json::Value("写文件失败(权限?): " + name));
        return;
    }
    const int written = f.write(bytes);
    f.close();
    if (written != bytes.size())
    {
        respondJson(client, req, 400, Json::Value("写入不完整: " + name));
        return;
    }

    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = spaceRelOf(root, target);
    out["size"] = (Json::Int64)bytes.size();
    respondJson(client, req, 200, out);
}

void JZFsModule::onApiSpaceFileMkdir(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files/mkdir");

    const JZChatSession s = m_srv->auth()->sessionOf(req);
    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权在该群空间新建目录"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string dirAbs = chatSpaceAbs(cid, body.get("dir", "").asString());
    if (dirAbs.empty())
    {
        respondJson(client, req, 400, Json::Value("dir 非法(只能是群空间内的相对路径)"));
        return;
    }
    JZDir mk;
    if (!JZFileInfo(dirAbs).exists() && !mk.mkpath(dirAbs))
    {
        respondJson(client, req, 400, Json::Value("打开目录失败: " + spaceRelOf(root, dirAbs)));
        return;
    }
    string outPath, error;
    if (!JZFileOps::create(root, dirAbs, body.get("name", "").asString(), true, outPath, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = spaceRelOf(root, outPath);
    respondJson(client, req, 200, out);
}

void JZFsModule::onApiSpaceFileRename(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files/rename");

    const JZChatSession s = m_srv->auth()->sessionOf(req);
    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权修改该群文件"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string abs = chatSpaceAbs(cid, body.get("path", "").asString());
    if (abs.empty() || abs == root)
    {
        respondJson(client, req, 400, Json::Value("path 非法(只能是群空间内的相对路径)"));
        return;
    }
    string outPath, error;
    if (!JZFileOps::renamePath(root, abs, body.get("name", "").asString(), outPath, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["path"] = spaceRelOf(root, outPath);
    respondJson(client, req, 200, out);
}

void JZFsModule::onApiSpaceFileDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    SlowReqGuard slow("api/space/files/delete");

    const JZChatSession s = m_srv->auth()->sessionOf(req);
    Json::Value body;
    if (!parseJsonText(string(req.body().data(), req.body().size()), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("body 必须是 JSON 对象"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeSpace(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权删除该群文件"));
        return;
    }
    const string root = chatSpaceRoot(cid);
    if (root.empty())
    {
        respondJson(client, req, 500, Json::Value("群文件空间未启用(server 没有数据目录)"));
        return;
    }
    const string abs = chatSpaceAbs(cid, body.get("path", "").asString());
    if (abs.empty() || abs == root)
    {
        respondJson(client, req, 400, Json::Value("path 非法(只能是群空间内的相对路径)"));
        return;
    }
    string error;
    if (!JZFileOps::remove(root, abs, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    respondJson(client, req, 200, out);
}

// ---------------------------------------------------------------------------
// 群文件空间的路径/前缀
// ---------------------------------------------------------------------------
string JZFsModule::chatSpaceRemoteBase() const
{
    return "default/";
}

string JZFsModule::chatSpaceDownloadBase(const string &channelId, const string &publicBase) const
{
    return publicBase + "/space/" + channelId + "/";
}

string JZFsModule::chatSpaceRoot(const string &channelId) const
{
    if (!m_ctx->cliLink || channelId.empty())
        return string();
    const string base = m_ctx->cliLink->spaceRootDir();
    if (base.empty())
        return string();
    string root = codeNormalizePath(base + "/" + channelId);
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    return root;
}

string JZFsModule::chatSpaceAbs(const string &channelId, const string &rel) const
{
    const string root = chatSpaceRoot(channelId);
    if (root.empty())
        return string();
    string sub = str_trimmed(rel);
    while (!sub.empty() && (sub[0] == '/' || sub[0] == '\\'))
        sub = sub.substr(1);
    if (sub.find("..") != string::npos)      // 不解析 ..: 只接受往下的相对路径
        return string();
    for (size_t i = 0; i < sub.size(); ++i)
        if (sub[i] == '\\')
            sub[i] = '/';
    const string abs = codeNormalizePath(sub.empty() ? root : root + "/" + sub);
    if (!JZFileOps::pathInRoot(root, abs))
        return string();
    return abs;
}

bool JZFsModule::chatCanSeeSpace(const JZChatSession &s, const string &channelId,
                                 string &spaceId) const
{
    if (channelId == kChatPublicSpaceId)
    {
        // 伪空间: 不在 channels 表里, 也就没有群成员概念 —— 登录即够
        spaceId = kChatPublicSpaceId;
        return s.valid;
    }
    return m_srv->chat()->chatCanSeeChannel(s, channelId, spaceId);
}

string JZFsModule::chatPublicBase(const JZHttpRequest &req) const
{
    // 配了固定对外基址就用它: 反代改写 Host / 端口映射不一致时, 请求头里的 Host 不是
    // 用户实际访问的地址。
    if (!m_ctx->config.http.publicBase.empty())
        return m_ctx->config.http.publicBase;

    const string host = req.header("Host");
    if (host.empty())
        return string();                 // 拿不到 Host 就退回站内相对路径, 至少浏览器里还能点

    string scheme = m_ctx->config.http.sslEnabled ? "https" : "http";
    if (m_ctx->config.http.trustProxy)
    {
        // 反代终止 TLS 时本进程看到的是明文; 只有显式信任代理才采信它写的协议。
        // 值可能是 "https, http" 这种链, 只取第一段。
        string proto = req.header("X-Forwarded-Proto");
        const size_t comma = proto.find(',');
        if (comma != string::npos)
            proto = proto.substr(0, comma);
        const size_t b = proto.find_first_not_of(" \t");
        const size_t e = proto.find_last_not_of(" \t");
        proto = (b == string::npos) ? string() : proto.substr(b, e - b + 1);
        if (proto == "http" || proto == "https")
            scheme = proto;
    }
    return scheme + "://" + host;
}

// ---------------------------------------------------------------------------
// 群信息查询(cli 的 group_info 工具): 查聊天库组 JSON 回 ack。
// 数据都在 server 侧(群名/成员/最近记录/文件空间), cli 只转发不落业务。
// ---------------------------------------------------------------------------
void JZFsModule::onCliGroupInfoReq(uint64_t conn, const std::string &reqId,
                                   const std::string &channelId)
{
    JZHubPackGroupInfoAck ack;
    ack.reqId = reqId;

    // 归属校验: 控制面口令是全局的, 但群信息(含群历史)是客户数据, 只允许
    // "本 agent 有 bot 在这个群里"的 cli 查, 避免一个 cli 拿别的 channelId 读别的群。
    const JZCliServerOnlineAgent *ag = m_ctx->cliLink->agentOf(conn);
    if (!ag || ag->agentId.empty())
    {
        ack.ok = false;
        ack.error = "无法识别发起查询的 agent";
        m_ctx->cliLink->sendPack(conn, &ack);
        return;
    }
    if (!chatAgentInChannel(channelId, ag->agentId))
    {
        ack.ok = false;
        ack.error = "本 agent 没有 bot 在这个群里, 不能查群信息";
        m_ctx->cliLink->sendPack(conn, &ack);
        return;
    }

    Json::Value info;
    string error;
    if (buildGroupInfo(channelId, info, error))
    {
        ack.ok = true;
        JZJsonStream is(&info);
        is >> ack.info;    // 群信息本体在聊天库(JSON 模型), 这里是控制面唯一的一次转换
    }
    else
    {
        ack.ok = false;
        ack.error = error;
    }
    m_ctx->cliLink->sendPack(conn, &ack);
}

// 该 agent 是否有 bot 在这个群里(群信息查询的归属校验)。
bool JZFsModule::chatAgentInChannel(const std::string &channelId,
                                    const std::string &agentId) const
{
    if (!m_ctx->chat || channelId.empty() || agentId.empty())
        return false;
    const string spaceId = m_srv->chat()->chatSpaceOfChannel(channelId);
    if (spaceId.empty())
        return false;
    vector<pair<string, string> > ms = m_ctx->chat->spaceMembers(spaceId);
    for (auto &kv : ms)
    {
        if (kv.first != "bot")
            continue;
        Json::Value bot;
        string aid, bid;
        if (m_srv->chat()->findBot(kv.second, bot, aid, bid) && aid == agentId)
            return true;
        // 上报清单里没有(离线/新 agent 未 hello): 按 botKey = <agentId>#<botId> 兜底
        if (kv.second.rfind(agentId + "#", 0) == 0)
            return true;
    }
    return false;
}

bool JZFsModule::buildGroupInfo(const std::string &channelId, Json::Value &info,
                                string &error) const
{
    error.clear();
    info = Json::Value(Json::objectValue);
    if (!m_ctx->chat || !m_ctx->chat->isOpen())
    {
        error = "群聊服务未就绪";
        return false;
    }
    JZChatChannel ch;
    if (!m_ctx->chat->findChannel(channelId, ch))
    {
        error = "没有这个群: " + channelId;
        return false;
    }
    info["channelId"] = channelId;
    info["channelName"] = ch.isDm() ? string("单聊") : ch.name;
    info["description"] = ch.description;   // 群简介: 让 agent 通过 group_info 也能看到群定位

    // 群成员: user 用账号名, bot 用上报清单里的名字
    Json::Value members(Json::arrayValue);
    const string spaceId = m_srv->chat()->chatSpaceOfChannel(channelId);
    // 单聊的成员在 channel_members(单聊没有 space): 不补这一段, bot 在单聊里 group_info
    // 会看到"群里一个人都没有"。
    const vector<pair<string, string> > dmMembers =
        ch.isDm() ? m_ctx->chat->channelMembers(channelId)
                  : vector<pair<string, string> >();
    const vector<pair<string, string> > ms = spaceId.empty() ? dmMembers
                                                             : m_ctx->chat->spaceMembers(spaceId);
    for (size_t i = 0; i < ms.size(); ++i)
    {
        const pair<string, string> &kv = ms[i];
        Json::Value o(Json::objectValue);
        o["kind"] = kv.first;
        o["id"] = kv.second;
        if (kv.first == "user")
        {
            JZChatUser u;
            if (m_ctx->chat->findUser(kv.second, u))
                o["name"] = u.name;
            else
                o["name"] = kv.second;
        }
        else
        {
            Json::Value bot;
            string aid, bid;
            if (m_srv->chat()->findBot(kv.second, bot, aid, bid))
                o["name"] = bot.get("name", bid).asString();
            else
                o["name"] = kv.second;
        }
        members.append(o);
    }
    info["members"] = members;

    // 最近群聊记录(升序, 最后 50 条): senderName + text, 就是网页聊天区看到的样子
    Json::Value messages(Json::arrayValue);
    vector<JZChatMessage> msgs = m_ctx->chat->listMessages(channelId, -1, -1, 50);
    for (size_t i = 0; i < msgs.size(); ++i)
    {
        Json::Value o(Json::objectValue);
        o["senderKind"] = msgs[i].senderKind;
        o["senderName"] = msgs[i].senderName;
        o["text"] = msgs[i].text;
        // 用 string 传时间: JZJsonStream 的 int64 严格模式不认 JsonCpp 的 uintValue(大正数)
        o["createdAt"] = to_string((long long)msgs[i].createdAt);
        messages.append(o);
    }
    info["messages"] = messages;

    // 群文件空间: 产物本来就在群里(每个群一个目录), 所以"有哪些文件 / 链接怎么拼"属于群信息:
    // agent 查一次就能引用已有产物, 不需要额外的"发布/分享"动作。
    Json::Value fs(Json::objectValue);
    fs["remoteBase"] = chatSpaceRemoteBase();
    const string dlBase = chatSpaceDownloadBase(channelId, m_ctx->config.http.publicBase);
    fs["downloadBase"] = dlBase;

    Json::Value files(Json::arrayValue);
    const string root = m_ctx->cliLink ? m_ctx->cliLink->spaceRootDir() : string();
    if (!root.empty())
    {
        int left = 200;                       // 扫描上限: 群信息是提示词素材, 不能无界
        collectSpaceFiles(root + "/" + channelId, "", files, left);
        // 新文件在前(按 mtime 降序), 最近的产物就是 agent 最可能要引用的
        vector<Json::Value> tmp;
        for (Json::ArrayIndex i = 0; i < files.size(); ++i)
            tmp.push_back(files[i]);
        std::sort(tmp.begin(), tmp.end(), [](const Json::Value &a, const Json::Value &b) {
            return a["mtime"].asInt64() > b["mtime"].asInt64();
        });
        for (Json::ArrayIndex i = 0; i < (Json::ArrayIndex)tmp.size(); ++i)
        {
            // 下载前缀只有配上 publicBase 才是绝对地址; 相对路径不编 url, 免得给出点不开的链接
            if (!dlBase.empty() && dlBase[0] != '/')
                tmp[i]["url"] = dlBase + tmp[i]["path"].asString();
            files[i] = tmp[i];
        }
    }
    fs["files"] = files;
    info["fileSpace"] = fs;
    return true;
}

// ---------------------------------------------------------------------------
// 群文件空间下载: /space/<channelId>/<space>/<name>(仅群成员/admin)
// ---------------------------------------------------------------------------
void JZFsModule::onSpaceFile(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = m_srv->auth()->sessionOf(req);
    if (!s.valid)
    {
        redirectToLogin(client, req);
        return;
    }

    string rest = req.path();
    if (rest.compare(0, 7, "/space/") == 0)
        rest = rest.substr(7);
    const size_t p1 = rest.find('/');
    if (p1 == string::npos)
    {
        respondText(client, req, 404, "路径不完整");
        return;
    }
    const string channelId = rest.substr(0, p1);
    const string sub = rest.substr(p1 + 1);
    if (channelId.empty() || sub.empty())
    {
        respondText(client, req, 404, "路径不完整");
        return;
    }

    // 群成员 / 管理员才能下载(与聊天可见性同一套判定); 公共空间("public")登录即可。
    string spaceId;
    if (!chatCanSeeSpace(s, channelId, spaceId))
    {
        respondText(client, req, 403,
                    channelId == kChatPublicSpaceId
                        ? "没有权限下载公共空间文件(先登录)"
                        : "没有权限下载该群文件(仅群成员或管理员)");
        return;
    }

    // 只允许单层 space + 文件名(不含路径穿越); sub = <space>/<name>
    if (sub.find("..") != string::npos || JZDir::isAbsolutePath(sub))
    {
        respondText(client, req, 403, "路径越界");
        return;
    }
    const size_t p2 = sub.find('/');
    const string spaceName = (p2 == string::npos) ? string() : sub.substr(0, p2);
    const string name = (p2 == string::npos) ? sub : sub.substr(p2 + 1);
    if (spaceName.empty() || name.empty())
    {
        respondText(client, req, 404, "路径不完整");
        return;
    }

    // server 侧空间根: <dataDir>/spaces(cliLink->fileTrans 的 rootDir)
    const string base = m_ctx->cliLink ? m_ctx->cliLink->spaceRootDir() : string();
    if (base.empty())
    {
        respondText(client, req, 503, "群文件空间未配置");
        return;
    }
    // 路径穿越: 规范化后必须仍在 base 内
    const string full = codeNormalizePath(base + "/" + channelId + "/" + spaceName + "/" + name);
    const string normalizedBase = codeNormalizePath(base);
    if (full.size() <= normalizedBase.size() ||
        full.compare(0, normalizedBase.size(), normalizedBase) != 0)
    {
        respondText(client, req, 403, "路径越界");
        return;
    }

    ifstream ifs(full.c_str(), ios::binary);
    if (!ifs)
    {
        respondText(client, req, 404, "文件不存在: " + sub);
        return;
    }
    stringstream ss;
    ss << ifs.rdbuf();
    const string data = ss.str();
    ifs.close();

    string ctype = "application/octet-stream";
    auto endsWith = [](const string &v, const char *suffix)
    {
        const size_t n = strlen(suffix);
        return v.size() >= n && v.compare(v.size() - n, n, suffix) == 0;
    };
    const string lower = str_toLower(full);
    bool isMedia = false;               // 音视频: 走 Range(播放器要拖进度条)
    if (endsWith(lower, ".html") || endsWith(lower, ".htm")) ctype = "text/html; charset=utf-8";
    else if (endsWith(lower, ".js")) ctype = "text/javascript; charset=utf-8";
    else if (endsWith(lower, ".css")) ctype = "text/css; charset=utf-8";
    else if (endsWith(lower, ".json")) ctype = "application/json; charset=utf-8";
    else if (endsWith(lower, ".txt")) ctype = "text/plain; charset=utf-8";
    else if (endsWith(lower, ".png")) ctype = "image/png";
    else if (endsWith(lower, ".jpg") || endsWith(lower, ".jpeg")) ctype = "image/jpeg";
    else if (endsWith(lower, ".svg")) ctype = "image/svg+xml";
    else if (endsWith(lower, ".gif")) ctype = "image/gif";
    else if (endsWith(lower, ".webp")) ctype = "image/webp";
    else if (endsWith(lower, ".pdf")) ctype = "application/pdf";
    else if (endsWith(lower, ".zip")) ctype = "application/zip";
    // 音视频: 群聊里的语音/视频消息就是这里的文件, <audio>/<video> 直接指过来播放,
    // Content-Type 不对浏览器只当附件, 播不了。
    else if (endsWith(lower, ".mp3")) ctype = "audio/mpeg";
    else if (endsWith(lower, ".m4a")) ctype = "audio/mp4";
    else if (endsWith(lower, ".aac")) ctype = "audio/aac";
    else if (endsWith(lower, ".wav")) ctype = "audio/wav";
    else if (endsWith(lower, ".ogg") || endsWith(lower, ".oga")) ctype = "audio/ogg";
    else if (endsWith(lower, ".opus")) ctype = "audio/opus";
    else if (endsWith(lower, ".flac")) ctype = "audio/flac";
    else if (endsWith(lower, ".mp4")) ctype = "video/mp4";
    else if (endsWith(lower, ".m4v")) ctype = "video/mp4";
    else if (endsWith(lower, ".webm")) ctype = "video/webm";
    else if (endsWith(lower, ".ogv")) ctype = "video/ogg";
    else if (endsWith(lower, ".mov")) ctype = "video/quicktime";
    else if (endsWith(lower, ".mkv")) ctype = "video/x-matroska";
    isMedia = ctype.compare(0, 6, "audio/") == 0 || ctype.compare(0, 6, "video/") == 0;

    JZHttpRespone resp;
    resp.setStatusCode(200);
    resp.setContentType(ctype);
    resp.setBody(data);
    resp.setHeader("Cache-Control", "no-cache");
    resp.setHeader("X-Content-Type-Options", "nosniff");
    // 音视频: 声明支持按字节分段 + 按 Range 头回 206。
    // 播放器(<audio>/<video>)要靠这个才能拖进度条 / 边下边播。
    if (isMedia)
        resp.setHeader("Accept-Ranges", "bytes");

    // ⚠ 这里要按 MIME 前缀判, 不能用 endsWith: ctype 是 "text/html; charset=utf-8",
    //   末尾是 "utf-8" 不是 "html", 判出来的 isHtml 恒为 false → 所有 HTML 都被
    //   打上 attachment, 预览链接一点就变下载。
    const bool isHtml = ctype.compare(0, 9, "text/html") == 0;
    const bool isSvg = ctype == "image/svg+xml";
    if (isHtml)
    {
        // 与 /site/ 同款硬门: sandbox 让页面不能以同源身份调 /api/*
        resp.setHeader("Content-Security-Policy",
                       "sandbox allow-scripts allow-forms allow-popups; "
                       "default-src 'self' data: blob: 'unsafe-inline' 'unsafe-eval'; "
                       "img-src 'self' data: blob: https: http:; "
                       "style-src 'self' data: 'unsafe-inline'; "
                       "font-src 'self' data: https: http:;");
        client->response(resp, req);
        return;
    }
    if (isSvg)
    {
        // SVG 也是完整 XML 文档: 直接打开时 <script>/onload 会在本站 origin 执行。
        resp.setHeader("Content-Security-Policy",
                       "sandbox; "
                       "default-src 'none'; "
                       "script-src 'none'; "
                       "img-src 'self' data: blob: https: http:; "
                       "style-src 'self' data: 'unsafe-inline'; "
                       "font-src 'self' data: https: http:;");
    }

    // 非 HTML: 浏览器能直接渲染的类型 inline 预览(图片/PDF/文本/JSON), 其余 attachment 下载。
    // 音视频也 inline: 直接打开链接时浏览器就地播, 而不是弹下载。
    const bool previewable = ctype.compare(0, 6, "image/") == 0 ||
                             ctype.compare(0, 5, "text/") == 0 ||
                             ctype == "application/pdf" || ctype == "application/json" ||
                             isMedia;
    if (previewable)
    {
        resp.setHeader("Content-Disposition", "inline");
    }
    else
    {
        string safeName = name;
        for (char &c : safeName)
            if (c == '"' || c == '\r' || c == '\n')
                c = '_';
        resp.setHeader("Content-Disposition", "attachment; filename=\"" + safeName + "\"");
    }

    // 按 Range 头切段(只对音视频): 播放器发 "bytes=1000-2000" 就要回 206 + 那段字节。
    if (isMedia)
    {
        const string range = req.header("Range");
        const long long total = (long long)data.size();
        long long rstart = 0, rend = total - 1;
        int rc = 0;
        if (range.size() >= 6 && range.compare(0, 6, "bytes=") == 0)
        {
            const string spec = range.substr(6);
            if (spec.find(',') == string::npos)          // 多范围: 回退完整 200
            {
                const size_t dash = spec.find('-');
                if (dash != string::npos)
                {
                    const string sStart = spec.substr(0, dash);
                    const string sEnd = spec.substr(dash + 1);
                    if (sStart.empty())
                    {
                        // "bytes=-N": 最后 N 字节
                        const long long last = atoll(sEnd.c_str());
                        if (last <= 0)
                        {
                            rc = 2;
                        }
                        else
                        {
                            rstart = (long long)max(0LL, total - last);
                            rend = total - 1;
                            rc = 1;
                        }
                    }
                    else
                    {
                        rstart = atoll(sStart.c_str());
                        rend = sEnd.empty() ? total - 1 : atoll(sEnd.c_str());
                        if (rstart < 0 || rend < rstart || rstart >= total)
                            rc = 2;
                        else
                        {
                            if (rend >= total)
                                rend = total - 1;
                            rc = 1;
                        }
                    }
                }
            }
        }
        if (rc == 2)
        {
            resp.setStatusCode(416);
            resp.setHeader("Content-Range", "bytes */" + to_string(total));
            resp.setBody(string());
            client->response(resp, req);
            return;
        }
        if (rc == 1)
        {
            resp.setStatusCode(206);
            resp.setHeader("Content-Range", "bytes " + to_string(rstart) + "-" +
                                               to_string(rend) + "/" + to_string(total));
            resp.setBody(data.substr((size_t)rstart, (size_t)(rend - rstart + 1)));
        }
    }
    client->response(resp, req);
}