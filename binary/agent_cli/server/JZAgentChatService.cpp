// ---------------------------------------------------------------------------
// 账号 / 协作空间 / 群聊 / 体验页 —— JZAgentHttpServer 的成员实现
//
// 单独一个 cpp 而不是新开一个类, 是因为这些接口天然要碰 submitTask / 在线 agent /
// 页面常连; 拆成两个对象就得来回转发一堆回调, 反而更难读。
//
// 鉴权模型(与 JZAgentAuth.h 对应):
//   用户名 + 密码是登录凭据(PBKDF2+salt 入库); 登录成功随机生成 session token,
//   只把 sha256(token) 存 sessions 表并设过期时间, 原文给 cookie / Bearer 当缓存。
// ---------------------------------------------------------------------------

#include "JZAgentHttpServer.h"
#include "JZAgentCliServer.h"   // m_cliLink->sendPack(群聊插队下发)
#include "JZAgentAuth.h"
#include "JZAgentHubPacket.h"   // JZHubPackTaskInput(群聊插队: 在跑任务追加 pending 消息)

#include "JZHttpServer.h"        // JZHttpServerClient(回包/SSE 写入)
#include "JZDateTime.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFileInfo.h"
#include "JZPlatform.h"
#include "JZCodeTools.h"        // codeNormalizePath(体验页路径边界)
#include "JZStd.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

using namespace std;

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
static string jsonLine(const Json::Value &v)
{
    string s = Json::FastWriter().write(v);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

static bool parseJson(const string &text, Json::Value &out)
{
    if (text.empty())
        return false;
    Json::Reader reader;
    return reader.parse(text, out) && !out.isNull();
}

static string bodyText(const JZHttpRequest &req)
{
    const JZByteArray &b = req.body();
    return string(b.constData(), b.size());
}

// JSON 字符串: 只转义必须转义的字符, UTF-8 中文原样保留。
// Json::FastWriter 会把非 ASCII 全转成 \uXXXX —— 模型读着费劲, 还多一倍 token。
static string jsonQuoteUtf8(const string &s)
{
    static const char *hex = "0123456789abcdef";
    string out;
    out.reserve(s.size() + 2);
    out += '"';
    for (size_t i = 0; i < s.size(); ++i)
    {
        const unsigned char c = (unsigned char)s[i];
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
            if (c < 0x20)
            {
                out += "\\u00";
                out += hex[(c >> 4) & 0xF];
                out += hex[c & 0xF];
            }
            else
                out += (char)c;
        }
    }
    out += '"';
    return out;
}

// 群聊历史 -> 结构化文本: 时间相近的发言归为一段, 段头给时间范围,
// 段内每条一行 JSON(带 user/content), 不同用户各自一条, 模型能按人/按时间读。
// 相邻两条间隔 <= 1 小时算同一段; 超过就另起一段(纯时间空档不给标记, 空档本身没信息)。
static const long long kChatHistoryGroupGapMs = 60 * 60 * 1000;

// 一条群消息最多挂几个音视频附件。与图片的 8 张同量级但不求一致:
// 音视频是"大件", 一条消息挂太多既没意义(界面上一堆播放器)也无从一次说完。
static const int kChatMaxAttachments = 4;

// excludeBotId: 这个 bot 自己发的那几轮回复。它已经在 bot 的 ctx 链里(上一轮的 assistant),
// 再当"群聊记录"复述一遍就是同一条回复出现两次 —— 模型会以为别人也这么说过,
// 页面上的提示词里也是肉眼可见的重复。
// 但那条回复占着时间线上的一个点("我在这儿干完了一轮"), 整条删掉会让前后两段对话
// 看起来是紧挨着发生的。所以正文不重复、时间线保留: 换成一行纯文本 `<名字> 任务完成`,
// 并把前后各自断开成段。
static string formatChatHistory(const vector<JZChatMessage> &msgs,
                                const string &excludeBotId = string())
{
    if (msgs.empty())
        return string();
    const auto isSelf = [&excludeBotId](const JZChatMessage &m) {
        return !excludeBotId.empty() && m.senderKind == "bot" && m.senderId == excludeBotId;
    };

    string out;
    size_t begin = 0;
    while (begin < msgs.size())
    {
        // 自己干完的那一轮: 自成一行标记, 不跟前后发言并成一段
        if (isSelf(msgs[begin]))
        {
            // 只有夹在两段别人发言中间才值得标记(=有人插话, 时间线断了)。
            // 开头/结尾那条就是本次上下文本身: 后面的发言紧接它, 不必额外提示。
            const bool hasPrev = begin > 0 && !isSelf(msgs[begin - 1]);
            const bool hasNext = begin + 1 < msgs.size() && !isSelf(msgs[begin + 1]);
            if (!hasPrev || !hasNext)
            {
                ++begin;
                continue;
            }

            const JZChatMessage &m = msgs[begin];
            // 老数据里 bot 的 user_name 可能是空或直接存了 id, 别让"b179... 任务完成"这种脏名字进 prompt
            string botName = m.senderName;
            if (botName.empty() || botName == m.senderId)
                botName = "助手";
            // 这三行是窗口里唯一的时序锚点: 用户会问"你干活期间来了几个, 回复之后又来了几个"。
            // 必须说"上一轮": 窗口里夹在中间的这条是上一轮的回复, 写成"本次任务"会把
            // 上一轮执行期间进来的 +1 指到当前这轮去(实测模型据此把两段人数全都算进回复之后)。
            // 上下两段各自成行, 别塞进一个长句的括号里, 括号里的补充说明会被直接忽略。
            // 也不写具体时刻: 回复落库和前后发言常挤在同一秒, 比时间反而倒挂。
            out += "[以上是你执行上一轮任务期间收到的消息]\n";
            string note = botName + " 在此给出上一轮的回复";
            // 打断/超时的回复不是完整答复, 别让模型当成"上一轮已经彻底办完了"
            if (m.status == "interrupted")
                note += "(被打断, 回复不完整)";
            else if (m.status == "timeout")
                note += "(超时, 只是阶段性总结)";
            out += note + "\n";
            out += "[以上回复之后收到的消息]\n";
            ++begin;
            continue;
        }

        size_t end = begin + 1;
        while (end < msgs.size() && !isSelf(msgs[end]) &&
               msgs[end].createdAt - msgs[end - 1].createdAt <= kChatHistoryGroupGapMs)
            ++end;

        const long long from = msgs[begin].createdAt;
        const long long to = msgs[end - 1].createdAt;
        // 段头到秒: 群聊里"我回复前后"常常落在同一分钟, 只给分钟就分不出先后。
        const string fromText = from > 0
            ? JZDateTime::fromMSecsSinceEpoch(from).toString("yyyy-MM-dd HH:mm:ss")
            : string("未知时间");
        const string toText = to > 0
            ? JZDateTime::fromMSecsSinceEpoch(to).toString("yyyy-MM-dd HH:mm:ss")
            : string("未知时间");
        out += fromText + " to " + toText + "\n";

        const string firstMinute = from > 0
            ? JZDateTime::fromMSecsSinceEpoch(from).toString("HH:mm") : string();
        for (size_t i = begin; i < end; ++i)
        {
            const JZChatMessage &m = msgs[i];
            // 逐字段拼: 控制字段顺序(user/content/time), 且中文保留 UTF-8 原文。
            const string name = m.senderName.empty() ? m.senderId : m.senderName;
            out += "    {\"user\": " + jsonQuoteUtf8(name)
                   + ", \"content\": " + jsonQuoteUtf8(m.text);
            // 段头只有范围: 段内时间跳到别的分钟时给该条补一个 time, 便于定位
            if (m.createdAt > 0)
            {
                const string minute = JZDateTime::fromMSecsSinceEpoch(m.createdAt).toString("HH:mm");
                if (!firstMinute.empty() && minute != firstMinute)
                    out += ", \"time\": " + jsonQuoteUtf8(minute);
            }
            out += "}";
            if (i + 1 < end)
                out += ",";
            out += "\n";
        }
        begin = end;
    }
    return out;
}

// 群简介长度上限(字节; 中文 3 字节/字 ⇒ 约 660 字)。
// 它会常驻每次派活的提示词, 太长就是每轮白烧 token, 所以入库前截断。
static const size_t kMaxChannelDescLen = 2000;

// ---- 群聊计费(口径与 .codebuddy/skills/packy-billing/scripts/packy_billing.py 一致) ----
// 计费日: 本地 YYYY-MM-DD, 配额按天滚动。
static string chatDayKey()
{
    return JZDateTime::currentDateTime().toString("yyyy-MM-dd");
}

// 今天本地 0 点(epoch ms): 群聊配额按任务 start_ms >= 今天算。
static long long chatDayStartMs()
{
    time_t t = time(nullptr);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    tmv.tm_sec = tmv.tm_min = tmv.tm_hour = 0;
    const time_t start = mktime(&tmv);
    return (long long)start * 1000;
}

// ---- 与 JZAgentHttpServer.cpp 里同名的几个内部 helper ----
// 它们在主 cpp 里是 static(文件内链接), 另一个翻译单元看不见; 这里按同一语义各留一份。
// 都是"怎么回包"这种机械逻辑, 复制比把它们提成公共头更省事, 也不会走偏。
static void respondJson(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                        const Json::Value &v, const JZHttpCookie *cookie = nullptr)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(code);
    Json::Value body = v;
    if (code >= 400 && v.isString())
    {
        body = Json::Value(Json::objectValue);
        body["error"] = v;
    }
    resp.setJson(Json::FastWriter().write(body));
    if (cookie)
        resp.setCookie(*cookie);
    client->response(resp, req);
}

static void respondText(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                        const string &text)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(code);
    resp.setContentType("text/plain; charset=utf-8");
    resp.setBody(text);
    client->response(resp, req);
}

// 页面类资源未登录时跳 /login, 并带上 next=原路径; 登录页成功后回跳。
// 注意只用于页面, /api/* 仍然回 401 JSON 让前端统一跳登录。
static void redirectToLogin(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!client)
        return;
    JZHttpRespone resp;
    resp.setStatusCode(302);
    resp.setHeader("Location", "/login?next=" + req.path());
    resp.setText("需要登录，正在跳转…");
    client->response(resp, req);
}

static bool requirePost(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (req.method() == JZHttpRequest::POST)
        return true;
    JZHttpRespone resp;
    resp.setStatusCode(405);
    resp.setHeader("Allow", "POST");
    resp.setJson(Json::FastWriter().write(Json::Value("该接口只接受 POST")));
    client->response(resp, req);
    return false;
}

static bool isClientHttps(const JZHttpRequest &req, bool backendTls)
{
    if (backendTls)
        return true;
    string proto = req.header("X-Forwarded-Proto");
    const size_t comma = proto.find(',');
    if (comma != string::npos)
        proto = proto.substr(0, comma);
    proto = str_toLower(str_trimmed(proto));
    return proto == "https";
}

static bool looksLikeIp(const string &s)
{
    if (s.empty() || s.size() > 45)
        return false;
    for (size_t i = 0; i < s.size(); ++i)
    {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
              c == '.' || c == ':'))
            return false;
    }
    return true;
}

static string clientIpOf(const JZHttpRequest &req, const string &peerIp, bool trustProxy)
{
    if (!trustProxy)
        return peerIp;
    const string xff = req.header("X-Forwarded-For");
    if (xff.empty())
        return peerIp;
    const size_t comma = xff.find(',');
    const string first = str_trimmed(comma == string::npos ? xff : xff.substr(0, comma));
    return looksLikeIp(first) ? first : peerIp;
}

static string makeSseFrame(const string &event, const string &payload)
{
    string frame;
    if (!event.empty())
        frame += "event: " + event + "\n";
    string data;
    data.reserve(payload.size());
    for (char c : payload)
        data += (c == '\n' || c == '\r') ? ' ' : c;
    frame += "data: " + data + "\n\n";
    return frame;
}

static string sseChunk(const string &frame)
{
    char head[32];
    snprintf(head, sizeof(head), "%x\r\n", (unsigned)frame.size());
    return string(head) + frame + "\r\n";
}

// 群聊上下文代: ctxId = chat-<channel>-<botUserId>[-e<N>]。
// channel/agent/bot 本身可能含 '-'，所以只从**末尾**认 "-e<digits>"；老数据无后缀按 e1。
// 输出 base(无 -e<N> 的部分)与序号。
static void chatCtxParseEpoch(const string &ctxId, string &base, int &epoch)
{
    base = ctxId;
    epoch = 1;
    if (ctxId.size() <= 5 || ctxId.compare(0, 5, "chat-") != 0)
        return;
    const size_t pos = ctxId.rfind("-e");
    if (pos == string::npos || pos + 2 >= ctxId.size())
        return;
    int v = 0;
    for (size_t i = pos + 2; i < ctxId.size(); ++i)
    {
        if (ctxId[i] < '0' || ctxId[i] > '9')
            return;
        v = v * 10 + (ctxId[i] - '0');
    }
    epoch = v;
    base = ctxId.substr(0, pos);
}

static Json::Value userJson(const JZChatUser &u)
{
    Json::Value j(Json::objectValue);
    j["id"] = u.id;
    j["name"] = u.name;
    j["role"] = u.role;
    j["status"] = u.status;
    j["createdAt"] = (Json::Int64)u.createdAt;
    j["lastLoginAt"] = (Json::Int64)u.lastLoginAt;
    return j;
}

static Json::Value spaceJson(const JZChatSpace &s)
{
    Json::Value j(Json::objectValue);
    j["id"] = s.id;
    j["name"] = s.name;
    j["ownerId"] = s.ownerId;
    j["createdAt"] = (Json::Int64)s.createdAt;
    return j;
}

static Json::Value channelJson(const JZChatChannel &c)
{
    Json::Value j(Json::objectValue);
    j["id"] = c.id;
    j["spaceId"] = c.spaceId;
    j["name"] = c.name;
    j["description"] = c.description;   // 群简介: 前端展示 + 会注入 bot 提示词
    j["kind"] = c.kind;
    j["createdAt"] = (Json::Int64)c.createdAt;
    return j;
}

// agentId: 只有 bot 的消息知道"这条是哪个 cli 回的"(调用点从 ChatRun 带过来),
// 存库不需要这一列, 只在推送/查询时补上给"去控制台继续"的链接用。
static Json::Value messageJson(const JZChatMessage &m, const string &agentId = string())
{
    Json::Value j(Json::objectValue);
    j["id"] = m.id;
    j["channelId"] = m.channelId;
    j["seq"] = (Json::Int64)m.seq;
    j["kind"] = m.senderKind;
    // senderId/senderName 是老字段名, 保留一个版本给旧页面;
    // 新字段 userId/userName 与库里 user_id/user_name 对齐(bot 也是 users 一行)。
    j["senderId"] = m.senderId;
    j["senderName"] = m.senderName;
    j["userId"] = m.senderId;
    j["userName"] = m.senderName;
    if (!agentId.empty())
        j["agentId"] = agentId;
    j["text"] = m.text;
    j["taskId"] = m.taskId;
    j["ctxId"] = m.ctxId;
    // '' 正常回复 / interrupted 被停止执行 / timeout 超时总结 —— 界面据此标出"不是完整答复"
    j["status"] = m.status;
    j["createdAt"] = (Json::Int64)m.createdAt;
    j["deleted"] = m.deleted;
    Json::Value mentions, links, images;
    if (parseJson(m.mentionsJson, mentions) && mentions.isArray())
        j["mentions"] = mentions;
    else
        j["mentions"] = Json::Value(Json::arrayValue);
    if (parseJson(m.linksJson, links) && links.isArray())
        j["links"] = links;
    else
        j["links"] = Json::Value(Json::arrayValue);
    if (parseJson(m.imagesJson, images) && images.isArray())
        j["images"] = images;
    else
        j["images"] = Json::Value(Json::arrayValue);
    // 音视频等附件: 只有相对路径, 没有字节 —— 播放/下载走 /space/<channelId>/<path>。
    // 老记录是空串, 前端拿到空数组, 不会报错。
    Json::Value attachments;
    if (parseJson(m.attachmentsJson, attachments) && attachments.isArray())
        j["attachments"] = attachments;
    else
        j["attachments"] = Json::Value(Json::arrayValue);
    return j;
}

// 音视频附件 -> 派活提示词里的一段说明。
// ⚠ 只报"有什么文件、在哪儿", 不假装模型能听/看 —— 模型确实吃不进音视频
//   (images 那条路是 vision 的 data URL, 只认图片)。需要内容时它得自己用工具去取,
//   文件已经在群文件空间里, 路径就是 /space/<channelId>/<path>。
// attachmentsJson 为空/非数组 -> 返回空串(调用方直接拼上, 不产生多余文本)。
static string attachmentPromptSuffix(const string &attachmentsJson)
{
    if (attachmentsJson.empty())
        return string();
    Json::Value atts;
    if (!parseJson(attachmentsJson, atts) || !atts.isArray() || atts.empty())
        return string();
    string out = "\n\n[这条消息带了 " + to_string((int)atts.size())
                 + " 个媒体附件(已存在群文件空间, 我这边看不到画面/听不到声音)]";
    for (Json::ArrayIndex i = 0; i < atts.size(); ++i)
    {
        const Json::Value &a = atts[i];
        const string kind = a.get("kind", "").asString();
        const string label = kind == "audio" ? "音频" : "视频";
        const double dur = a.get("dur", 0.0).asDouble();
        char durBuf[64] = {0};
        if (dur > 0)
            snprintf(durBuf, sizeof(durBuf), ", 时长 %.1f 秒", dur);
        char sizeBuf[64] = {0};
        const long long sz = a.get("size", (Json::Int64)0).asInt64();
        if (sz > 0)
            snprintf(sizeBuf, sizeof(sizeBuf), ", %.1f MB", (double)sz / (1024.0 * 1024.0));
        out += "\n  " + to_string((int)i + 1) + ". " + label + ": " + a.get("path", "").asString() +
               " (" + a.get("mime", "").asString() + durBuf + sizeBuf + ")";
    }
    out += "\n需要内容时请自己用工具获取(例如先用 group_info 看下载链接, 把文件拉下来再分析),"
           " 不要凭空猜测里面有什么。";
    return out;
}

// bot 的工作目录 = `bots/<userId>`, 由 userId 派生(server 是唯一真源; 管理台不再让人填)。
// userId 会做字符过滤: 只留 [A-Za-z0-9_-] —— 它是路径的一段, 不能让 `:`/`/`/`..` 漏进来。
static string botDirOf(const JZChatBot &b)
{
    string id;
    for (size_t i = 0; i < b.userId.size(); ++i)
    {
        const char c = b.userId[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        id += ok ? c : '_';
    }
    return "bots/" + id;
}

// bot 定义在 chat.db(bots + users), 不依赖 cli 上报(hello 里也早就不带了)。
// bot 任务归到**它自己的工作区**: <cli rootDir>/<bots/<userId>>。
// 任务记录/控制台按 project 归类, 不给的话所有 bot 任务都会挂在 cli 的 rootDir 下,
// 控制台里就"看不到 bot 的工作区"(2026-12-11 反馈)。
string JZAgentHttpServer::botWorkspaceOf(const string &agentId, const string &botDir) const
{
    if (agentId.empty() || botDir.empty())
        return string();
    string root;
    const uint64_t conn = m_cliLink ? m_cliLink->connOf(agentId) : 0;
    const JZCliServerOnlineAgent *a = conn ? m_cliLink->agentOf(conn) : nullptr;
    if (a)
        root = a->rootDir;
    if (root.empty())
    {
        auto it = m_known.find(agentId);
        if (it != m_known.end())
            root = it->second.rootDir;
    }
    if (root.empty())
        return string();
    return root + "/" + botDir;
}

// 这里把一行转成下发给 cli / 给网页用的 json:
//   id/key = users.id, agentId 表示"指派到哪个 cli", tools 用数组, dir 由 userId 派生。
static Json::Value botJsonOf(const JZChatBot &b)
{
    Json::Value o(Json::objectValue);
    o["userId"] = b.userId;      // = users.id: 唯一的 bot 标识, 没有 id/key 别名
    o["name"] = b.name.empty() ? b.userId : b.name;
    o["description"] = b.description;
    o["dir"] = botDirOf(b);
    o["model"] = b.model;
    o["agentId"] = b.agentId;
    Json::Value tools(Json::arrayValue);
    Json::Value arr;
    if (parseJson(b.toolsJson, arr) && arr.isArray())
    {
        for (Json::ArrayIndex i = 0; i < arr.size(); ++i)
            if (arr[i].isString())
                tools.append(arr[i]);
    }
    o["tools"] = tools;
    // tools 空 = 这个 bot 一个工具都不给(不继承 cli), 前端按「（无工具）」展示
    o["memory"] = (b.memoryOverride == 1);
    o["memoryOverride"] = (b.memoryOverride == 1) ? 1 : 0;
    o["enabled"] = b.enabled;
    o["phase"] = b.phase.empty() ? string("edit") : b.phase;
    o["createdAt"] = (Json::Int64)b.createdAt;
    o["updatedAt"] = (Json::Int64)b.updatedAt;
    o["createdBy"] = b.createdBy;
    return o;
}

// 参数统一为 users.id(bot 也是 users 一行)。agentId 是 bots.agent_id。
bool JZAgentHttpServer::findBot(const string &userId, Json::Value &bot, string &agentId,
                               string &botId) const
{
    agentId.clear();
    botId.clear();
    if (!m_chat || userId.empty())
        return false;
    JZChatBot b;
    if (!m_chat->findBot(userId, b) || !b.enabled)
        return false;
    agentId = b.agentId;
    botId = b.userId;
    bot = botJsonOf(b);
    return true;
}

std::vector<jz_hub::BotPackage> JZAgentHttpServer::botPackagesFor(const std::string &agentId) const
{
    std::vector<jz_hub::BotPackage> out;
    if (!m_chat || agentId.empty())
        return out;
    vector<JZChatBot> bots = m_chat->listBots();
    for (size_t i = 0; i < bots.size(); ++i)
    {
        const JZChatBot &b = bots[i];
        if (b.agentId != agentId || b.userId.empty() || !b.enabled)
            continue;
        jz_hub::BotPackage pkg;
        jz_hub::BotConfig &c = pkg.bot;
        c.id = b.userId;
        c.userId = b.userId;
        c.name = b.name.empty() ? b.userId : b.name;
        c.description = b.description;
        c.dir = botDirOf(b);          // 派生, 不信库里的旧值
        c.model = b.model;
        Json::Value arr;
        if (parseJson(b.toolsJson, arr) && arr.isArray())
        {
            for (Json::ArrayIndex t = 0; t < arr.size(); ++t)
                if (arr[t].isString())
                    c.tools.push_back(arr[t].asString());
        }
        c.memory = (b.memoryOverride == 1);
        c.memoryOverride = b.memoryOverride;
        c.enabled = b.enabled;
        c.createdBy = b.createdBy;

        // bot.json = 下发给 cli 的定义快照(人/排查都能看; 内容跟网页看到的同一份 json)
        jz_hub::BotFile f;
        f.path = "bot.json";
        f.content = Json::FastWriter().write(botJsonOf(b));
        pkg.files.push_back(f);
        out.push_back(pkg);
    }
    return out;
}

Json::Value JZAgentHttpServer::allBotsJson() const
{
    Json::Value out(Json::arrayValue);
    if (!m_chat)
        return out;
    vector<JZChatBot> bots = m_chat->listBots();
    for (auto &b : bots)
    {
        Json::Value o = botJsonOf(b);
        const uint64_t conn = m_cliLink->connOf(b.agentId);
        const JZCliServerOnlineAgent *a = conn ? m_cliLink->agentOf(conn) : nullptr;
        o["agentName"] = a && !a->name.empty() ? a->name : b.agentId;
        o["rootDir"] = a ? a->rootDir : string();
        o["online"] = conn > 0;
        out.append(o);
    }
    return out;
}

// ---------------------------------------------------------------------------
// 登录 / 会话
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiAuthLogin(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;

    int retry = 0;
    if (loginBanned(client, req, retry))
    {
        Json::Value j(Json::objectValue);
        j["error"] = "登录失败次数过多, 请 " + to_string(retry) + " 秒后再试";
        j["banned"] = true;
        j["retryAfterSec"] = retry;
        respondJson(client, req, 429, j);
        return;
    }

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string name = str_trimmed(body.get("name", body.get("username", "")).asString());
    const string password = body.get("password", "").asString();
    if (name.empty() || password.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少用户名或密码"));
        return;
    }

    const string ip = clientIpOf(req, client ? client->peerIp() : string(), m_config.http.trustProxy);
    JZChatUser u;
    string salt, hash;
    if (!m_chat || !m_chat->findUserByName(name, u) || u.status != "active" ||
        !m_chat->userPassword(u.id, salt, hash) ||
        !jzAuthVerifyPassword(password, salt, hash))
    {
        noteLoginFail(ip);
        Json::Value j(Json::objectValue);
        j["error"] = "用户名或密码错误, 或账号已禁用";
        respondJson(client, req, 401, j);
        return;
    }

    noteLoginOk(ip);
    m_chat->touchUserLogin(u.id);
    m_chat->pruneSessions();

    // 单会话 + token 不过期: createSession 先清掉该账号其它会话(旧设备被顶下线),
    // 新会话本身 expiresAt=0 永不过期 —— 只有再次登录/退出/改密/删号才失效。
    const string tk = jzAuthRandomToken();
    m_chat->createSession(jzAuthHashToken(tk), u.id, 0);
    // 已打开的网页长连(SSE)不走每请求鉴权, 这里主动复核一遍把旧会话的流踢掉
    kickStalePageStreams();

    Json::Value me(Json::objectValue);
    me["id"] = u.id;
    me["name"] = u.name;
    me["role"] = u.role;
    // 脚本可缓存这个 token 走 Bearer; 它不是密码, 重新登录/退出/改密即失效(且不设过期)。
    me["token"] = tk;
    Json::Value spaces(Json::arrayValue);
    vector<JZChatSpace> ss = (u.role == "admin" || u.role == "superadmin")
                                 ? m_chat->listSpaces() : m_chat->spacesOfUser(u.id);
    for (auto &s : ss)
        spaces.append(spaceJson(s));
    me["spaces"] = spaces;

    // secure 只在真 https 上加: 明文 HTTP 下带 Secure 的 cookie 浏览器不会回传
    const bool secure = isClientHttps(req, m_config.http.sslEnabled);
    const JZHttpCookie cookie = jzAuthLoginCookie(tk, secure);
    respondJson(client, req, 200, me, &cookie);
    jzInfo().noquote().nospace() << "登录: " << u.name << " (" << u.role << ") ip=" << ip;
}

void JZAgentHttpServer::onApiAuthLogout(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;
    // 清 cookie 之前先把这条会话从缓存里删掉, 否则别人拿到同一个 token 还能继续用。
    const string tk = sessionTokenOf(req);
    if (m_chat && !tk.empty())
        m_chat->deleteSession(jzAuthHashToken(tk));
    const bool secure = isClientHttps(req, m_config.http.sslEnabled);
    const JZHttpCookie cookie = jzAuthClearCookie(secure);
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    respondJson(client, req, 200, j, &cookie);
}

void JZAgentHttpServer::onApiAuthMe(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        Json::Value j(Json::objectValue);
        j["error"] = "未登录";
        j["needLogin"] = true;
        respondJson(client, req, 401, j);
        return;
    }
    Json::Value me(Json::objectValue);
    me["id"] = s.userId;
    me["name"] = s.name;
    me["role"] = s.role;
    me["admin"] = s.isAdmin();
    Json::Value spaces(Json::arrayValue);
    vector<JZChatSpace> ss = s.isAdmin() ? m_chat->listSpaces() : m_chat->spacesOfUser(s.userId);
    for (auto &sp : ss)
    {
        Json::Value o = spaceJson(sp);
        vector<JZChatChannel> cs = m_chat->listChannels(sp.id);
        o["channelCount"] = (int)cs.size();
        spaces.append(o);
    }
    me["spaces"] = spaces;

    // 滑动续期: token 不设过期, cookie 只决定"浏览器替我们留多久"。每次带有效会话
    // 打开页面(boot/chat/manage/login 都先调本接口)就重发 cookie, Max-Age 重新拉满 ——
    // 一直在用的设备永不掉登录, 只有连续闲置超过 kCookieDays 才需要重新输密码。
    const bool secure = isClientHttps(req, m_config.http.sslEnabled);
    const JZHttpCookie cookie = jzAuthLoginCookie(sessionTokenOf(req), secure);
    respondJson(client, req, 200, me, &cookie);
}

// ---------------------------------------------------------------------------
// 自助改密(所有登录用户, 含超级管理员): 验旧密码 -> 换新密码 -> 旧会话全失效。
// 单会话模型下"删光重建"会连当前设备一起踢掉, 所以给本设备换发一条新 token 并重发 cookie;
// 已打开的页面(SSE)用的就是这条旧 token, 一并把 tokenHash 升级成新的, 否则立刻弹"账号已在别处登录"。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiAuthPassword(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;
    const JZChatSession s = sessionOf(req);       // httpAuthGuard 已拦过, 这里再取一次拿 userId
    if (!s.valid)
    {
        Json::Value j(Json::objectValue);
        j["error"] = "未登录";
        j["reason"] = "none";
        respondJson(client, req, 401, j);
        return;
    }

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string oldPassword = body.get("oldPassword", "").asString();
    const string newPassword = body.get("newPassword", "").asString();
    if (oldPassword.empty() || newPassword.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少旧密码或新密码"));
        return;
    }
    if (newPassword.size() < 6 || newPassword.size() > 128)
    {
        respondJson(client, req, 400, Json::Value("密码长度必须在 6~128 个字符之间"));
        return;
    }
    if (oldPassword == newPassword)
    {
        respondJson(client, req, 400, Json::Value("新密码不能与旧密码相同"));
        return;
    }

    string salt, hash;
    if (!m_chat || !m_chat->userPassword(s.userId, salt, hash))
    {
        respondJson(client, req, 500, Json::Value("密码处理失败"));
        return;
    }
    // ⚠ 旧密码错必须回 400 而不是 401: 401 会被前端当成"会话失效"弹遮罩/跳登录页。
    if (!jzAuthVerifyPassword(oldPassword, salt, hash))
    {
        respondJson(client, req, 400, Json::Value("旧密码不正确"));
        return;
    }

    string salt2, hash2;
    if (!jzAuthHashPassword(newPassword, salt2, hash2))
    {
        respondJson(client, req, 500, Json::Value("密码处理失败"));
        return;
    }
    m_chat->setUserPassword(s.userId, salt2, hash2);

    // 改密 = 全部设备登出: 删掉该用户全部会话(含当前这条), 不再自动换发 token。
    // 长连也按 password_changed 关掉, 前端统一提示"密码已修改, 请重新登录"。
    m_chat->deleteSessionsOfUser(s.userId);
    kickStalePageStreams("password_changed", s.userId);

    const bool secure = isClientHttps(req, m_config.http.sslEnabled);
    const JZHttpCookie cookie = jzAuthClearCookie(secure);
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["passwordChanged"] = true;
    j["needLogin"] = true;
    j["message"] = "密码已修改，请重新登录";
    respondJson(client, req, 200, j, &cookie);
    jzInfo().noquote().nospace() << "改密: " << s.name << " (" << s.role << "), 全部会话已失效, 需重新登录";
}

// ---------------------------------------------------------------------------
// 注册: 邀请链接 + 自助建号
// ---------------------------------------------------------------------------
// host 取请求的 Host 头: 局域网里用 IP 访问就生成那个 IP 的链接, 复制给别人直接能用,
// 不必在配置里再维护一份"对外地址"。
static string inviteUrlOf(const JZHttpRequest &req, bool backendTls, const string &code)
{
    string host = req.header("Host");
    if (host.empty())
        host = "127.0.0.1";
    const bool https = isClientHttps(req, backendTls);
    return string(https ? "https://" : "http://") + host + "/register?invite=" + code;
}

void JZAgentHttpServer::onApiAdminInvites(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
        Json::Value arr(Json::arrayValue);
        vector<JZChatInvite> invs = m_chat->listInvites(100);
        for (auto &inv : invs)
        {
            Json::Value o(Json::objectValue);
            o["id"] = inv.id;
            o["code"] = inv.code;
            o["url"] = inviteUrlOf(req, m_config.http.sslEnabled, inv.code);
            o["createdAt"] = (Json::Int64)inv.createdAt;
            o["expiresAt"] = (Json::Int64)inv.expiresAt;
            o["usedBy"] = inv.usedBy;
            o["usedAt"] = (Json::Int64)inv.usedAt;
            o["state"] = !inv.usedBy.empty() ? "used"
                       : (inv.expiresAt > 0 && now > inv.expiresAt) ? "expired" : "active";
            arr.append(o);
        }
        Json::Value j(Json::objectValue);
        j["invites"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    // expiresDays: 0 = 永不过期; 默认 7 天。一次性使用, 用掉即作废。
    const int days = body.get("expiresDays", 7).asInt();
    const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
    const long long expiresAt = days > 0 ? now + (long long)days * 86400000LL : 0;

    const string code = jzAuthRandomToken(16);   // 32 位十六进制
    if (m_chat->createInvite(code, sessionOf(req).userId, expiresAt).empty())
    {
        respondJson(client, req, 500, Json::Value("生成邀请失败"));
        return;
    }

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["code"] = code;
    j["url"] = inviteUrlOf(req, m_config.http.sslEnabled, code);
    j["expiresAt"] = (Json::Int64)expiresAt;
    respondJson(client, req, 200, j);
}

void JZAgentHttpServer::onApiAuthRegister(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;

    int retry = 0;
    if (loginBanned(client, req, retry))
    {
        Json::Value j(Json::objectValue);
        j["error"] = "尝试次数过多, 请 " + to_string(retry) + " 秒后再试";
        j["retryAfterSec"] = retry;
        respondJson(client, req, 429, j);
        return;
    }

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string code = str_trimmed(body.get("code", "").asString());
    const string name = str_trimmed(body.get("name", "").asString());
    const string password = body.get("password", "").asString();
    if (code.empty() || name.empty() || password.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少邀请码、用户名或密码"));
        return;
    }
    if (name.size() > 32)
    {
        respondJson(client, req, 400, Json::Value("用户名最多 32 个字符"));
        return;
    }
    if (password.size() < 6 || password.size() > 128)
    {
        respondJson(client, req, 400, Json::Value("密码长度必须在 6~128 个字符之间"));
        return;
    }

    const string ip = clientIpOf(req, client ? client->peerIp() : string(), m_config.http.trustProxy);
    JZChatInvite inv;
    if (!m_chat || !m_chat->findInvite(code, inv))
    {
        noteLoginFail(ip);   // 乱填邀请码也计数, 否则就是个可以无限试的入口
        respondJson(client, req, 400, Json::Value("邀请链接无效"));
        return;
    }
    if (!inv.usedBy.empty())
    {
        respondJson(client, req, 400, Json::Value("邀请链接已被使用"));
        return;
    }
    const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
    if (inv.expiresAt > 0 && now > inv.expiresAt)
    {
        respondJson(client, req, 400, Json::Value("邀请链接已过期"));
        return;
    }

    JZChatUser dup;
    if (m_chat->findUserByName(name, dup))
    {
        respondJson(client, req, 400, Json::Value("用户名已被占用, 换一个"));
        return;
    }

    JZChatUser u;
    u.id = jzChatNewId("u");
    u.name = name;
    u.role = "member";          // 邀请只能注册普通用户; 管理员由 init_db.py / 后台改角色产生
    u.status = "active";
    u.createdAt = now;
    u.createdBy = inv.createdBy;

    string salt, hash;
    if (!jzAuthHashPassword(password, salt, hash))
    {
        respondJson(client, req, 400, Json::Value("密码处理失败"));
        return;
    }
    string error;
    if (!m_chat->createUser(u, salt, hash, error))
    {
        respondJson(client, req, 400, Json::Value(error));
        return;
    }
    // 邀请是"一次性"的: 上面查过一次, 这里再原子地抢一次, 两个人同时点同一个链接只有一个能成
    if (!m_chat->consumeInvite(code, u.id))
    {
        m_chat->deleteUser(u.id);
        respondJson(client, req, 409, Json::Value("邀请链接刚被别人用掉了, 请让管理员再生成一条"));
        return;
    }

    noteLoginOk(ip);
    m_chat->touchUserLogin(u.id);

    // 注册完直接给一条会话, 和登录成功一致(单会话, 不设过期)。
    const string tk = jzAuthRandomToken();
    m_chat->createSession(jzAuthHashToken(tk), u.id, 0);

    const bool secure = isClientHttps(req, m_config.http.sslEnabled);
    const JZHttpCookie cookie = jzAuthLoginCookie(tk, secure);
    Json::Value j(Json::objectValue);
    j["id"] = u.id;
    j["name"] = u.name;
    j["role"] = u.role;
    j["token"] = tk;            // 脚本缓存用; 退出/改密即失效
    j["spaces"] = Json::Value(Json::arrayValue);
    respondJson(client, req, 200, j, &cookie);
    jzInfo().noquote().nospace() << "注册: " << u.name << " ip=" << ip;
}

// ---------------------------------------------------------------------------
// 后台: 用户
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiAdminUsers(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        Json::Value arr(Json::arrayValue);
        vector<JZChatUser> us = m_chat->listUsers();
        for (auto &u : us)
        {
            // bot 也占 users 表一行(role='bot'), 但它不是账号: 只走「bot」页管理,
            // 混进用户表会被当成"成员"去改密/禁用, 所以这里就不发了
            if (u.role == "bot")
                continue;
            arr.append(userJson(u));
        }
        Json::Value j(Json::objectValue);
        j["users"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    // 建账号只有一条路: 管理员生成邀请链接, 用户自己注册(见 onApiAuthRegister)。
    // 这里只提供"看谁注册了"和"改角色/禁用/重置密码"。
    respondJson(client, req, 405, Json::Value("用户列表只支持 GET; 新建用户请用邀请链接"));
}

void JZAgentHttpServer::onApiAdminUserUpdate(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req) || !requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string id = body.get("id", "").asString();
    JZChatUser u;
    if (id.empty() || !m_chat->findUser(id, u))
    {
        respondJson(client, req, 404, Json::Value("用户不存在"));
        return;
    }

    const JZChatSession who = sessionOf(req);
    const bool wantRole = body.isMember("role");
    const bool wantStatus = body.isMember("status");
    const string newRole = wantRole ? body["role"].asString() : string();
    const string newStatus = wantStatus ? body["status"].asString() : string();
    const bool wantPassword = body.get("resetPassword", false).asBool() ||
                              !body.get("password", "").asString().empty();

    // 超级管理员是最初 init_db.py 种下的那个账号: 不能降级/禁用; 密码只有本人能改
    // (在网页上点自己那行的「修改密码」, 走 /api/auth/password 要验旧密码)。
    if (u.role == "superadmin")
    {
        if (wantPassword && who.userId != id)
        {
            respondJson(client, req, 403, Json::Value("超级管理员密码只能本人修改"));
            return;
        }
        if ((wantRole && newRole != "superadmin") || (wantStatus && newStatus != "active"))
        {
            respondJson(client, req, 403, Json::Value("超级管理员不能降级或禁用"));
            return;
        }
    }
    // 普通管理员也不能把自己降级/禁用, 否则会把自己锁在外面。
    if (who.userId == id)
    {
        // 自己改自己别走"重置": 随机密码 + 踢掉全部会话 = 自己立刻掉线且新密码可能没抄下来。
        if (wantPassword)
        {
            respondJson(client, req, 400, Json::Value("修改自己的密码请用页头「改密码」(需要旧密码)"));
            return;
        }
        if ((wantRole && newRole != u.role) || (wantStatus && newStatus != u.status))
        {
            respondJson(client, req, 403, Json::Value("不能修改自己的角色或状态"));
            return;
        }
    }
    if (wantRole && newRole != "admin" && newRole != "member")
    {
        respondJson(client, req, 400, Json::Value("角色只能是 admin 或 member"));
        return;
    }
    if (wantStatus && newStatus != "active" && newStatus != "disabled")
    {
        respondJson(client, req, 400, Json::Value("状态只能是 active 或 disabled"));
        return;
    }

    if (wantRole)
        m_chat->setUserRole(id, newRole);
    if (wantStatus)
        m_chat->setUserStatus(id, newStatus);

    Json::Value j(Json::objectValue);
    j["ok"] = true;

    // 改密一律清掉该用户的全部会话 —— 旧 token 必须立即失效。
    const bool reset = body.get("resetPassword", false).asBool();
    string newPassword = body.get("password", "").asString();
    if (reset && newPassword.empty())
        newPassword = jzAuthRandomPassword();
    if (!newPassword.empty())
    {
        if (newPassword.size() < 6 || newPassword.size() > 128)
        {
            respondJson(client, req, 400, Json::Value("密码长度必须在 6~128 个字符之间"));
            return;
        }
        string salt, hash;
        if (!jzAuthHashPassword(newPassword, salt, hash))
        {
            respondJson(client, req, 500, Json::Value("密码处理失败"));
            return;
        }
        m_chat->setUserPassword(id, salt, hash);
        m_chat->deleteSessionsOfUser(id);
        kickStalePageStreams();     // 改密即踢线: 该用户已打开的页面立刻断开
        if (reset)
            j["password"] = newPassword;   // 临时密码只显示这一次
        j["passwordChanged"] = true;
    }
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// 后台: 协作空间
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiAdminSpaces(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        Json::Value arr(Json::arrayValue);
        vector<JZChatSpace> ss = m_chat->listSpaces();
        for (auto &s : ss)
        {
            Json::Value o = spaceJson(s);
            o["memberCount"] = (int)m_chat->spaceMembers(s.id).size();
            o["channelCount"] = (int)m_chat->listChannels(s.id).size();
            arr.append(o);
        }
        Json::Value j(Json::objectValue);
        j["spaces"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string name = str_trimmed(body.get("name", "").asString());
    if (name.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少空间名"));
        return;
    }
    const JZChatSession who = sessionOf(req);
    const string sid = m_chat->createSpace(name, who.userId);
    if (sid.empty())
    {
        respondJson(client, req, 500, Json::Value("创建空间失败"));
        return;
    }
    m_chat->addMember(sid, "user", who.userId);
    // 每个空间自带一个"总群": 建完就能直接说话, 不用再点一次"新建群聊"
    m_chat->createChannel(sid, "总群", "default");
    chatInvalidateMembers(sid);

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["id"] = sid;
    respondJson(client, req, 200, j);
}

void JZAgentHttpServer::onApiAdminSpaceDetail(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;
    const string sid = req.queryParam("id");
    JZChatSpace sp;
    if (sid.empty() || !m_chat->findSpace(sid, sp))
    {
        respondJson(client, req, 404, Json::Value("空间不存在"));
        return;
    }

    Json::Value j = spaceJson(sp);
    Json::Value members(Json::arrayValue);
    vector<pair<string, string> > ms = m_chat->spaceMembers(sid);
    for (auto &kv : ms)
    {
        Json::Value o(Json::objectValue);
        o["kind"] = kv.first;
        o["userId"] = kv.second;
        if (kv.first == "user")
        {
            JZChatUser u;
            if (m_chat->findUser(kv.second, u))
            {
                o["name"] = u.name;
                o["role"] = u.role;
                o["status"] = u.status;
            }
        }
        else
        {
            Json::Value bot;
            string aid, bid;
            if (findBot(kv.second, bot, aid, bid))
            {
                o["name"] = bot.get("name", bid).asString();
                o["agentId"] = aid;
                o["online"] = m_cliLink->connOf(aid) > 0;
            }
        }
        members.append(o);
    }
    j["members"] = members;

    Json::Value chs(Json::arrayValue);
    vector<JZChatChannel> cs = m_chat->listChannels(sid);
    for (auto &c : cs)
        chs.append(channelJson(c));
    j["channels"] = chs;
    respondJson(client, req, 200, j);
}

void JZAgentHttpServer::onApiAdminSpaceMembers(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req) || !requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string sid = body.get("spaceId", "").asString();
    JZChatSpace sp;
    if (sid.empty() || !m_chat->findSpace(sid, sp))
    {
        respondJson(client, req, 404, Json::Value("空间不存在"));
        return;
    }

    // kind 只是 space_members 上的标签, 权威是 users.role —— 前端传的 kind 一律不看。
    const Json::Value &add = body["add"];
    if (add.isArray())
    {
        for (Json::ArrayIndex i = 0; i < add.size(); ++i)
        {
            const string id = add[i].get("id", body.get("userId", "")).asString();
            if (id.empty())
                continue;
            JZChatUser u;
            if (!m_chat->findUser(id, u))
                continue;      // 不存在的 id 直接跳过(人和 bot 都是 users 行)
            const string kind = (u.role == "bot") ? "bot" : "user";
            if (kind == "bot")
            {
                // bots 行没了(被停用/删过) = 邀请进去也没人回话
                Json::Value tmp;
                string ta, tb;
                if (!findBot(id, tmp, ta, tb))
                    continue;
            }
            m_chat->addMember(sid, kind, id);
        }
    }
    const Json::Value &del = body["remove"];
    if (del.isArray())
    {
        for (Json::ArrayIndex i = 0; i < del.size(); ++i)
        {
            const string id = del[i].get("id", body.get("userId", "")).asString();
            if (id.empty())
                continue;
            JZChatUser u;
            if (m_chat->findUser(id, u))
            {
                m_chat->removeMember(sid, u.role == "bot" ? "bot" : "user", id);
            }
            else
            {
                // users 行已没了(删号): 两种标签都清一遍, 别留脏成员
                m_chat->removeMember(sid, "user", id);
                m_chat->removeMember(sid, "bot", id);
            }
        }
    }
    chatInvalidateMembers(sid);

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    respondJson(client, req, 200, j);
}

// bot 定义维护: 存在 chat.db(bots + users), 不再从 cli 上报里只读。
//   GET  /api/admin/bots                 → {bots:[...]}
//   POST /api/admin/bots {action,...}    → create / update / delete
void JZAgentHttpServer::onApiAdminBots(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;
    if (req.methodString() == "GET")
    {
        Json::Value j(Json::objectValue);
        j["bots"] = allBotsJson();
        respondJson(client, req, 200, j);
        return;
    }
    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string action = body.get("action", "create").asString();
    const string userId = body.get("userId", "").asString();

    if (action == "delete")
    {
        if (userId.empty() || !m_chat->deleteBot(userId))
        {
            respondJson(client, req, 404, Json::Value("bot 不存在"));
            return;
        }
        Json::Value j(Json::objectValue);
        j["ok"] = true;
        respondJson(client, req, 200, j);
        return;
    }

    // 部署: 把定义推给它那台 cli(建目录 + 写 bot.json)。**只有 cli 在线才能部署**;
    // 离线时保存只更新 server(phase 仍是 edit), 等它上线 hello 时自动同步。
    if (action == "deploy")
    {
        JZChatBot base;
        if (userId.empty() || !m_chat->findBot(userId, base))
        {
            respondJson(client, req, 404, Json::Value("bot 不存在"));
            return;
        }
        if (base.agentId.empty() || m_cliLink->connOf(base.agentId) == 0)
        {
            respondJson(client, req, 400,
                        Json::Value("cli 不在线, 无法部署(上线后会自动同步)"));
            return;
        }
        base.dir = botDirOf(base);
        base.phase = "deployed";
        if (!m_chat->updateBot(base))
        {
            respondJson(client, req, 500, Json::Value("部署状态写库失败"));
            return;
        }
        m_cliLink->pushBotConfig(base.agentId);

        Json::Value j(Json::objectValue);
        j["ok"] = true;
        j["bot"] = botJsonOf(base);
        respondJson(client, req, 200, j);
        return;
    }

    JZChatBot b;
    if (action == "update")
    {
        if (userId.empty() || !m_chat->findBot(userId, b))
        {
            respondJson(client, req, 404, Json::Value("bot 不存在"));
            return;
        }
    }
    else
    {
        static int s_seq = 0;
        b.userId = userId;
        if (b.userId.empty())
            b.userId = "b" + std::to_string((long long)JZDateTime::currentMSecsSinceEpoch()) +
                       "-" + std::to_string(++s_seq);
        b.createdBy = req.header("X-JZ-User");
    }

    if (body.isMember("agentId"))
        b.agentId = body["agentId"].asString();
    if (body.isMember("name"))
        b.name = body["name"].asString();
    if (body.isMember("description"))
        b.description = body["description"].asString();
    if (body.isMember("dir"))
        b.dir = body["dir"].asString();
    if (body.isMember("model"))
        b.model = body["model"].asString();
    if (body.isMember("enabled"))
        b.enabled = body["enabled"].asBool();
    // memory 没有"继承"这一档: 不传 / null = 关, 只有 true 才开
    if (body.isMember("memory"))
        b.memoryOverride = (body["memory"].isBool() && body["memory"].asBool()) ? 1 : 0;
    if (body.isMember("tools") && body["tools"].isArray())
        b.toolsJson = Json::FastWriter().write(body["tools"]);

    if (b.name.empty())
    {
        respondJson(client, req, 400, Json::Value("bot 名字不能为空"));
        return;
    }
    // 工作目录**不再由管理台填写**: 一律 `bots/<userId>`(server 派生, cli 只是镜像)。
    // 这样改名字/工具不会换工作区, 也不会有人填出一个不存在的路径。
    b.dir = botDirOf(b);
    if (b.model.empty())
    {
        respondJson(client, req, 400, Json::Value("固定模型不能为空(填 server config.json 的 llm.models 里的模型名)"));
        return;
    }

    bool ok = false;
    if (action == "update")
    {
        ok = m_chat->updateBot(b);
    }
    else
    {
        string err;
        ok = m_chat->createBot(b, err);
        if (!ok)
            respondJson(client, req, 400, Json::Value(err));
    }
    if (action == "update" && !ok)
    {
        respondJson(client, req, 500, Json::Value("保存失败"));
        return;
    }
    if (!ok)
        return;

    JZChatBot saved;
    m_chat->findBot(b.userId, saved);
    // 已部署过的 bot: 改完立刻把新定义同步给它那台 cli(离线就等 hello 自动同步)
    if (saved.phase == "deployed")
        m_cliLink->pushBotConfig(saved.agentId);

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["bot"] = botJsonOf(saved);
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// CLI 管理: 接入注册表 + 一台 cli 的远端节点清单(link 模式 agent_node)。
//   真源都在 server 的 data/agents.json:
//     · 注册(token/enabled): **只有注册过且启用的 cli 才被控制面接受**(应用层 hello 按 id 核对 token)
//       —— 表里没有这台 = 连不上；没有"未注册档案"这种状态
//     · 节点清单: hello 之后 / 后台保存时经控制面 nodeConfig 包下发
//   GET  /api/admin/clis → {clis:[{agentId,enabled,online,...,nodes,runtime}]}
//   POST /api/admin/clis {action,...}:
//     register {agentId,name,token} → {ok,token}   ← token 必传(页面随机生成); 明文只在这一刻返回
//     reset    {agentId,token}     → {ok,token}
//     enable / disable {agentId}
//     delete   {agentId}                       ← 注销(在线则立刻断开)
//     nodes    {agentId,nodes}                 ← 覆盖保存 + 在线即刻下发
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiAdminClis(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        Json::Value arr(Json::arrayValue);
        for (const auto &kv : m_known)
        {
            const KnownAgent &a = kv.second;
            const uint64_t conn = m_cliLink->connOf(a.agentId);
            const JZCliServerOnlineAgent *o = (conn != 0) ? m_cliLink->agentOf(conn) : nullptr;

            Json::Value j(Json::objectValue);
            j["agentId"] = a.agentId;
            j["name"] = a.name;
            j["version"] = a.version;
            j["rootDir"] = a.rootDir;
            j["modelName"] = a.modelName;
            j["online"] = (conn != 0);
            j["busy"] = o ? o->busy : false;
            j["lastSeen"] = (Json::Int64)(o ? o->lastSeen : a.lastSeen);
            // 接入注册: token 明文不出 server(注册/重置那一次才返回); 在表里 = 已注册, 只有停用与否
            j["enabled"] = a.enabled;

            // 配置的节点(唯一真源); token 只回"有没有", 明文不出 server
            Json::Value nodes(Json::arrayValue);
            for (const jz_hub::CliNode &n : a.nodes)
            {
                Json::Value jn(Json::objectValue);
                jn["name"] = n.name;
                jn["host"] = n.host;
                jn["port"] = n.port;
                jn["hasToken"] = !n.token.empty();
                nodes.append(jn);
            }
            j["nodes"] = nodes;

            // 运行时状态(cli 上报的 NodeInfo): 在线/忙/错误, 前端按名字对着看
            Json::Value rt(Json::arrayValue);
            if (o)
            {
                for (const jz_hub::NodeInfo &n : o->nodes)
                {
                    Json::Value jn(Json::objectValue);
                    jn["name"] = n.name;
                    jn["target"] = n.target;
                    jn["online"] = n.online;
                    jn["busy"] = n.busy;
                    jn["nodeName"] = n.nodeName;
                    jn["shell"] = n.shell;
                    jn["error"] = n.error;
                    rt.append(jn);
                }
            }
            j["runtime"] = rt;
            arr.append(j);
        }
        Json::Value out(Json::objectValue);
        out["clis"] = arr;
        respondJson(client, req, 200, out);
        return;
    }

    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string agentId = str_trimmed(body.get("agentId", "").asString());
    if (agentId.empty())
    {
        respondJson(client, req, 400, Json::Value("agentId 不能为空(要配置哪台 cli)"));
        return;
    }
    const string action = body.get("action", "").asString();

    // ---- 注册表操作 ----
    if (action == "register" || action == "reset")
    {
        string err;
        // token 必传(页面随机生成 / 手工填), 空或不合规 -> 400
        const string reqToken = str_trimmed(body.get("token", "").asString());
        const string token = (action == "register")
            ? registerCli(agentId, str_trimmed(body.get("name", "").asString()), reqToken, err)
            : resetCliToken(agentId, reqToken, err);
        if (token.empty())
        {
            respondJson(client, req, 400, Json::Value(err));
            return;
        }
        broadcastAgentEvent();
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        out["agentId"] = agentId;
        out["token"] = token;      // 明文只在这一个响应里出现: 抄进 cli 配置的 server.token
        respondJson(client, req, 200, out);
        return;
    }
    if (action == "enable" || action == "disable")
    {
        string err;
        if (!setCliEnabled(agentId, action == "enable", err))
        {
            respondJson(client, req, 400, Json::Value(err));
            return;
        }
        broadcastAgentEvent();
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        out["agentId"] = agentId;
        out["enabled"] = (action == "enable");
        respondJson(client, req, 200, out);
        return;
    }
    if (action == "delete")
    {
        string err;
        if (!removeCli(agentId, err))
        {
            respondJson(client, req, 400, Json::Value(err));
            return;
        }
        broadcastAgentEvent();
        Json::Value out(Json::objectValue);
        out["ok"] = true;
        out["agentId"] = agentId;
        respondJson(client, req, 200, out);
        return;
    }
    if (action != "nodes")
    {
        respondJson(client, req, 400,
                    Json::Value("action 必须是 register / reset / enable / disable / delete / nodes"));
        return;
    }

    // ---- 节点清单(nodes) ----
    const Json::Value &in = body["nodes"];
    if (!in.isArray())
    {
        respondJson(client, req, 400,
                    Json::Value("nodes 必须是数组(空数组 = 这台 cli 不挂任何远端节点)"));
        return;
    }

    KnownAgent *old = nullptr;
    auto oi = m_known.find(agentId);
    if (oi != m_known.end())
        old = &oi->second;

    std::vector<jz_hub::CliNode> nodes;
    std::set<std::string> names;
    for (Json::ArrayIndex i = 0; i < in.size(); ++i)
    {
        const Json::Value &item = in[i];
        if (!item.isObject())
        {
            respondJson(client, req, 400, Json::Value("nodes 的每一项必须是对象"));
            return;
        }
        jz_hub::CliNode n;
        n.name = str_trimmed(item.get("name", "").asString());
        n.host = str_trimmed(item.get("host", "").asString());
        n.port = item.get("port", 7500).asInt();
        if (n.name.empty() || n.host.empty())
        {
            respondJson(client, req, 400, Json::Value("节点的 name / host 都不能为空"));
            return;
        }
        if (n.port <= 0 || n.port > 65535)
        {
            respondJson(client, req, 400,
                        Json::Value("节点端口不合法: " + std::to_string(n.port)));
            return;
        }
        if (!names.insert(n.name).second)
        {
            respondJson(client, req, 400, Json::Value("节点名重复: " + n.name));
            return;
        }
        // token 留空 = 沿用同名节点已存的(前端不回明文); 仍然空 = 拒绝
        // (node 侧 JZNetServer 也带 token, 不一致的表现只是"连不上、包解不开")
        n.token = str_trimmed(item.get("token", "").asString());
        if (n.token.empty() && old)
        {
            for (const jz_hub::CliNode &pv : old->nodes)
            {
                if (pv.name == n.name)
                {
                    n.token = pv.token;
                    break;
                }
            }
        }
        if (n.token.empty())
        {
            respondJson(client, req, 400,
                        Json::Value("节点 " + n.name +
                                    " 的 token 不能为空(必须与 node 侧一致)"));
            return;
        }
        nodes.push_back(n);
    }

    auto ni = m_known.find(agentId);
    if (ni == m_known.end() || ni->second.token.empty())
    {
        respondJson(client, req, 400,
                    Json::Value("这台 cli 还没注册: 先在「CLI」页注册它, 再配远端节点"));
        return;
    }
    KnownAgent &a = ni->second;
    a.nodes = nodes;
    if (a.lastSeen == 0)
        a.lastSeen = JZDateTime::currentMSecsSinceEpoch();
    saveAgentStore();

    // 在线就立刻推; 离线等它下次 hello(hello 分支里会发)。空清单也推 = "以这份为准"。
    const bool pushed = (m_cliLink->connOf(agentId) != 0);
    m_cliLink->pushNodeConfig(agentId);

    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["agentId"] = agentId;
    out["pushed"] = pushed;
    respondJson(client, req, 200, out);
}

void JZAgentHttpServer::onApiAdminBilling(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    // 计费跟随任务表: 群聊派活 = origin='chat' 的任务(一次 @bot = 一条任务 = 一次用户请求)。
    // 成本/token 在任务完成时由 recordEnd 算好落进 billing, 这里只做聚合。
    vector<JZAgentTaskRecord> recs;
    m_cliLink->loadBillingRows(recs);
    const string dayKey = chatDayKey();
    const long long dayStart = chatDayStartMs();

    struct UserAgg
    {
        std::string userId;
        int todayCount = 0, totalCount = 0, requests = 0;
        long long prompt = 0, cached = 0, completion = 0;
        double cost = 0;
    };
    map<string, UserAgg> agg;
    vector<const JZAgentTaskRecord *> chatTasks;
    for (size_t i = 0; i < recs.size(); ++i)
    {
        const JZAgentTaskRecord &r = recs[i];
        if (r.origin != "chat")
            continue;
        const bool today = r.startMs >= dayStart;
        UserAgg &a = agg[r.submitterId];
        a.userId = r.submitterId;
        a.totalCount++;
        if (today)
            a.todayCount++;
        if (r.billing.isObject())
        {
            a.requests += (int)r.billing.get("requests", 0).asInt();
            a.prompt += (long long)r.billing.get("prompt", 0).asInt64();
            a.cached += (long long)r.billing.get("cached", 0).asInt64();
            a.completion += (long long)r.billing.get("completion", 0).asInt64();
            a.cost += r.billing.get("cost", 0.0).asDouble();
        }
        else if (today)
        {
            a.requests += 1;   // 老任务没有 billing 字段: 至少按 1 次请求计
        }
        chatTasks.push_back(&r);
    }

    Json::Value j(Json::objectValue);
    j["memberDailyQuota"] = m_config.http.chatMemberDailyQuota;
    j["dayKey"] = dayKey;

    Json::Value sums(Json::arrayValue);
    for (auto it = agg.begin(); it != agg.end(); ++it)
    {
        JZChatUser u;
        const bool found = m_chat && m_chat->findUser(it->second.userId, u);
        Json::Value o(Json::objectValue);
        o["userId"] = it->second.userId;
        o["name"] = found ? u.name : it->second.userId;
        o["role"] = found ? u.role : string("member");
        o["todayCount"] = it->second.todayCount;
        o["totalCount"] = it->second.totalCount;
        o["requests"] = it->second.requests;
        o["prompt"] = (Json::Int64)it->second.prompt;
        o["cached"] = (Json::Int64)it->second.cached;
        o["completion"] = (Json::Int64)it->second.completion;
        o["cost"] = it->second.cost;
        sums.append(o);
    }
    j["summary"] = sums;

    // 最近明细: startMs 倒序前 100 条
    sort(chatTasks.begin(), chatTasks.end(),
         [](const JZAgentTaskRecord *a, const JZAgentTaskRecord *b)
         { return a->startMs > b->startMs; });
    Json::Value rows(Json::arrayValue);
    const size_t n = min<size_t>(chatTasks.size(), 100);
    for (size_t i = 0; i < n; ++i)
    {
        const JZAgentTaskRecord &r = *chatTasks[i];
        JZChatUser u;
        const bool found = m_chat && m_chat->findUser(r.submitterId, u);
        Json::Value o(Json::objectValue);
        o["taskId"] = r.taskId;
        o["userName"] = found ? u.name : r.submitterId;
        o["agentId"] = r.agentId;
        o["channelId"] = r.billing.isObject() ? r.billing.get("channelId", "").asString() : "";
        o["userId"] = r.billing.isObject() ? r.billing.get("botKey", "").asString() : "";
        o["startMs"] = (Json::Int64)r.startMs;
        o["state"] = r.state;
        o["requests"] = r.billing.isObject() ? (int)r.billing.get("requests", 0).asInt() : 1;
        o["prompt"] = (Json::Int64)(r.billing.isObject() ? r.billing.get("prompt", 0).asInt64() : 0);
        o["cached"] = (Json::Int64)(r.billing.isObject() ? r.billing.get("cached", 0).asInt64() : 0);
        o["completion"] = (Json::Int64)(r.billing.isObject() ? r.billing.get("completion", 0).asInt64() : 0);
        o["cost"] = r.billing.isObject() ? r.billing.get("cost", 0.0).asDouble() : 0.0;
        rows.append(o);
    }
    j["rows"] = rows;
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// 群聊上下文管理(管理员): 查看 / 重置 / 主动压缩
//   GET  -> 列出每个 (频道 × bot) 的上下文链: 当前 ctxId / 消息数 / 最后活动
//   POST {action: reset|compress, channelId, botKey} 
//     reset   归档当前 ctx 文件, 下次 @bot 从全新上下文开始;
//     compress下发一条 compress_only 维护任务(origin=maintain, 不计入客户配额),
//              cli 把当前上下文交给 LLM 折叠成摘要, 不回复用户。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiAdminChatContext(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        Json::Value j(Json::objectValue);
        Json::Value arr(Json::arrayValue);
        vector<JZAgentTaskRecord> recs;
        m_cliLink->loadBillingRows(recs);
        // 按 (channelId, botKey) 聚合, 取该链最新一条任务的 contextId
        map<string, const JZAgentTaskRecord *> latest;
        for (size_t i = 0; i < recs.size(); ++i)
        {
            const JZAgentTaskRecord &r = recs[i];
            if (r.origin != "chat" || !r.billing.isObject())
                continue;
            const string channelId = r.billing.get("channelId", "").asString();
            const string botKey = r.billing.get("botKey", "").asString();
            if (channelId.empty() || botKey.empty())
                continue;
            const string key = channelId + "\x1f" + botKey;
            auto it = latest.find(key);
            if (it == latest.end() || it->second->startMs < r.startMs)
                latest[key] = &r;
        }
        for (auto it = latest.begin(); it != latest.end(); ++it)
        {
            const JZAgentTaskRecord &r = *it->second;
            const string channelId = r.billing.get("channelId", "").asString();
            const string botKey = r.billing.get("botKey", "").asString();
            Json::Value o(Json::objectValue);
            o["channelId"] = channelId;
            JZChatChannel ch;
            o["channelName"] = (m_chat && m_chat->findChannel(channelId, ch)) ? ch.name : channelId;
            o["userId"] = botKey;   // = bot 的 users.id
            Json::Value bot;
            string agentId, botId;
            if (findBot(botKey, bot, agentId, botId))
                o["botName"] = bot.get("name", botKey).asString();
            else
                o["botName"] = botKey;
            o["ctxId"] = r.contextId;
            {
                string base;
                int epoch = 1;
                chatCtxParseEpoch(r.contextId, base, epoch);
                o["epoch"] = epoch;
            }
            o["lastMs"] = (Json::Int64)r.startMs;
            o["msgCount"] = 0;
            const TaskContext ctx = m_cliLink->loadContextFile(r.contextId);
            o["msgCount"] = (int)ctx.history.size();
            // 当前上下文大小: 取该链最后一条任务带回的 usage.context_tokens
            // (= cli 的 windowTokens(), 最后一轮真正会发给模型的量), 和控制台的上下文圈同口径。
            // 老任务没有 usage 或模型不上报时为 0, 网页退化成 "—"。
            o["ctxTokens"] = (Json::Int64)(r.usage.isObject() ? r.usage.get("context_tokens", 0).asInt64() : 0);
            arr.append(o);
        }
        j["rows"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;
    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string action = body.get("action", "").asString();
    const string channelId = body.get("channelId", "").asString();
    const string botKey = body.get("userId", body.get("botKey", "")).asString();
    if (action != "reset" && action != "compress")
    {
        respondJson(client, req, 400, Json::Value("action 只支持 reset / compress"));
        return;
    }
    if (channelId.empty() || botKey.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 channelId / userId"));
        return;
    }
    // botKey 就是 bot 的 users.id; agentId 从 bots 表取(维护任务下发给它所属的 cli)。
    Json::Value botCfg;
    string agentId, botId;
    if (!findBot(botKey, botCfg, agentId, botId))
    {
        respondJson(client, req, 400, Json::Value("未知的 bot: " + botKey));
        return;
    }

    // 当前上下文代(与派活同一来源); 没派过活 = 从 e1 开始, 此时压缩/重置无意义。
    const string ctxId = chatContextIdFor(channelId, botKey);
    if (action == "reset")
    {
        // 重置 = 递增新代: 旧代文件保持原名不动(任务记录/ctxId 可回溯), 新派活用新代。
        const string next = chatResetContextEpoch(channelId, botKey);
        Json::Value j(Json::objectValue);
        j["ok"] = true;
        j["nextCtxId"] = next;
        j["msg"] = "已重置: 新上下文代 " + next + "(旧代文件与任务记录保留, 可从任务回溯)";
        respondJson(client, req, 200, j);
        return;
    }

    // compress: 下发 compress_only 维护任务
    const TaskContext ctx = m_cliLink->loadContextFile(ctxId);
    const int histCount = (int)ctx.history.size();
    if (histCount == 0)
    {
        respondJson(client, req, 400, Json::Value("没有可压缩的上下文(该代还没产生对话)"));
        return;
    }
    const JZChatSession sess = sessionOf(req);
    Json::Value body2(Json::objectValue);
    body2["agentId"] = agentId;
    body2["bot"] = botId;
    body2["contextId"] = ctxId;
    body2["compress_only"] = true;
    body2["submitter"] = sess.userId;
    body2["taskTimeoutMs"] = 900000;
    Json::Value ack;
    string error;
    const int code = submitTask(body2, nullptr, ack, error, "maintain");
    if (code >= 400)
    {
        respondJson(client, req, 400, Json::Value("压缩任务下发失败: " + error));
        return;
    }
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["taskId"] = ack.get("id", "").asString();
    j["msg"] = "已下发压缩任务, bot 完成后上下文即被折叠成摘要(不回复用户)";
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// 群聊
// ---------------------------------------------------------------------------
void JZAgentHttpServer::chatInvalidateMembers(const string &spaceId)
{
    m_spaceUsers.erase(spaceId);
}

void JZAgentHttpServer::chatLoadMembers(const string &spaceId)
{
    vector<string> ids;
    vector<pair<string, string> > ms = m_chat ? m_chat->spaceMembers(spaceId)
                                              : vector<pair<string, string> >();
    for (auto &kv : ms)
    {
        if (kv.first == "user")
            ids.push_back(kv.second);
    }
    m_spaceUsers[spaceId] = ids;
}

// 群聊上下文当前代 ctxId: 同一代内所有 @bot 复用(连续会话)。
// 权威在 chat.db.channel_meta(m_chatCtxCurrent 只是进程内缓存);
// 库里没有(第一次派活)才从任务记录兜底, 再没有就从 e1 开始。
string JZAgentHttpServer::chatContextIdFor(const string &channelId, const string &userId)
{
    if (channelId.empty() || userId.empty())
        return string();
    const string key = channelId + "\x1f" + userId;
    auto it = m_chatCtxCurrent.find(key);
    if (it != m_chatCtxCurrent.end())
        return it->second;

    JZChatChannelState st;
    if (m_chat && m_chat->getChannelState(channelId, userId, st) && !st.ctxId.empty())
    {
        m_chatCtxCurrent[key] = st.ctxId;
        m_chatLastDispatchSeq[key] = st.lastMsgSeq;
        return st.ctxId;
    }

    // 老数据兜底: 任务记录里该链最新一条 chat 任务的 contextId
    string latest;
    long long lastMs = 0;
    long long latestSeq = 0;
    vector<JZAgentTaskRecord> recs;
    m_cliLink->loadBillingRows(recs);
    for (size_t i = 0; i < recs.size(); ++i)
    {
        const JZAgentTaskRecord &r = recs[i];
        // 定时任务(origin='schedule')跑的是同一条群聊链: 兜底恢复上下文时也要算进来,
        // 否则服务重启后只被定时任务推进过的会话会被当成新会话(e1)从头开始。
        if ((r.origin != "chat" && r.origin != "schedule") || !r.billing.isObject())
            continue;
        if (r.billing.get("channelId", "").asString() != channelId ||
            r.billing.get("botKey", "").asString() != userId)
            continue;
        if (latest.empty() || r.startMs >= lastMs)
        {
            latest = r.contextId;
            lastMs = r.startMs;
            const Json::Int64 lsq = r.billing.get("lastMsgSeq", (Json::Int64)0).asInt64();
            if (lsq > 0)
                latestSeq = lsq;
        }
    }
    if (latest.empty())
        latest = "chat-" + channelId + "-" + userId + "-e1";
    m_chatCtxCurrent[key] = latest;
    if (latestSeq > 0)
        m_chatLastDispatchSeq[key] = latestSeq;

    // 首次见到这条链: 落一条状态, 之后重启也能直接读出来。
    JZChatChannelState ns;
    ns.channelId = channelId;
    ns.userId = userId;
    ns.ctxId = latest;
    ns.lastMsgSeq = latestSeq;
    string base;
    int epoch = 1;
    chatCtxParseEpoch(latest, base, epoch);
    ns.currentEpoch = epoch;
    if (m_chat)
    {
        m_chat->upsertChannelState(ns);
        JZChatEpoch e;
        e.channelId = channelId;
        e.userId = userId;
        e.epoch = epoch;
        e.ctxId = latest;
        e.reason = "init";
        m_chat->appendEpoch(e);
    }
    return latest;
}

// 该链上次派活时已随提交带给 cli 的群消息 seq(0 = 还没派过, 从最早就开始补)。
long long JZAgentHttpServer::chatLastDispatchSeq(const string &channelId, const string &userId) const
{
    const string key = channelId + "\x1f" + userId;
    auto it = m_chatLastDispatchSeq.find(key);
    if (it != m_chatLastDispatchSeq.end())
        return it->second;
    JZChatChannelState st;
    if (m_chat && m_chat->getChannelState(channelId, userId, st))
        return st.lastMsgSeq;
    return 0;
}

// 该链当前任务 taskId。state.task_id 为空串(重置过)就不再回退任务记录,
// 避免复用旧代那套 A2A history。
std::string JZAgentHttpServer::chatTaskIdFor(const string &channelId, const string &userId)
{
    const string key = channelId + "\x1f" + userId;
    auto it = m_chatTaskIdCurrent.find(key);
    if (it != m_chatTaskIdCurrent.end())
    {
        if (it->second.empty())
            jzInfo() << "群聊任务链已被重置, 本次将新建任务: " << key.c_str();
        return it->second;
    }

    JZChatChannelState st;
    if (m_chat && m_chat->getChannelState(channelId, userId, st))
    {
        m_chatTaskIdCurrent[key] = st.taskId;
        return st.taskId;
    }

    string latest;
    long long lastMs = 0;
    vector<JZAgentTaskRecord> recs;
    m_cliLink->loadBillingRows(recs);
    for (size_t i = 0; i < recs.size(); ++i)
    {
        const JZAgentTaskRecord &r = recs[i];
        if ((r.origin != "chat" && r.origin != "schedule") || !r.billing.isObject())
            continue;
        if (r.billing.get("channelId", "").asString() != channelId ||
            r.billing.get("botKey", "").asString() != userId)
            continue;
        if (latest.empty() || r.startMs >= lastMs)
        {
            latest = r.taskId;
            lastMs = r.startMs;
        }
    }
    if (!latest.empty())
        m_chatTaskIdCurrent[key] = latest;
    return latest;
}

// 重置 = 递增出新一代 ctxId: 旧代文件保持原名不动(可从任务记录回溯), 新派活用新代。
// 新代状态立刻落库, 并往 channel_epochs 追加一行。
string JZAgentHttpServer::chatResetContextEpoch(const string &channelId, const string &userId)
{
    if (channelId.empty() || userId.empty())
        return string();
    const string cur = chatContextIdFor(channelId, userId);
    string base;
    int epoch = 1;
    chatCtxParseEpoch(cur, base, epoch);
    const string next = base + "-e" + std::to_string(epoch + 1);
    m_chatCtxCurrent[channelId + "\x1f" + userId] = next;
    // 新上下文代 = 新任务链: 旧任务的 A2A history 里带着旧代那套提示词, 继续复用会在界面上
    // 看到旧 prompt 反复嵌套。空串是"已重置, 别再从任务记录恢复旧链"的哨兵。
    m_chatTaskIdCurrent[channelId + "\x1f" + userId] = string();
    // 派活游标也要跟上: 否则新上下文会把它之前的群消息(含 bot 自己的旧回复)再当背景带一遍。
    long long lastSeq = 0;
    if (m_chat)
    {
        vector<JZChatMessage> latest = m_chat->listMessages(channelId, -1, 0, 1);
        if (!latest.empty())
            lastSeq = latest[0].seq;
    }
    m_chatLastDispatchSeq[channelId + "\x1f" + userId] = lastSeq;

    JZChatChannelState ns;
    ns.channelId = channelId;
    ns.userId = userId;
    ns.currentEpoch = epoch + 1;
    ns.ctxId = next;
    ns.lastMsgSeq = lastSeq;
    if (m_chat)
    {
        m_chat->upsertChannelState(ns);
        JZChatEpoch e;
        e.channelId = channelId;
        e.userId = userId;
        e.epoch = epoch + 1;
        e.ctxId = next;
        e.reason = "manual";
        e.seqFrom = lastSeq;
        m_chat->appendEpoch(e);
    }
    jzInfo() << "群聊上下文重置: " << userId.c_str() << " -> " << next.c_str() << " (任务链已断开)";
    return next;
}

string JZAgentHttpServer::chatSpaceOfChannel(const string &channelId) const
{
    JZChatChannel c;
    if (!m_chat || !m_chat->findChannel(channelId, c))
        return string();
    return c.spaceId;
}

// 单聊会话里"我的对端"是谁(另一端 users.id)。不是单聊 / 我不是成员 → 空。
// 为什么不在库里存标题: 同一个 dm 行两端看到的是**不同**的人名(我是 A 就显示 B, 反过来显示 A),
// 存一个 name 必然有一端显示错。所以标题一律按"我是谁"现算。
string JZAgentHttpServer::chatDmPeerId(const string &channelId, const string &meId) const
{
    if (!m_chat || channelId.empty() || meId.empty())
        return string();
    vector<pair<string, string> > ms = m_chat->channelMembers(channelId);
    for (size_t i = 0; i < ms.size(); ++i)
        if (ms[i].second != meId)
            return ms[i].second;
    return string();
}

bool JZAgentHttpServer::chatCanSeeChannel(const JZChatSession &s, const string &channelId,
                                         string &spaceId) const
{
    spaceId.clear();
    if (!m_chat || !s.valid || channelId.empty())
        return false;
    JZChatChannel c;
    if (!m_chat->findChannel(channelId, c))
        return false;
    spaceId = c.spaceId;
    // 单聊: 只有会话两端的人能看。**管理员不越权** —— 私聊是两个人的事, 后台不该旁观
    // (群聊允许 admin 看是特性: 后台管理要看群里在聊什么; 私聊没有这个理由)。
    if (c.isDm())
        return m_chat->isChannelMember(channelId, s.userId);
    // 群聊: 必须有协作空间(老数据/建群失败留下的孤儿频道按不存在处理)
    if (spaceId.empty())
        return false;
    if (s.isAdmin())
        return true;
    return m_chat->isSpaceMember(spaceId, s.userId);
}

bool JZAgentHttpServer::chatCanSpeakChannel(const JZChatSession &s, const string &channelId,
                                            string &spaceId) const
{
    // 可见不等于可发言: admin 全局可见, 但没进群成员表就不能往群里发消息。
    // 普通用户在 chatCanSeeChannel 里已经查过成员, 这里统一再查一次, 让 admin 走同一条门槛。
    if (!chatCanSeeChannel(s, channelId, spaceId))
        return false;
    // 单聊没有协作空间: 可见本身就已经是"我是会话成员"(见 chatCanSeeChannel), 不用再查一遍。
    if (spaceId.empty())
        return true;
    return m_chat && m_chat->isSpaceMember(spaceId, s.userId);
}

void JZAgentHttpServer::chatBroadcast(const string &spaceId, const string &event,
                                     const Json::Value &v)
{
    if (m_pageStreams.empty() || spaceId.empty())
        return;
    auto it = m_spaceUsers.find(spaceId);
    if (it == m_spaceUsers.end())
    {
        chatLoadMembers(spaceId);
        it = m_spaceUsers.find(spaceId);
    }
    const string chunk = sseChunk(makeSseFrame(event, jsonLine(v)));
    const vector<PageStream> streams = m_pageStreams;
    for (const PageStream &ps : streams)
    {
        if (ps.role == "admin" || ps.role == "superadmin")
        {
            ps.client->write(chunk.data(), (int)chunk.size(), false);
            continue;
        }
        if (it != m_spaceUsers.end() &&
            std::find(it->second.begin(), it->second.end(), ps.userId) != it->second.end())
        {
            ps.client->write(chunk.data(), (int)chunk.size(), false);
        }
    }
}

// 按**会话**广播 —— IM 之后群聊/单聊都走这一条(不要再直接调 chatBroadcast(spaceId, ...):
// 单聊没有 space, 传空串会在上面第一行就被丢掉, 消息发出去对方收不到)。
//   dm  : 只发 channel_members 里的人, **admin 不旁观**(与 chatCanSeeChannel 同一口径);
//   group: 仍然按 space_members 路由 + admin 全收(群聊是公共场合, 保持原语义不变)。
void JZAgentHttpServer::chatBroadcastChannel(const string &channelId, const string &event,
                                             const Json::Value &v)
{
    if (m_pageStreams.empty() || channelId.empty() || !m_chat)
        return;
    JZChatChannel c;
    if (!m_chat->findChannel(channelId, c))
        return;                       // 会话不存在(已解散): 没有收件人
    if (!c.isDm())
    {
        chatBroadcast(c.spaceId, event, v);
        return;
    }
    vector<pair<string, string> > ms = m_chat->channelMembers(channelId);
    if (ms.empty())
        return;
    const string chunk = sseChunk(makeSseFrame(event, jsonLine(v)));
    const vector<PageStream> streams = m_pageStreams;
    for (const PageStream &ps : streams)
    {
        bool mine = false;
        for (size_t i = 0; i < ms.size() && !mine; ++i)
            mine = (ms[i].second == ps.userId);
        if (mine)
            ps.client->write(chunk.data(), (int)chunk.size(), false);
    }
}

void JZAgentHttpServer::chatTyping(const string &spaceId, const string &channelId,
                                  const string &botKey, const string &botName, bool on)
{
    Json::Value v(Json::objectValue);
    v["channelId"] = channelId;
    v["userId"] = botKey;     // = bot 的 users.id
    v["botName"] = botName;
    v["on"] = on;
    // 按会话路由: 单聊的 typing 只有两端能看到(spaceId 那一路对 dm 是空的)。
    // spaceId 参数留着是为了不动十几处调用点, 路由已经不看它了(见 chatBroadcastChannel)。
    (void)spaceId;
    chatBroadcastChannel(channelId, "chat_typing", v);
}

// 一个会话的侧栏条目 —— 群聊/单聊同一个形状(前端侧栏只有一种行)。
// 未读数按"我的读游标"算(自己发的不算), @我 的单独给一个数: 前端据此出红点/红字。
// 单聊额外带 peer: channels.name 对 dm 是空的(同一行两端看到的人不同), 标题必须现算。
Json::Value JZAgentHttpServer::chatConversationJson(const JZChatChannel &c,
                                                    const string &meId) const
{
    Json::Value cj = channelJson(c);
    long long lastSeq = 0, lastAt = 0;
    m_chat->lastMessageOf(c.id, lastSeq, lastAt);
    const long long readSeq = m_chat->channelReadSeq(c.id, meId);
    int unread = 0, mentions = 0;
    m_chat->unreadOf(c.id, readSeq, meId, unread, mentions);
    const long long sortAt = lastAt > 0 ? lastAt : c.createdAt;
    cj["messageCount"] = m_chat->messageCount(c.id);
    cj["lastSeq"] = (Json::Int64)lastSeq;
    cj["lastAt"] = (Json::Int64)sortAt;
    cj["readSeq"] = (Json::Int64)readSeq;
    cj["unread"] = unread;
    cj["unreadMentions"] = mentions;
    // 最后一条摘要(侧栏那行 "张三: 你好"); 没有消息就不给这两个字段
    string lastSender, lastText;
    if (m_chat->lastMessagePreview(c.id, lastSender, lastText))
    {
        cj["lastSender"] = lastSender;
        cj["lastText"] = lastText.size() > 60 ? str_utf8_truncate(lastText, 60) : lastText;
    }
    if (c.isDm())
    {
        // 单聊: 标题 = 对端名字(存库那个 name 是空的, 别拿它显示); 顺带把对端在线态给前端。
        // 对端可能是 bot(联系人里的 bot 点开就能聊): 那时"在线/忙"按 cli 连着算,
        // 并且要告诉前端它是 bot(显示 BOT 标记、不显示"在线"绿点)。
        const string peerId = chatDmPeerId(c.id, meId);
        JZChatUser u;
        const bool peerKnown = m_chat && !peerId.empty() && m_chat->findUser(peerId, u);
        const string peerName = peerKnown
                                    ? u.name
                                    : (peerId.empty() ? string("(已注销用户)") : peerId);
        const bool peerIsBot = peerKnown && u.role == "bot";
        cj["name"] = peerName;
        Json::Value peer(Json::objectValue);
        peer["userId"] = peerId;
        peer["name"] = peerName;
        peer["isBot"] = peerIsBot;
        if (peerIsBot)
        {
            Json::Value bot;
            string aid, bid;
            peer["online"] = findBot(peerId, bot, aid, bid) && m_cliLink &&
                             m_cliLink->connOf(aid) > 0;
        }
        else
            peer["online"] = !peerId.empty() && (onlineUserIds().count(peerId) > 0);
        cj["peer"] = peer;
    }
    return cj;
}

void JZAgentHttpServer::onApiChannels(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }

    if (req.methodString() == "GET")
    {
        // 侧栏顺序 = 最后一条消息倒序(活跃的会话浮上来); 没有消息的按创建时间往后排。
        vector<pair<long long, Json::Value> > flat;
        Json::Value out(Json::arrayValue);
        vector<JZChatSpace> spaces = s.isAdmin() ? m_chat->listSpaces() : m_chat->spacesOfUser(s.userId);
        set<string> seen;      // 同一个会话只出一条(单聊不走 spaces 那一路, 这里只是兜底去重)
        for (auto &sp : spaces)
        {
            Json::Value o = spaceJson(sp);
            Json::Value chs(Json::arrayValue);
            vector<JZChatChannel> cs = m_chat->listChannels(sp.id);
            vector<pair<long long, Json::Value> > items;
            for (auto &c : cs)
            {
                if (c.isDm())
                    continue;      // 单聊不属于空间: 一律从下面那一路出, 免得出现在空间分组里
                Json::Value cj = chatConversationJson(c, s.userId);
                items.push_back(make_pair(cj["lastAt"].asInt64(), cj));
                if (seen.insert(c.id).second)
                    flat.push_back(make_pair(cj["lastAt"].asInt64(), cj));
            }
            std::stable_sort(items.begin(), items.end(),
                             [](const pair<long long, Json::Value> &a,
                                const pair<long long, Json::Value> &b) { return a.first > b.first; });
            for (auto &it : items)
                chs.append(it.second);
            o["channels"] = chs;
            out.append(o);
        }
        // 单聊: 我参与的 dm 会话。channelIdsOfUser 同时含群与单聊, 群里那些上面已经出过了
        // (seen 里), 这里只挑 dm —— 不能再按 space 分组, 单聊没有空间。
        vector<string> mine = m_chat->channelIdsOfUser(s.userId);
        for (size_t i = 0; i < mine.size(); ++i)
        {
            if (seen.count(mine[i]))
                continue;
            JZChatChannel c;
            if (!m_chat->findChannel(mine[i], c) || !c.isDm())
                continue;
            Json::Value cj = chatConversationJson(c, s.userId);
            flat.push_back(make_pair(cj["lastAt"].asInt64(), cj));
        }
        std::stable_sort(flat.begin(), flat.end(),
                         [](const pair<long long, Json::Value> &a,
                            const pair<long long, Json::Value> &b) { return a.first > b.first; });
        Json::Value convs(Json::arrayValue);
        for (auto &it : flat)
            convs.append(it.second);

        Json::Value j(Json::objectValue);
        // spaces 保留给管理台(它按"空间 / 群"两级选群建定时任务);
        // 群聊页用 conversations: 群与单聊混排的一层列表, 不再有空间概念。
        j["spaces"] = out;
        j["conversations"] = convs;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;
    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string name = str_trimmed(body.get("name", "").asString());
    if (name.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少群名"));
        return;
    }
    // 群简介: 可选, 会常驻该群 bot 的派活提示词(群是干什么的、有什么约定), 限长避免把提示词撑爆
    string description = str_utf8_truncate(str_trimmed(body.get("description", "").asString()), kMaxChannelDescLen);
    // 按群建: 不传 spaceId = 新建群自动带一个专属空间(界面不暴露空间概念),
    // 建群人自动成为成员, 之后"拉人进群"就是往这个专属空间加成员。
    string sid = body.get("spaceId", "").asString();
    if (sid.empty())
    {
        if (!s.isAdmin())
        {
            respondJson(client, req, 403, Json::Value("只有管理员能创建新群聊"));
            return;
        }
        sid = m_chat->createSpace(name, s.userId);
        if (sid.empty())
        {
            respondJson(client, req, 500, Json::Value("创建群聊失败(群空间)"));
            return;
        }
        m_chat->addMember(sid, "user", s.userId);
        chatInvalidateMembers(sid);
    }
    else
    {
        JZChatSpace sp;
        if (!m_chat->findSpace(sid, sp))
        {
            respondJson(client, req, 404, Json::Value("群聊不存在"));
            return;
        }
        if (!s.isAdmin() && !m_chat->isSpaceMember(sid, s.userId))
        {
            respondJson(client, req, 403, Json::Value("不在该群聊"));
            return;
        }
    }
    const string cid = m_chat->createChannel(sid, name, "topic", description);
    Json::Value j(Json::objectValue);
    j["ok"] = !cid.empty();
    j["id"] = cid;
    chatBroadcast(sid, "channel", Json::Value(Json::objectValue));
    respondJson(client, req, cid.empty() ? 500 : 200, j);
}

// POST /api/channels/read —— 把"我的未读游标"推到 seq(打开群 / 滚到底 / 窗口重新聚焦时调)。
// 只往前走(store 里用 CASE 保证), 这里再把 seq 夹到该群当前最大 seq: 前端传大/传错都越不过真消息。
void JZAgentHttpServer::onApiChannelsRead(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid || !requirePost(client, req))
        return;
    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    string sid;
    if (!chatCanSeeChannel(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("无权查看该群聊"));
        return;
    }
    long long seq = body.get("seq", 0).asInt64();
    long long lastSeq = 0, lastAt = 0;
    m_chat->lastMessageOf(cid, lastSeq, lastAt);
    if (seq > lastSeq)
        seq = lastSeq;
    if (seq < 0)
        seq = 0;
    m_chat->setChannelReadSeq(cid, s.userId, seq);
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["readSeq"] = (Json::Int64)seq;
    respondJson(client, req, 200, j);
}

// POST /api/channels/update —— 后台「群设置」: 改群名 / 群简介
// 只管理员能改(入口在管理台)。群名/群简介**不进 system prompt**(会变, 进了就会让正在
// 进行的会话因"上下文指纹不一致"失败): bot 需要时用 group_info 现查, 所以改完立即生效,
// 不用重启 bot、也不用重置上下文; 群里已有的历史消息不动。
void JZAgentHttpServer::onApiChannelUpdate(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }
    if (!s.isAdmin())
    {
        respondJson(client, req, 403, Json::Value("只有管理员能修改群设置"));
        return;
    }
    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string cid = str_trimmed(body.get("channelId", "").asString());
    const string name = str_trimmed(body.get("name", "").asString());
    if (cid.empty() || name.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 channelId 或群名"));
        return;
    }
    JZChatChannel c;
    if (!m_chat->findChannel(cid, c))
    {
        respondJson(client, req, 404, Json::Value("群聊不存在"));
        return;
    }
    const string desc = str_utf8_truncate(str_trimmed(body.get("description", "").asString()),
                                         kMaxChannelDescLen);
    if (!m_chat->updateChannel(cid, name, desc))
    {
        respondJson(client, req, 500, Json::Value("保存失败"));
        return;
    }
    // 通知该群在线页面: 侧栏群名/副标题要跟着变
    chatBroadcast(c.spaceId, "channel", Json::Value(Json::objectValue));

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    respondJson(client, req, 200, j);
}

// POST /api/channels/delete —— 后台「解散群聊」: 删群 + 消息表 + 未读/上下文/定时任务。
//   只管理员; 群里有 bot 正在跑就拒绝(让它先停下), 免得回复发到一个已经不存在的群。
void JZAgentHttpServer::onApiChannelDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;
    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string cid = str_trimmed(body.get("channelId", "").asString());
    if (cid.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 channelId"));
        return;
    }
    JZChatChannel chan;
    if (!m_chat->findChannel(cid, chan))
    {
        respondJson(client, req, 404, Json::Value("群聊不存在"));
        return;
    }
    // 有在跑的轮次: 拒绝(前端提示先停止执行), 不偷偷把回复丢掉
    string busyBot;
    for (const auto &kv : m_chatRuns)
    {
        if (kv.second.channelId == cid)
        {
            busyBot = kv.second.botName;
            break;
        }
    }
    if (!busyBot.empty())
    {
        respondJson(client, req, 409,
                    Json::Value("群里还有正在执行的任务（" + busyBot + "），先停止执行再解散"));
        return;
    }
    if (!m_chat->deleteChannel(cid))
    {
        respondJson(client, req, 500, Json::Value("解散失败"));
        return;
    }
    chatForgetChannel(cid, chan.spaceId);

    // 通知该群在线页面: 侧栏里把这个群去掉; 正在看这个群的人由前端自己退回空态
    Json::Value ev(Json::objectValue);
    ev["channelId"] = cid;
    chatBroadcast(chan.spaceId, "chat_deleted", ev);

    jzInfo().noquote().nospace() << "群聊已解散: " << cid << " (" << chan.name << ")";
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["channelId"] = cid;
    respondJson(client, req, 200, j);
}

// 群没了以后, 进程内那些"按 channelId 分键"的缓存要一起清: 上下文代 / 派活游标 /
// 任务链 / bot 健康态。不清的话之后重建同名群或巡检会拿着已删群的旧值乱跑。
void JZAgentHttpServer::chatForgetChannel(const string &channelId, const string &spaceId)
{
    const string prefix = channelId + "\x1f";
    auto drop = [&prefix](auto &m)
    {
        for (auto it = m.begin(); it != m.end();)
        {
            if (it->first.compare(0, prefix.size(), prefix) == 0)
                it = m.erase(it);
            else
                ++it;
        }
    };
    drop(m_chatCtxCurrent);
    drop(m_chatLastDispatchSeq);
    drop(m_chatTaskIdCurrent);
    drop(m_chatBotHealth);
    // 成员缓存按 space 失效(下次读接口重算); 群的成员关系随群一起消失, 不用逐条摘
    chatInvalidateMembers(spaceId);
}

// ---------------------------------------------------------------------------
// 单聊文件的过期清理
//   dm 的空间目录和群聊是同一套(<dataDir>/spaces/<channelId>), 但两者的留存语义不同:
//   群空间是"群资产"(bot 的产物要长期可下载), dm 里传的是**两个人之间的临时文件** ——
//   而且 dm 会话只增不减(任意两人一聊就建一个), 不清理的话 spaces/ 下会堆到无限大。
//   所以: dm 目录在最后一次改动超过 chatDmFileTtlDays 天后整目录删掉。
//   判定依据用**文件 mtime**(磁盘事实), 不用会话 created_at: 半年前开的单聊今天还在传文件,
//   按会话时间算会把还在用的文件删掉。
//   群聊目录不动(哪怕会话已删 —— 那是群资产, 删了没法追回; 孤儿目录只记一条日志)。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::reapDmFiles()
{
    if (!m_chat || !m_cliLink)
        return;
    const int ttlDays = m_config.http.chatDmFileTtlDays;
    if (ttlDays <= 0)
        return;                          // <=0 = 永不清理(关掉这个功能)
    const int64_t nowMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    const int64_t ttlMs = (int64_t)ttlDays * 24 * 3600 * 1000;
    vector<JZChatChannel> dms = m_chat->listDmChannels();
    for (size_t i = 0; i < dms.size(); ++i)
    {
        const string root = chatSpaceRoot(dms[i].id);
        if (root.empty() || !JZFileInfo(root).exists() || !JZFileInfo(root).isDir())
            continue;
        // 整棵子树里最新的 mtime: 还有人在传/改文件就整个目录留着
        int64_t newest = 0;
        vector<string> stack;
        stack.push_back(root);
        while (!stack.empty())
        {
            const string dir = stack.back();
            stack.pop_back();
            vector<JZFileInfo> es = JZDir(dir).entryInfoList(
                JZDir::Files | JZDir::Dirs | JZDir::NoDotAndDotDot);
            for (size_t k = 0; k < es.size(); ++k)
            {
                if (es[k].isDir())
                    stack.push_back(es[k].filePath());
                else if (es[k].lastModified() > newest)
                    newest = es[k].lastModified();
            }
        }
        if (newest <= 0 || nowMs - newest < ttlMs)
            continue;                    // 空目录/新文件: 再等等
        // JZDir::removeRecursively 删的是**自己路径下**的整棵树
        if (JZDir(root).removeRecursively())
            jzInfo().noquote().nospace() << "单聊过期文件已清理: " << dms[i].id
                                         << " (最后改动 " << (int)((nowMs - newest) / 86400000) << " 天前)";
        else
            jzWarning().noquote() << "单聊过期文件清理失败: " << dms[i].id;
    }
}

// ---------------------------------------------------------------------------
// 控制台任务文件的过期清理
//   与 reapDmFiles 同一套语义, 只是根目录不同: <dataDir>/spaces/task/ 下面每个
//   <taskId> 一个目录。判定同样用**文件 mtime**(磁盘事实): 任务里还在上传/合成就留着。
//   为什么任务目录也要过期: 任务只增不减, 不清的话 spaces/task/ 会无限膨胀; 而控制台
//   的文件是"这一轮的临时料"(语音 wav、截图、录屏), 一周没人点开就等于用完。
//   群空间不动(群资产); public 也不动(它是中转区, 由使用方自己清)。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::reapTaskFiles()
{
    if (!m_cliLink)
        return;
    const int ttlDays = m_config.http.chatTaskFileTtlDays;
    if (ttlDays <= 0)
        return;                          // <=0 = 永不清理(关掉这个功能)

    const string base = m_cliLink->spaceRootDir() + "/" + kChatTaskSpacePrefix;
    JZDir baseDir(base);
    if (!baseDir.exists())
        return;

    const int64_t nowMs = (int64_t)JZDateTime::currentMSecsSinceEpoch();
    const int64_t ttlMs = (int64_t)ttlDays * 24 * 3600 * 1000;
    vector<JZFileInfo> entries = baseDir.entryInfoList(JZDir::Dirs | JZDir::NoDotAndDotDot);
    for (size_t i = 0; i < entries.size(); ++i)
    {
        const string root = entries[i].filePath();
        // 整棵子树里最新的 mtime: 还有人在传/改文件就整个目录留着
        int64_t newest = 0;
        vector<string> stack;
        stack.push_back(root);
        while (!stack.empty())
        {
            const string dir = stack.back();
            stack.pop_back();
            vector<JZFileInfo> es = JZDir(dir).entryInfoList(
                JZDir::Files | JZDir::Dirs | JZDir::NoDotAndDotDot);
            for (size_t k = 0; k < es.size(); ++k)
            {
                if (es[k].isDir())
                    stack.push_back(es[k].filePath());
                else if (es[k].lastModified() > newest)
                    newest = es[k].lastModified();
            }
        }
        if (newest <= 0 || nowMs - newest < ttlMs)
            continue;                    // 空目录/新文件: 再等等
        if (JZDir(root).removeRecursively())
            jzInfo().noquote().nospace() << "任务过期文件已清理: " << entries[i].fileName()
                                         << " (最后改动 " << (int)((nowMs - newest) / 86400000)
                                         << " 天前)";
        else
            jzWarning().noquote() << "任务过期文件清理失败: " << entries[i].fileName();
    }
}

void JZAgentHttpServer::onApiMessages(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }

    if (req.methodString() == "GET")
    {
        const string cid = req.queryParam("channelId");
        string sid;
        if (!chatCanSeeChannel(s, cid, sid))
        {
            respondJson(client, req, 403, Json::Value("无权查看该群聊"));
            return;
        }
        const long long after = req.queryParam("after").empty() ? -1
                              : atoll(req.queryParam("after").c_str());
        const long long before = req.queryParam("before").empty() ? 0
                               : atoll(req.queryParam("before").c_str());
        int limit = atoi(req.queryParam("limit").c_str());
        if (limit <= 0)
            limit = 50;
        vector<JZChatMessage> ms = m_chat->listMessages(cid, after, before, limit);
        Json::Value arr(Json::arrayValue);
        for (auto &m : ms)
        {
            string aid;
            if (m.senderKind == "bot")
            {
                JZChatBot b;
                if (m_chat->findBot(m.senderId, b))
                    aid = b.agentId;
            }
            arr.append(messageJson(m, aid));
        }
        Json::Value j(Json::objectValue);
        j["messages"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string cid = body.get("channelId", "").asString();
    const string text = body.get("text", "").asString();
    string sid;
    if (!chatCanSpeakChannel(s, cid, sid))
    {
        respondJson(client, req, 403, Json::Value("你不在该群聊成员中，不能发言"));
        return;
    }
    // 图片附件: [dataUrl,...] —— 上限与 cli 的 extractImages 对齐(8 张 / 单张 8M 字符)
    Json::Value images = body["images"];
    if (!images.isArray())
        images = Json::Value(Json::arrayValue);
    if (images.size() > 8)
    {
        respondJson(client, req, 400, Json::Value("最多 8 张图片"));
        return;
    }
    for (Json::ArrayIndex i = 0; i < images.size(); ++i)
    {
        const string d = images[i].isString() ? images[i].asString() : string();
        if (d.size() > 8 * 1024 * 1024)
        {
            respondJson(client, req, 400, Json::Value("单张图片超过 8MB，压缩后再试"));
            return;
        }
    }
    // 音视频附件: [{kind:'audio'|'video', path, name, size, mime, dur}]
    //   二进制**不在这里传** —— 前端先把文件上传到群空间(/api/space/files/upload),
    //   拿到相对路径(如 "default/voice-1734.m4a")再随消息发过来。理由:
    //     · 音视频动辄几十 MB, base64 进 JSON 会撞控制面 10MB 单包上限;
    //     · 只存路径, chat.db 不会被几十 MB 的 blob 撑爆, 播放走 /space 直接流式下载。
    //   校验: kind 必须 image/audio/video, path 必须是**本群空间内已存在的普通文件**
    //   (不让前端填任意路径, 否则等于给聊天记录塞了个任意文件引用)。
    Json::Value attachmentsIn = body["attachments"];
    Json::Value attachments(Json::arrayValue);
    if (attachmentsIn.isArray())
    {
        if (attachmentsIn.size() > kChatMaxAttachments)
        {
            respondJson(client, req, 400,
                        Json::Value("最多 " + to_string(kChatMaxAttachments) + " 个附件"));
            return;
        }
        for (Json::ArrayIndex i = 0; i < attachmentsIn.size(); ++i)
        {
            if (!attachmentsIn[i].isObject())
                continue;
            const Json::Value &a = attachmentsIn[i];
            const string kind = str_toLower(a.get("kind", "").asString());
            const string rel = a.get("path", "").asString();
            // image 也走这条路径: bot/server 产出的图(截图/图表)本来就在群空间里,
            // 只有 data URL 那条(images)才是"喂给模型看图"用的, 两者不是一回事。
            // 同一个字段收三种, 前端统一按 kind 渲染成 <img>/<audio>/<video>。
            if (kind != "audio" && kind != "video" && kind != "image")
            {
                respondJson(client, req, 400, Json::Value("附件 kind 只能是 image / audio / video"));
                return;
            }
            const string abs = chatSpaceAbs(cid, rel);
            if (abs.empty())
            {
                respondJson(client, req, 400, Json::Value("附件路径非法(只能是本群空间内的相对路径): " + rel));
                return;
            }
            JZFileInfo fi(abs);
            if (!fi.exists() || !fi.isFile())
            {
                respondJson(client, req, 400, Json::Value("附件不存在，请先上传: " + rel));
                return;
            }
            Json::Value o(Json::objectValue);
            o["kind"] = kind;
            o["path"] = rel;
            // name 只用于显示(文件名本来就来自上传时校验过的 validEntryName, 这里兜个底)
            string nm = a.get("name", "").asString();
            if (nm.empty())
                nm = rel.substr(rel.find_last_of('/') == string::npos ? 0 : rel.find_last_of('/') + 1);
            o["name"] = nm;
            o["size"] = (Json::Int64)fi.size();        // 真实大小以磁盘为准, 不信前端填的
            string mime = a.get("mime", "").asString();
            if (mime.empty())
                mime = (kind == "audio") ? "audio/mpeg"
                       : (kind == "video" ? "video/mp4" : "image/png");
            o["mime"] = mime;
            // dur(秒)是可选信息: 前端播放器能读到时填上来, 没有就 0(界面显示 "—")
            double dur = a.get("dur", 0.0).asDouble();
            if (dur < 0 || dur > 24 * 3600)
                dur = 0;
            o["dur"] = dur;
            attachments.append(o);
        }
    }
    if (str_trimmed(text).empty() && images.empty() && attachments.empty())
    {
        respondJson(client, req, 400, Json::Value("消息不能为空（可以只发图片/音频/视频）"));
        return;
    }

    // mentions: [{kind:'user'|'bot', id, name}] —— 前端 @ 选人时生成, 服务端不重新解析文本
    Json::Value mentions = body["mentions"];
    if (!mentions.isArray())
        mentions = Json::Value(Json::arrayValue);

    JZChatMessage msg;
    msg.channelId = cid;
    msg.senderKind = "user";
    msg.senderId = s.userId;
    msg.senderName = s.name;
    msg.text = text;
    msg.mentionsJson = jsonLine(mentions);
    msg.imagesJson = images.empty() ? string() : jsonLine(images);
    msg.attachmentsJson = attachments.empty() ? string() : jsonLine(attachments);
    string error;
    if (!m_chat->addMessage(msg, error))
    {
        respondJson(client, req, 500, Json::Value(error));
        return;
    }

    Json::Value mj = messageJson(msg);
    Json::Value out(Json::objectValue);
    out["ok"] = true;
    out["message"] = mj;
    respondJson(client, req, 200, out);
    chatBroadcastChannel(cid, "chat", mj);

    // 派活:
    //   群聊(sid 非空) → 按 mentions 里的 bot 派(群里必须 @ 它才知道叫谁);
    //   单聊(sid 空)   → 对端是 bot 就把每句话派给它(不用 @: 单聊里只有两个人,
    //                    没有"叫谁"的歧义 —— 这就是"联系人里的 bot 点开就能聊")。
    if (!sid.empty())
    {
        chatDispatchMentions(msg, mentions, s, cid, sid, chatPublicBase(req));
    }
    else if (m_chat)
    {
        const string peerId = chatDmPeerId(cid, s.userId);
        JZChatUser peer;
        if (!peerId.empty() && m_chat->findUser(peerId, peer) && peer.role == "bot")
        {
            Json::Value dmMentions(Json::arrayValue);
            Json::Value mb(Json::objectValue);
            mb["kind"] = "bot";
            mb["id"] = peerId;
            mb["name"] = peer.name;
            dmMentions.append(mb);
            chatDispatchMentions(msg, dmMentions, s, cid, sid, chatPublicBase(req));
        }
    }
}

void JZAgentHttpServer::onApiMessageDelete(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid || !requirePost(client, req))
        return;

    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string id = body.get("id", "").asString();
    const string cid = body.get("channelId", "").asString();
    JZChatMessage m;
    bool found = false;
    if (!id.empty() && !cid.empty())
    {
        // channelId 已经给了: 找到还得确认我能看到这个会话(否则猜 id + channelId 就能删别人的)
        found = m_chat->findMessage(cid, id, m);
    }
    else if (!id.empty())
    {
        // 老页面只传 id: 逐会话找。以前是"逐空间逐群", IM 之后单聊会话不在空间里 ——
        // 所以改成按"我参与的会话"找(群 + 单聊), 顺带天然带了权限(我只能删我看得到的)。
        vector<string> mine = m_chat->channelIdsOfUser(s.userId);
        for (size_t i = 0; i < mine.size() && !found; ++i)
            found = m_chat->findMessage(mine[i], id, m);
    }
    if (!found)
    {
        respondJson(client, req, 404, Json::Value("消息不存在"));
        return;
    }
    // 权限: 删消息先得看得到这个会话(单聊里只有两端能看到, 管理员也不越权 —— 见 chatCanSeeChannel)。
    string spaceId;
    if (!chatCanSeeChannel(s, m.channelId, spaceId))
    {
        respondJson(client, req, 403, Json::Value("无权查看该会话"));
        return;
    }
    // 自己发的才能删。**管理员也不例外**: 群聊里管理员删别人的话是后台管理是特性,
    // 但单聊里"我删掉对方说的话"等于篡改别人的私聊记录, 没有这个道理。
    // 所以这里统一成"只能删自己的"(原先那版 admin 可删任何人的, 在 dm 上会是事故)。
    if (m.senderId != s.userId)
    {
        respondJson(client, req, 403, Json::Value("只能删除自己的消息"));
        return;
    }
    m_chat->deleteMessage(m.channelId, id);
    Json::Value v(Json::objectValue);
    v["id"] = id;
    v["channelId"] = m.channelId;
    chatBroadcastChannel(m.channelId, "chat_delete", v);
    respondJson(client, req, 200, Json::Value(""));
}

// ---------------------------------------------------------------------------
// 群聊 bot 状态(成员列表里那个 tag): 在线 / 忙 / 失败
//   在线 = cli 连着(connOf>0)
//   忙   = 它正经手的任何群聊 run(不限本群: 给别的群干活时, 这里也没空接活)
//   失败 = 该空间任一频道此 bot 处于"需干预"(失败是 channel×bot 维度)
// 成员列表接口(快照)和 chat_bot_state(推送)共用这一份, 保证两边口径一致。
// ---------------------------------------------------------------------------
Json::Value JZAgentHttpServer::chatBotStateOf(const string &spaceId, const string &botKey)
{
    Json::Value o(Json::objectValue);
    o["kind"] = "bot";
    o["userId"] = botKey;      // bot 的 users.id, 与消息里的 userId 同一个值

    Json::Value bot;
    string aid, bid;
    if (!findBot(botKey, bot, aid, bid))
    {
        // bot 缓存里没有(没连过 / cli 配置删了): 只能报"离线且未知"
        o["name"] = botKey;
        o["online"] = false;
        o["busy"] = false;
        return o;
    }

    o["name"] = bot.get("name", bid).asString();
    o["description"] = bot.get("description", "").asString();
    o["agentId"] = aid;
    o["botId"] = bid;
    o["online"] = m_cliLink->connOf(aid) > 0;

    vector<JZChatChannel> chans = m_chat->listChannels(spaceId);

    bool busy = false;
    string busyTask, busyChannel;
    for (auto &rk : m_chatRuns)
    {
        if (rk.second.botKey != botKey)
            continue;
        busy = true;
        if (busyTask.empty())
        {
            busyTask = rk.first;
            busyChannel = rk.second.channelId;
        }
    }
    // 本群的任务优先(前端右键「停止执行」只作用于当前群)
    for (auto &rk : m_chatRuns)
    {
        if (rk.second.botKey != botKey)
            continue;
        bool here = false;
        for (size_t i = 0; i < chans.size(); ++i)
        {
            if (chans[i].id == rk.second.channelId)
            {
                here = true;
                break;
            }
        }
        if (here)
        {
            busyTask = rk.first;
            busyChannel = rk.second.channelId;
            break;
        }
    }
    o["busy"] = busy;
    if (busy)
    {
        o["runningTaskId"] = busyTask;       // 供"停止执行"确认框显示 / 排查哪个任务在跑
        o["runningChannelId"] = busyChannel;
    }
    for (auto &c : chans)
    {
        auto hit = m_chatBotHealth.find(c.id + "\x1f" + botKey);
        if (hit != m_chatBotHealth.end() && hit->second.failed)
        {
            o["failed"] = true;
            o["failReason"] = hit->second.reason;
            o["failTaskId"] = hit->second.taskId;
            break;
        }
    }
    return o;
}

void JZAgentHttpServer::chatPushBotStates(const string &spaceId)
{
    if (!m_chat || spaceId.empty())
        return;
    if (m_pageStreams.empty())
        return;          // 没人开着网页就不必查库/拼 JSON
    Json::Value bots(Json::arrayValue);
    vector<pair<string, string> > ms = m_chat->spaceMembers(spaceId);
    for (auto &kv : ms)
        if (kv.first == "bot")
            bots.append(chatBotStateOf(spaceId, kv.second));

    Json::Value v(Json::objectValue);
    v["spaceId"] = spaceId;
    v["bots"] = bots;
    chatBroadcast(spaceId, "chat_bot_state", v);

    // 一次派活/收尾只一行, 排查"成员列表没变忙"时先看这里有没有真的推出去
    string busyList;
    for (Json::ArrayIndex i = 0; i < bots.size(); ++i)
        if (bots[i].get("busy", false).asBool())
            busyList += (busyList.empty() ? "" : ",") + bots[i].get("name", "").asString();
    jzInfo().noquote().nospace() << "bot 状态推送: space=" << spaceId.c_str()
                                 << " bots=" << (int)bots.size()
                                 << " busy=[" << busyList.c_str() << "]";
}

// ---------------------------------------------------------------------------
// 人的在线状态(成员列表里那个绿点)
//   在场信号只有一个, 但足够可靠: 有没有 /api/events 常连。聊天页、控制台、手机页都会开;
//   管理台(/manage)不开常连 —— 只开后台的人不算"在群聊里在线"。
//   ⚠ 不能拿 sessions 表当在线: 单会话 token 不过期, 关掉浏览器后 token 仍在。
//   同一个人可能开多条流(多标签页/群聊+控制台), 全部关掉才算离线。
// ---------------------------------------------------------------------------
// 关连后的宽限期: 同一标签页"群聊 → 控制台"/刷新页面是旧连先断、新连后建,
// 中间有几百毫秒空档; 这段时间内仍算在线, 避免群里看到一次假离线。
static const int64_t kPresenceGraceMs = 3000;

std::set<std::string> JZAgentHttpServer::onlineUserIds() const
{
    std::set<std::string> ids;
    for (size_t i = 0; i < m_pageStreams.size(); ++i)
        if (!m_pageStreams[i].userId.empty())
            ids.insert(m_pageStreams[i].userId);
    // 宽限期内的"刚断连"也算在线(等新连补上); 超时后由 flushUserOfflineStates() 确认离线
    const int64_t now = (int64_t)JZPlatform::getTickCountMs();
    for (std::map<std::string, int64_t>::const_iterator it = m_userGoneMs.begin();
         it != m_userGoneMs.end(); ++it)
        if (now - it->second < kPresenceGraceMs)
            ids.insert(it->first);
    return ids;
}

void JZAgentHttpServer::chatPushUserStates(const std::string &spaceId)
{
    if (!m_chat || spaceId.empty())
        return;
    if (m_pageStreams.empty())
        return;          // 没人开着网页, 推了也没人收

    const std::set<std::string> online = onlineUserIds();
    Json::Value users(Json::arrayValue);
    vector<pair<string, string> > ms = m_chat->spaceMembers(spaceId);
    for (auto &kv : ms)
    {
        if (kv.first != "user")
            continue;
        Json::Value o(Json::objectValue);
        o["userId"] = kv.second;
        o["online"] = online.count(kv.second) > 0;
        users.append(o);
    }
    Json::Value v(Json::objectValue);
    v["spaceId"] = spaceId;
    v["users"] = users;
    chatBroadcast(spaceId, "chat_user_state", v);
}

void JZAgentHttpServer::chatPushUserStateToSpaces(const std::string &userId)
{
    if (!m_chat || userId.empty())
        return;
    // 一个人可能在多个群(多个空间)里, 每个群都要刷 (chatBroadcast 按空间成员路由)。
    vector<JZChatSpace> sps = m_chat->spacesOfUser(userId);
    for (size_t i = 0; i < sps.size(); ++i)
        chatPushUserStates(sps[i].id);
    // 单聊: 对端那个在线圆点也要跟着变 —— 但没有 space 可推, 所以按会话推一份只含两端的表。
    // 与群聊那份口径一致(同一个 onlineUserIds), 只是成员来源换成 channel_members。
    // 前端 chat.js 的 chat_user_state 处理同时认 channelId 和 spaceId: 群聊带 spaceId,
    // 单聊带 channelId, 两边拿到都整体替换成员在线表。
    vector<string> mine = m_chat->channelIdsOfUser(userId);
    const std::set<std::string> online = onlineUserIds();
    for (size_t i = 0; i < mine.size(); ++i)
    {
        JZChatChannel c;
        if (!m_chat->findChannel(mine[i], c) || !c.isDm())
            continue;
        Json::Value users(Json::arrayValue);
        vector<pair<string, string> > ms = m_chat->channelMembers(c.id);
        for (size_t k = 0; k < ms.size(); ++k)
        {
            Json::Value o(Json::objectValue);
            o["userId"] = ms[k].second;
            o["online"] = online.count(ms[k].second) > 0;
            users.append(o);
        }
        Json::Value v(Json::objectValue);
        v["channelId"] = c.id;
        v["users"] = users;
        chatBroadcastChannel(c.id, "chat_user_state", v);
    }
}

// 5s 巡检调用: 宽限期到了还没重新连上的, 才真正判离线并推给各空间。
void JZAgentHttpServer::flushUserOfflineStates()
{
    if (m_userGoneMs.empty())
        return;
    const int64_t now = (int64_t)JZPlatform::getTickCountMs();
    vector<string> offline;
    for (std::map<std::string, int64_t>::iterator it = m_userGoneMs.begin();
         it != m_userGoneMs.end();)
    {
        if (now - it->second < kPresenceGraceMs)
        {
            ++it;
            continue;
        }
        const string uid = it->first;
        it = m_userGoneMs.erase(it);
        bool still = false;
        for (size_t i = 0; i < m_pageStreams.size(); ++i)
            if (m_pageStreams[i].userId == uid)
            {
                still = true;
                break;
            }
        if (!still)
            offline.push_back(uid);
    }
    for (size_t i = 0; i < offline.size(); ++i)
    {
        chatPushUserStateToSpaces(offline[i]);
        // 同一条"真离线"判定也用来收工作区监视: 页面全关/会话失效宽限期过后,
        // 让相关 cli 停掉这个用户的 fileWatch, 免得没人收还一直扫盘。
        if (m_cliLink)
            m_cliLink->clearWorkspacesOfUser(offline[i]);
    }
}

void JZAgentHttpServer::onApiSpaceMembersView(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }
    // channelId 优先: 单聊没有协作空间(spaceId 空), 但右侧成员栏也要能列出这一对。
    // 给 channelId 就走会话维度的成员判定(与 /api/messages 同一套可见性)。
    const string cid = req.queryParam("channelId");
    if (!cid.empty())
    {
        string spaceId;
        if (!chatCanSeeChannel(s, cid, spaceId))
        {
            respondJson(client, req, 403, Json::Value("无权查看该会话"));
            return;
        }
        JZChatChannel ch;
        if (!m_chat->findChannel(cid, ch))
        {
            respondJson(client, req, 404, Json::Value("会话不存在"));
            return;
        }
        // 群聊的成员权威在 space_members(与以前完全一致, 只是把 spaceId 在这里解出来);
        // 单聊的成员在 channel_members。
        if (spaceId.empty())
        {
            Json::Value arr(Json::arrayValue);
            vector<pair<string, string> > ms = m_chat->channelMembers(cid);
            const set<string> online = onlineUserIds();
            for (size_t i = 0; i < ms.size(); ++i)
            {
                JZChatUser u;
                if (!m_chat->findUser(ms[i].second, u))
                    continue;
                Json::Value o(Json::objectValue);
                o["kind"] = (u.role == "bot") ? "bot" : "user";
                o["userId"] = u.id;
                o["name"] = u.name;
                o["role"] = u.role;
                o["online"] = (u.role == "bot")
                                  ? [&]() {
                                        Json::Value bot;
                                        string aid, bid;
                                        return findBot(u.id, bot, aid, bid) && m_cliLink &&
                                               m_cliLink->connOf(aid) > 0;
                                    }()
                                  : (online.count(u.id) > 0);
                arr.append(o);
            }
            Json::Value j(Json::objectValue);
            j["members"] = arr;
            respondJson(client, req, 200, j);
            return;
        }
    }

    const string sid = req.queryParam("spaceId");
    JZChatSpace sp;
    if (sid.empty() || !m_chat->findSpace(sid, sp))
    {
        respondJson(client, req, 404, Json::Value("空间不存在"));
        return;
    }
    if (!s.isAdmin() && !m_chat->isSpaceMember(sid, s.userId))
    {
        respondJson(client, req, 403, Json::Value("不在该空间"));
        return;
    }

    Json::Value arr(Json::arrayValue);
    vector<pair<string, string> > ms = m_chat->spaceMembers(sid);
    for (auto &kv : ms)
    {
        Json::Value o(Json::objectValue);
        o["kind"] = kv.first;
        o["userId"] = kv.second;
        if (kv.first == "user")
        {
            JZChatUser u;
            if (m_chat->findUser(kv.second, u))
            {
                o["name"] = u.name;
                o["role"] = u.role;
                // 在线 = 这个人有开着的页面常连(/api/events); 与 chat_user_state 推送同一份算法
                o["online"] = onlineUserIds().count(kv.second) > 0;
            }
        }
        else
        {
            // 在线/忙/失败三种状态的算法收在 chatBotStateOf 里: 成员列表(进群快照)和
            // chat_bot_state(状态推送)用的是同一份, 不会出现"列表说空闲、推送说忙"。
            o = chatBotStateOf(sid, kv.second);
        }
        arr.append(o);
    }
    Json::Value j(Json::objectValue);
    j["members"] = arr;
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// 联系人与单聊
// ---------------------------------------------------------------------------
// **没有"好友关系"** —— 企业内部用户之间不存在加好友/等对方同意这件事(用户明确说过:
// "都是企业内部用户, 不存在好友关系; 他说的好友就是聊天列表里显示的一批人, 点击就能
// 直接新建对话, 不需要对方同意")。上一版建过 friendships 表 + add/remove 审批语义,
// 已整块删掉(表在 store::open() 里 DROP)。
// 现在只有两件事:
//   GET  /api/contacts               → 能聊的人的列表(企内账号, 带在线态/已有 dm 的 channelId)
//   POST /api/contacts {action:"dm"} → 点一下开单聊(getOrCreateDmChannel 幂等)
// 权限边界: 只能开自己的会话 —— userId 由 session 决定, 请求体里没有"以谁的身份"。
void JZAgentHttpServer::onApiContacts(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }
    if (req.methodString() == "GET")
    {
        const set<string> online = onlineUserIds();
        const string q = str_trimmed(req.queryParam("q"));
        vector<JZChatUser> us = m_chat->listContacts(s.userId, q, 200);
        Json::Value arr(Json::arrayValue);
        for (size_t i = 0; i < us.size(); ++i)
        {
            Json::Value o(Json::objectValue);
            o["id"] = us[i].id;
            o["name"] = us[i].name;
            o["role"] = us[i].role;
            // 人和 bot 都在这一列里(见 listContacts): 前端按 kind 区分显示(BOT 标记/机器人头像)。
            // bot 的"在线"就是它那台 cli 连着, 与人的页面常连不是一回事 —— 用同一个字段名,
            // 值来自各自的判定(见下面 bot 分支)。
            o["kind"] = (us[i].role == "bot") ? "bot" : "user";
            if (us[i].role == "bot")
            {
                Json::Value bot;
                string aid, bid;
                o["online"] = findBot(us[i].id, bot, aid, bid) && m_cliLink &&
                              m_cliLink->connOf(aid) > 0;
            }
            else
                o["online"] = online.count(us[i].id) > 0;
            // 已经聊过就带上会话 id: 前端点一下直接用, 不再问一次
            JZChatChannel dm;
            if (m_chat->findDmChannel(s.userId, us[i].id, dm))
                o["channelId"] = dm.id;
            arr.append(o);
        }
        Json::Value j(Json::objectValue);
        j["contacts"] = arr;
        respondJson(client, req, 200, j);
        return;
    }
    if (!requirePost(client, req))
        return;
    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string action = str_toLower(body.get("action", "dm").asString());
    const string uid = str_trimmed(body.get("userId", "").asString());
    if (action != "dm")
    {
        // 没有"加好友/删好友"了: 只认 dm。写错了动作名要报错, 别静默当成成功
        respondJson(client, req, 400, Json::Value("只支持 action=dm（企业内用户直接聊，没有加好友）"));
        return;
    }
    if (uid.empty())
    {
        respondJson(client, req, 400, Json::Value("缺少 userId"));
        return;
    }
    if (uid == s.userId)
    {
        respondJson(client, req, 400, Json::Value("不能和自己单聊"));
        return;
    }
    JZChatUser u;
    if (!m_chat->findUser(uid, u))
    {
        respondJson(client, req, 404, Json::Value("没有这个用户"));
        return;
    }
    // bot 也能单聊(用户: "联系人可以添加 bot"): 它也是 users 一行, dm 里发的每句话都归它,
    // 不用 @(见 onApiMessages 的派活分支)。所以这里不再拦 role == "bot"。
    if (u.status != "active")
    {
        respondJson(client, req, 403, Json::Value("该账号已禁用"));
        return;
    }
    // ✅ 直接开聊, 没有"先加好友"这道门槛(见函数头注释)
    bool created = false;
    const string cid = m_chat->getOrCreateDmChannel(s.userId, uid, created);
    if (cid.empty())
    {
        Json::Value j(Json::objectValue);
        respondJson(client, req, 500, Json::Value("创建单聊失败"));
        return;
    }
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["channelId"] = cid;
    j["created"] = created;
    respondJson(client, req, 200, j);
    // 新建的会话要出现在双方侧栏里: 让两边的页面重拉一次会话列表
    if (created)
    {
        Json::Value ev(Json::objectValue);
        ev["channelId"] = cid;
        chatBroadcastChannel(cid, "channel", ev);
    }
}

// GET /api/users/search?q=xxx —— 找人(侧栏"开始新对话"的搜索框)。
// 普通登录用户可访问, 所以**: 只回该回的** —— 正经账号(排除 bot/禁用/自己), 只给
// id/name/role/channelId 这几个字段, 不吐 lastLoginAt/settings 这些管理面信息。
// 与 /api/contacts 同一个数据源(listContacts), 只是强制要 q、条数更少 —— 搜索框用它。
void JZAgentHttpServer::onApiUsersSearch(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }
    const string q = str_trimmed(req.queryParam("q"));
    if (q.empty())
    {
        respondJson(client, req, 200, Json::Value(Json::objectValue));
        return;
    }
    vector<JZChatUser> us = m_chat->listContacts(s.userId, q, 20);
    Json::Value arr(Json::arrayValue);
    for (size_t i = 0; i < us.size(); ++i)
    {
        Json::Value o(Json::objectValue);
        o["id"] = us[i].id;
        o["name"] = us[i].name;
        o["role"] = us[i].role;
        JZChatChannel dm;
        if (m_chat->findDmChannel(s.userId, us[i].id, dm))
            o["channelId"] = dm.id;
        arr.append(o);
    }
    Json::Value j(Json::objectValue);
    j["users"] = arr;
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// 群聊 bot 健康状态: 失败态(bot 无法服务)的查看与管理员恢复。
//   GET  -> 列出全部失败态: {health: [{channelId, channelName, botKey, botName,
//          reason, taskId, ctxId}]}
//   POST {action:"recover", channelId, botKey, resetContext?} 
//     recover 解除失败态(清 m_chatBotHealth 该项), bot 恢复可派活;
//     resetContext=true 同时递增上下文代(ctxId 换新一代, bot 从全新记忆开始,
//     否则沿用当前代, 上下文停在失败前的位置)。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onApiAdminChatHealth(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;

    if (req.methodString() == "GET")
    {
        Json::Value arr(Json::arrayValue);
        for (auto &kv : m_chatBotHealth)
        {
            const ChatBotHealth &h = kv.second;
            if (!h.failed)
                continue;
            const string &key = kv.first;   // channelId \x1f botKey
            const size_t sep = key.find('\x1f');
            const string channelId = (sep == string::npos) ? key : key.substr(0, sep);
            const string botKey = (sep == string::npos) ? string() : key.substr(sep + 1);
            if (channelId.empty() || botKey.empty())
                continue;
            Json::Value o(Json::objectValue);
            o["channelId"] = channelId;
            o["userId"] = botKey;     // = bot 的 users.id
            JZChatChannel ch;
            if (m_chat->findChannel(channelId, ch))
                o["channelName"] = ch.name;
            string agentId, botId;
            Json::Value bot;
            if (findBot(botKey, bot, agentId, botId))
                o["botName"] = bot.get("name", botKey).asString();
            else
                o["botName"] = botKey;
            o["reason"] = h.reason;
            o["taskId"] = h.taskId;
            o["ctxId"] = chatContextIdFor(channelId, botKey);
            arr.append(o);
        }
        Json::Value j(Json::objectValue);
        j["health"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;
    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string action = body.get("action", "").asString();
    const string channelId = body.get("channelId", "").asString();
    const string botKey = body.get("userId", body.get("botKey", "")).asString();
    if (action != "recover" || channelId.empty() || botKey.empty())
    {
        respondJson(client, req, 400, Json::Value("需要 action=recover + channelId + userId"));
        return;
    }
    const string hkey = channelId + "\x1f" + botKey;
    auto hit = m_chatBotHealth.find(hkey);
    if (hit == m_chatBotHealth.end() || !hit->second.failed)
    {
        respondJson(client, req, 400, Json::Value("该 bot 当前没有失败状态"));
        return;
    }
    const bool resetContext = body.get("resetContext", false).asBool();
    if (resetContext)
    {
        // 递增上下文代: 下次 @bot 从全新上下文开始(旧代文件保留, 可从任务记录回溯)
        chatResetContextEpoch(channelId, botKey);
    }
    m_chatBotHealth.erase(hit);
    chatPushBotStates(chatSpaceOfChannel(channelId));   // 恢复: 成员列表的红标立刻消掉
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["resetContext"] = resetContext;
    respondJson(client, req, 200, j);
    jzInfo().noquote().nospace() << "群聊 bot 恢复: " << botKey
                                 << " (channel=" << channelId
                                 << ", resetContext=" << (resetContext ? 1 : 0) << ")";
}

// ---------------------------------------------------------------------------
// 群聊 bot 打断的统一入口: 右栏成员右键「停止执行」与输入框 `@bot /stop` 共用这一处,
// 只写一份 —— 找"本群这一轮"和留痕口径必须一致。
//
// stop(硬停): 给 cli 发 TaskCancel, 群里留一条"谁停的", typing 立刻关掉; ChatRun 不
//   马上删 —— 终态到达时 chatFinishRun 会把已经产出的正文落成一条消息(不白跑)。
//   cli 迟迟不回终态(取消被卡死)由 reapStuckTasks 兜底收尾。
// steer(语义打断): 同样**不取消任务/不结束会话**, 但立刻生效 —— HubPack_taskInput
//   {interrupt=true} → cli 侧 `abortRun`(关在途 LLM、cancel 在跑的工具) + 禁工具 +
//   request(收尾指令), bot 基于当前上下文回一条"做了什么/还差什么"的总结后任务正常收尾。
//   与 stop 的区别: 不走 TaskCancel、不记 error 历史、不标 cancelled, 群里落的是
//   "已打断"的正常消息(status=interrupted), 不是"被取消"。
// 权限: 看得到这个群即可。群里的 bot 是公共资源, 停错了再 @ 一次即可, 不值得再分角色。
// ---------------------------------------------------------------------------
int JZAgentHttpServer::chatInterruptBot(const string &channelId, const string &botKey,
                                        const string &mode, const string &byUserId,
                                        const string &text, string &error)
{
    if (!m_chat)
    {
        error = "聊天库未打开";
        return 503;
    }
    const string spaceId = chatSpaceOfChannel(channelId);
    // 群聊要 space 非空(孤儿频道按不存在处理); 单聊本来就没有 space, 要按"会话还在"判
    // —— 否则 dm 里对 bot 按「停止执行」会直接 404「群不存在或已删除」。
    if (spaceId.empty())
    {
        JZChatChannel chk;
        if (!m_chat->findChannel(channelId, chk) || !chk.isDm())
        {
            error = "群不存在或已删除";
            return 404;
        }
    }
    Json::Value bot;
    string agentId, botId;
    const string botName = findBot(botKey, bot, agentId, botId)
                               ? bot.get("name", botKey).asString()
                               : botKey;

    // 找它在**本群**这一轮(它可能同时在别的群干活 —— 只动本群, 别的手别乱伸)
    string taskId;
    for (auto &rk : m_chatRuns)
    {
        if (rk.second.channelId == channelId && rk.second.botKey == botKey)
        {
            taskId = rk.first;
            break;
        }
    }
    if (taskId.empty())
    {
        error = "「" + botName + "」当前没有在干活";
        return 404;
    }

    // 留痕里记"谁干的", 事后能对上
    string who = "有人";
    if (!byUserId.empty())
    {
        JZChatUser u;
        if (m_chat->findUser(byUserId, u) && !u.name.empty())
            who = u.name;
    }

    ChatRun &run = m_chatRuns[taskId];

    if (mode == "steer")
    {
        const uint64_t conn = m_cliLink->connOf(run.agentId);
        if (conn == 0 || !m_cliLink->hasHub())
        {
            error = "「" + botName + "」所属的 cli 不在线, 插不进去";
            return 503;
        }
        // 与单轮超时同一个包: cli 收到就 abortRun + 禁工具 + 用 text 起收尾轮, 只是提示词不同
        JZHubPackTaskInterrupt input;
        input.taskId = taskId;
        // 前端只传命令名(/stop), 指令正文在这里定 —— 口径只留一处, 别散到前端去
        input.text = text.empty()
                         ? "【打断】用户要求停止当前任务：不要继续调用工具，直接简要说明已完成的部分、"
                           "未完成的部分和当前状态。"
                         : text;
        m_cliLink->sendPack(conn, &input);
        // 这一轮是"被用户打断的收尾", 落库时带 status=interrupted(界面标"已打断"), 不当完整答复
        m_chatInterruptStatus[taskId] = "interrupted";
        // 群里留痕; typing 不关 —— 收尾轮还在跑, 马上会有正式回复
        {
            JZChatMessage note;
            note.channelId = channelId;
            note.senderKind = "system";
            note.text = who + " 打断了「" + botName + "」的执行（已停机，正在收尾）";
            string err2;
            if (m_chat->addMessage(note, err2))
                chatBroadcastChannel(channelId, "chat", messageJson(note));
            else
                jzWarning().noquote() << "语义打断留痕写库失败:" << err2.c_str();
        }
        jzInfo().noquote().nospace() << "群聊语义打断: " << taskId << " " << botKey
                                     << " (channel=" << channelId << ", by=" << byUserId << ")";
        return 0;
    }
    // 收尾时把这一轮标成"被打断": 落库消息带 status=interrupted, 界面能看出不是完整答复
    m_chatInterruptStatus[taskId] = "interrupted";
    if (!run.stopping)
    {
        run.stopping = true;
        run.stopAt = (long long)JZDateTime::currentMSecsSinceEpoch();
        const uint64_t conn = m_cliLink->connOf(run.agentId);
        if (conn != 0 && m_cliLink->hasHub())
        {
            // 与 /api/tasks/cancel 同一条包: cli 侧 cancelTask 会走终态, 不算失败
            JZHubPackTaskCancel cancel;
            cancel.taskId = taskId;
            m_cliLink->sendPack(conn, &cancel);
        }
    }

    // 群里立刻有回应: 关 typing + 留痕(记谁停的, 事后能对上)
    chatTyping(spaceId, channelId, botKey, botName, false);
    {
        JZChatMessage note;
        note.channelId = channelId;
        note.senderKind = "system";
        note.text = who + " 停止了「" + botName + "」的执行";
        string err2;
        if (m_chat->addMessage(note, err2))
            chatBroadcastChannel(channelId, "chat", messageJson(note));
        else
            jzWarning().noquote() << "停止执行留痕写库失败:" << err2.c_str();
    }
    chatPushBotStates(spaceId);

    jzInfo().noquote().nospace() << "群聊停止执行: " << taskId << " " << botKey
                                 << " (channel=" << channelId << ", by=" << byUserId << ")";
    return 0;
}

void JZAgentHttpServer::onApiChatBotInterrupt(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!requirePost(client, req))
        return;
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        respondJson(client, req, 401, Json::Value("未登录"));
        return;
    }
    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string channelId = body.get("channelId", "").asString();
    const string botKey = body.get("userId", body.get("botKey", "")).asString();
    const string mode = body.get("mode", "stop").asString();
    if (channelId.empty() || botKey.empty())
    {
        respondJson(client, req, 400, Json::Value("需要 channelId + userId"));
        return;
    }
    string spaceId;
    if (!chatCanSeeChannel(s, channelId, spaceId))
    {
        respondJson(client, req, 403, Json::Value("不在这个群里"));
        return;
    }

    // steer 才用 text: 要插进它当前这一轮的话(空则由 chatInterruptBot 用默认"停止并收尾")
    const string text = body.get("text", "").asString();
    string error;
    const int code = chatInterruptBot(channelId, botKey, mode, s.userId, text, error);
    if (code != 0)
    {
        Json::Value e(Json::objectValue);
        e["error"] = error;
        e["mode"] = mode;
        respondJson(client, req, code, e);
        return;
    }
    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["mode"] = mode;
    respondJson(client, req, 200, j);
}

// ---------------------------------------------------------------------------
// @bot: 派活
// 群聊开场白: 这是**环境说明**, 走 body.groupContext 进 cli 的 system prompt(每轮都在,
// 又不占对话历史); 不要拼进用户消息 —— 那会进对话历史, 首轮之后要么丢掉、要么每轮重复堆。
// @bot 派活 / bot 互派 / 定时任务 / 子任务回执唤醒四处共用 —— 口径必须一致。
//
// ⚠ **只放不变的东西**: 这段字节会参与 cli 的上下文指纹(JZAgent::contextHash = 整段
//   payload, 含 system prompt), 一变, 正在进行的群聊下一轮就会被判"快照指纹与本地重算
//   不一致"而失败, 必须重置上下文才能接着聊。所以群名/群简介/成员/最近聊天/已有文件/
//   下载前缀这些**会变**的内容一律不拼进来, 交给 group_info 现场查(它返回 channelName /
//   description / members / messages / fileSpace.remoteBase+downloadBase+files)。
//   —— 代价是模型每轮想用这些信息得调一次 group_info; 换来的是改群名/改简介/换域名
//   都不会把在聊的会话打断。
string JZAgentHttpServer::chatGroupPreamble(const string &channelId,
                                            const string &botUserId) const
{
    string prompt;
    if (!botUserId.empty())
    {
        // 动态页面(server.ts)的链接前缀是 /site-app/<botUserId>/<页面目录>/:
        // 不告诉它自己的 users.id, 它就只能编一个链接, 交付出去是 404。
        prompt += "你的 botUserId=" + botUserId +
                  "(动态网页的链接前缀 = /site-app/" + botUserId + "/<页面目录>/)\n";
    }
    prompt += (chatSpaceOfChannel(channelId).empty())
                  ? ("你在和一个人单聊 (channelId=" + channelId + ") 里干活。\n")
                  : ("你在群 channelId=" + channelId + " 里干活。\n");
    prompt += "群名/群简介/成员/最近聊天/群空间已有文件(路径与下载链接) 一律用 group_info 现查"
              "(无参数, 群由当前任务决定)。**每轮都重新查**: 群名/简介/文件随时可能被改, "
              "历史里上一次 group_info 的结果已经过期, 不要拿它当现值, 也不要去翻本机文件/数据库猜。\n";
    // 群文件: 只有 remote 前缀和"链接怎么拼"是固定的; 具体域名/挂载点从 group_info 拿。
    prompt += "群文件: file_sync 的 remote 是群空间内相对路径（如 "
              + chatSpaceRemoteBase() + "report.html）; 交付文件时下载链接 = group_info 返回的 "
              "fileSpace.downloadBase + <remote>, 要写成完整 http 地址（别写成站内相对路径）。\n";
    // 公共空间: 不绑群、任何任务(含控制台/脚本)都能读写, 跨群/跨会话中转文件就靠它
    prompt += "需要跨群/跨会话中转文件时用公共空间: file_sync 加 space=public"
              "（不绑群, 任何任务都能读写; 下载链接同样按 group_info 的口径拼）。\n";
    // 链接一律照抄工具返回: file_sync push_* 的成功回包末尾就带"下载链接",
    // 域名/挂载点随部署变, 让模型自己拼就会拼出点不开的死链。
    prompt += "file_sync push_* 成功后回包里带下载链接, **照抄它**写进答复"
              "（前端会把它渲染成图片/播放器）。\n";
    return prompt;
}

// ---------------------------------------------------------------------------
void JZAgentHttpServer::chatDispatchMentions(const JZChatMessage &msg, const Json::Value &mentions,
                                            const JZChatSession &who, const string &channelId,
                                            const string &spaceId, const string &publicBase)
{
    if (!mentions.isArray() || mentions.empty())
        return;

    for (Json::ArrayIndex i = 0; i < mentions.size(); ++i)
    {
        if (mentions[i].get("kind", "").asString() != "bot")
            continue;
        const string key = mentions[i].get("id", "").asString();
        Json::Value bot;
        string agentId, botId;
        if (!findBot(key, bot, agentId, botId))
        {
            jzWarning() << "群里 @ 的 bot 不在 bots 表里:" << key.c_str();
            continue;
        }
        if (m_cliLink->connOf(agentId) == 0)
        {
            Json::Value sys;
            sys["channelId"] = channelId;
            sys["text"] = "「" + bot.get("name", key).asString() + "」所属的 cli 不在线";
            chatBroadcastChannel(channelId, "chat_system", sys);
            continue;
        }

        // 压缩失败后 bot 处于"无法服务"状态: 不派活, 把之前那条错误消息再 @管理员 一遍,
        // 等管理员干预、状态恢复后才正常尝试。
        const string hkey = channelId + "\x1f" + key;
        auto hit = m_chatBotHealth.find(hkey);
        if (hit != m_chatBotHealth.end() && hit->second.failed)
        {
            JZChatMessage m;
            m.channelId = channelId;
            m.senderKind = "bot";
            m.senderId = key;
            m.senderName = bot.get("name", botId).asString();
            m.text = "@管理员 内部错误：" + hit->second.reason +
                     "，这个 bot 暂时无法服务，请帮我处理";
            string err;
            if (m_chat->addMessage(m, err))
                chatBroadcastChannel(channelId, "chat", messageJson(m, agentId));
            continue;
        }

        // 计费配额: 客户(普通用户)主动 @bot 每天限次数; 管理员不限额; 统计照记所有人。
        // 配额按任务表里当天 origin='chat' 的任务数算(群聊一次 @bot = 一条任务 = 一次请求);
        // 没派出去(离线/提交失败)不占额度。
        const bool isMember = !who.isAdmin();
        const int quota = m_config.http.chatMemberDailyQuota;
        if (isMember && quota > 0)
        {
            const long long dayStart = chatDayStartMs();
            if (m_cliLink->countSubmits(who.userId, "chat", dayStart) >= quota)
            {
                Json::Value sys;
                sys["channelId"] = channelId;
                sys["text"] = "今日群聊额度已用完(每天 " + std::to_string(quota) +
                              " 次 @bot)，请联系管理员";
                chatBroadcastChannel(channelId, "chat_system", sys);
                continue;
            }
        }

        // contextId = 群 + bot 的当前上下文代: 同一个 bot 在不同群各有自己的记忆, 不会串;
        // 同代内多次 @bot 连续会话复用同一 ctxId, 重置后进入新一代。
        const string ctxId = chatContextIdFor(channelId, key);

        // 对话背景只补"上次 @ 之后"的群聊消息: 之前的都在 bot 自己的 ctx 链里
        // (含历次压缩摘要), server 不改 ctx —— 这段随提交带给 cli, 由 cli 写进上下文。
        const string seqKey = channelId + "\x1f" + key;
        const bool cursorCached = m_chatLastDispatchSeq.find(seqKey) != m_chatLastDispatchSeq.end();
        long long lastSeq = chatLastDispatchSeq(channelId, key);
        // 服务重启后游标是空的(缓存/库都没有该链): 别把从 seq 1 开始的全部旧消息当背景回放。
        // 首次派活直接从"当前这条 @ 之前的最新 seq"起步。
        if (!cursorCached && lastSeq == 0 && m_chat)
        {
            vector<JZChatMessage> latest = m_chat->listMessages(channelId, -1, 0, 1);
            if (!latest.empty())
                lastSeq = latest[0].seq;
            m_chatLastDispatchSeq[seqKey] = lastSeq;
        }
        string history;
        if (msg.seq > lastSeq && m_chat)
        {
            // listMessages(afterSeq) 会取 seq>lastSeq 的全部消息(包括本次 @ 那条, 甚至同批更靠后的);
            // 这里要的是"上次派活之后、本次 @ 之前"的背景, 当前消息在 prompt 末尾单独带一次。
            vector<JZChatMessage> between = m_chat->listMessages(channelId, lastSeq, -1, 2000);
            vector<JZChatMessage> prior;
            for (auto &m : between)
                if (m.seq < msg.seq)
                    prior.push_back(m);
            history = formatChatHistory(prior, key);
        }
        const string chainTaskId = chatTaskIdFor(channelId, key);
        string prompt;
        // 群名/群 id + 文件空间约定**不进用户消息**了: 它是环境说明, 走 body.groupContext
        // 进 cli 的 system prompt —— 每轮都在(不会像以前"只在首轮给"那样后几轮丢掉),
        // 又不占对话历史(以前每轮重发会在 history 里堆重复)。成员明细、更早的聊天、
        // 已有文件清单仍交给 group_info。
        if (!history.empty())
            prompt += "以下是群聊里最近的对话:\n" + history + "\n";
        prompt += "现在 " + who.name + " 在群里 @ 了你, 请直接回答(回复会原样显示在群聊里):\n";
        prompt += msg.text;
        // 音视频附件: 模型本身吃不进音视频(images 那条路是 vision 的 data URL, 只认图片),
        // 所以**不假装它能看** —— 只把"有这些文件 + 在哪"如实告诉它。
        // 文件已经在群空间里, 路径就是 /space/<channelId>/<path>,
        // 下载链接见 group_info 的 fileSpace.downloadBase。
        prompt += attachmentPromptSuffix(msg.attachmentsJson);

        Json::Value body(Json::objectValue);
        body["agentId"] = agentId;
        body["bot"] = botId;             // = bot 的 users.id
        body["botConfig"] = bot;         // 定义以 server 的 bots 表为准, 随任务一起下发
        {
            // 任务记录按 bot 自己的工作区归类(否则全挂在 cli 的 rootDir 下)
            const string ws = botWorkspaceOf(agentId, bot.get("dir", "").asString());
            if (!ws.empty())
                body["project"] = ws;
        }
        body["channelId"] = channelId;
        // 群背景(群名/简介/文件空间约定) → cli 的 system prompt(不占对话历史, 每轮都在)
        body["groupContext"] = chatGroupPreamble(channelId, botId);
        body["submitter"] = who.userId;   // 任务表记提交者, 计费/配额都靠它
        body["contextId"] = ctxId;
        body["origin"] = "chat";
        body["taskTimeoutMs"] = 900000;
        body["botKey"] = key;   // = bot 的 users.id: 计费/上下文聚合用它
        // 游标: 本次已带到 seq, 下次派活从这里开始补
        body["lastMsgSeq"] = (Json::Int64)msg.seq;
        m_chatLastDispatchSeq[seqKey] = msg.seq;
        // 图片附件传给 bot(多模态): cli 的 extractImages 认 images 字段
        Json::Value imgs;
        if (parseJson(msg.imagesJson, imgs) && imgs.isArray() && !imgs.empty())
            body["images"] = imgs;
        Json::Value part(Json::objectValue);
        part["text"] = prompt;
        body["message"]["parts"].append(part);

        // 同 bot 复用 taskId: 一个群里的一个 bot = 一条任务(不同 bot 各自一条)。
        // 在跑 → 插队(addPendingRequest, 随当前轮一起提交, 不新建任务);
        // 空闲 → 同一 taskId 接着说(recordContinue); 没有 → 新建。多轮仍是一个完整轮次。
        // chainTaskId 在上面算 prompt 时已取, 这里直接用。
        if (!chainTaskId.empty())
        {
            JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(chainTaskId);
            const bool chainBusy = rec && (rec->state == "TASK_STATE_SUBMITTED" ||
                                           rec->state == "TASK_STATE_WORKING" ||
                                           rec->state == "TASK_STATE_INPUT_REQUIRED" ||
                                           rec->state == "TASK_STATE_AUTH_REQUIRED");
            if (chainBusy)
            {
                const uint64_t conn = m_cliLink->connOf(agentId);
                if (conn != 0)
                {
                    // 插队也带"说话人 + 上次派活之后的群聊": 只发裸文本时 bot 不知道这话是谁说的、
                    // 之前群里聊了什么(群聊是多人场景), 与空闲路径的 prompt 口径对齐。
                    // 不带首轮 preamble(群名/文件约定) —— 那条任务链的首轮已经注进 ctx 了,
                    // 每轮重发只会在 history 里堆重复。
                    // 不描述"插队/追加"(调度细节模型不需要知道): 群背景 + 一行带说话人的当前消息。
                    // 当前消息与背景每条同格式, 但顶格(不缩进)以区分"要处理的这条"。
                    // 「请处理这条消息」是 chatContextualPrompt 用的去重标记: 这条文本被
                    // taskInputMiss 缓存后由 flushTaskMissInputs 补提交(recordContinue)时,
                    // 不会再被套一层群聊背景。
                    string inputText;
                    if (!history.empty())
                        inputText += "以下是群聊里最近的对话:\n" + history + "\n";
                    inputText += "请处理这条消息:\n";
                    inputText += "{\"user\": " + jsonQuoteUtf8(who.name)
                                 + ", \"content\": " + jsonQuoteUtf8(msg.text) + "}";
                    // 媒体附件: 和空闲路径同一口径(只报路径, 不假装模型能听/看)。
                    // 走 text 而不是给 HubPack_taskInput 加字段 —— 那个包是跨进程线协议,
                    // 加字段要和 cli 侧同步改, 而这里的信息量用一段文字就够表达。
                    inputText += msg.attachmentsJson.empty()
                        ? string()
                        : attachmentPromptSuffix(msg.attachmentsJson);
                    JZHubPackTaskInput input;
                    input.taskId = chainTaskId;
                    input.text = inputText;
                    m_cliLink->sendPack(conn, &input);
                }
                m_chatLastDispatchSeq[seqKey] = msg.seq;   // 插队消息已进群, 游标推进
                if (m_chat)
                    m_chat->setChannelLastSeq(channelId, key, msg.seq);
                continue;
            }
            body["taskId"] = chainTaskId;   // 空闲: 同一 taskId 接着说
        }

        Json::Value ack;
        string error;
        const int code = submitTask(body, nullptr, ack, error, "chat");
        if (code >= 400)
        {
            Json::Value sys;
            sys["channelId"] = channelId;
            sys["text"] = "派活失败: " + error;
            chatBroadcastChannel(channelId, "chat_system", sys);
            continue;
        }
        const string taskId = ack.get("id", "").asString();
        if (taskId.empty())
            continue;
        m_chatTaskIdCurrent[channelId + "\x1f" + key] = taskId;   // 同 bot 复用此任务
        if (m_chat)
        {
            // 派活成功 = 状态落库: 换 cli 重启/服务重启都能从这里接着走。
            JZChatChannelState st;
            st.channelId = channelId;
            st.userId = key;
            st.ctxId = ctxId;
            st.taskId = taskId;
            st.lastMsgSeq = msg.seq;
            st.updatedAt = (long long)JZDateTime::currentMSecsSinceEpoch();
            string base;
            int ep = 1;
            chatCtxParseEpoch(ctxId, base, ep);
            st.currentEpoch = ep;
            m_chat->upsertChannelState(st);
            // 把"这条 @ 触发的任务/上下文"回填到消息本身, 消息表不再需要全局 messages 索引。
            m_chat->setMessageTask(channelId, msg.id, taskId, ctxId);
        }

        ChatRun run;
        run.taskId = taskId;
        run.channelId = channelId;
        run.spaceId = spaceId;
        run.botKey = key;
        run.agentId = agentId;
        run.botName = bot.get("name", key).asString();
        run.startedAt = (long long)JZDateTime::currentMSecsSinceEpoch();
        m_chatRuns[taskId] = run;

        chatTyping(spaceId, channelId, key, run.botName, true);
        chatPushBotStates(spaceId);          // 成员列表: 这个 bot 立刻变"干活中"
        // 派活成功也在聊天里留一条系统提示(和"所属的 cli 不在线"同一条通道、同一种样式):
        // 原来是前端输入框上方 4 秒的临时 tip, 刷新/切群就没了, 也算不出"到底是哪一步没派出去"。
        Json::Value sys;
        sys["channelId"] = channelId;
        sys["text"] = "已派活给「" + run.botName + "」";
        chatBroadcastChannel(channelId, "chat_system", sys);
        jzInfo().noquote().nospace() << "群聊派活: " << taskId << " -> " << key
                                     << " (channel=" << channelId << ")";
    }
}

void JZAgentHttpServer::chatOnTaskEvent(const string &taskId, const string &type,
                                       const Json::Value &data)
{
    auto it = m_chatRuns.find(taskId);
    if (it == m_chatRuns.end())
        return;
    ChatRun &run = it->second;

    if (type == "reply")
    {
        // reply 的 data.text 是**增量分片**(cli 侧是 m_accumReply += text), 这里逐片累积。
        const string text = data.get("text", "").asString();
        if (text.empty())
            return;
        run.text += text;
        // typing 心跳: 2s 一次, 让群里看到"还在写"
        const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
        if (now - run.lastTypingMs > 2000)
        {
            run.lastTypingMs = now;
            chatTyping(run.spaceId, run.channelId, run.botKey, run.botName, true);
        }
        return;
    }

    if (type == "thinking" || type == "tool_call" || type == "tool_result" ||
        type == "task_start" || type == "round_start")
    {
        // 群里**不显示**思考与工具调用, 只把它当成"它在忙"的心跳
        const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
        if (now - run.lastTypingMs > 3000)
        {
            run.lastTypingMs = now;
            chatTyping(run.spaceId, run.channelId, run.botKey, run.botName, true);
        }
        return;
    }

    if (type == "error")
    {
        // error 事件里只有 code/retry 这些机器字段, 没有能直接给人看的文案:
        // 只记一个"失败过", 收尾时没有正文就给一句人话, 细节去任务记录看。
        run.failed = true;
        return;
    }
    if (type == "context_failed")
    {
        // 上下文压缩失败(历史太大, 摘要请求没回来): 记录原因, 收尾时 bot 进入
        // "无法服务"状态并在群里 @管理员 请求干预。
        run.contextFailed = data.get("text", "上下文压缩失败").asString();
        return;
    }
    // 终态(task_end / taskEnd)由 submitTask 的回包驱动, 见 chatFinishFromResult 的调用点
}

// 任务结束时把累积的回复落成一条群消息。
// ⚠ 不能等 task_end 的 result 再取文本: reply 事件已经是完整积累了, result 只作兜底。
void JZAgentHttpServer::chatFinishRun(const string &taskId)
{
    // 停止执行的 15s 兜底已经收过尾(那时任务还没终态): 真终态回来不再落第二条。
    if (m_chatClosedTasks.erase(taskId) > 0)
        return;
    auto it = m_chatRuns.find(taskId);
    ChatRun run;
    if (it != m_chatRuns.end())
    {
        run = it->second;
        m_chatRuns.erase(it);
    }
    else
    {
        // 控制台/接口接着说(recordContinue)没有 ChatRun: 从任务记录反查群聊来源,
        // 把这轮回复也回发到对应群聊。origin='schedule' 也是群聊里的任务(重启后 ChatRun 没了),
        // 同样要能把回复落回原群。
        JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId);
        if (!r || (r->origin != "chat" && r->origin != "schedule") || !r->billing.isObject())
            return;
        const string channelId = r->billing.get("channelId", "").asString();
        const string botKey = r->billing.get("botKey", "").asString();
        if (channelId.empty() || botKey.empty())
            return;
        run.channelId = channelId;
        run.spaceId = chatSpaceOfChannel(channelId);
        // 单聊的 spaceId 是空的(dm 不属于任何协作空间) —— 只有"群不存在了"才该丢掉这条回复。
        // 所以判据是"会话还在不在", 不是"有没有空间": 否则 dm 里 bot 的回帖在服务重启后
        // (ChatRun 没了、要走这条恢复路径)会静默丢失。
        if (run.spaceId.empty())
        {
            JZChatChannel chk;
            if (!m_chat || !m_chat->findChannel(channelId, chk) || !chk.isDm())
                return;
        }
        run.botKey = botKey;   // = bot 的 users.id
        string agentId, botId;
        Json::Value bot;
        run.botName = findBot(botKey, bot, agentId, botId) ? bot.get("name", botKey).asString() : botKey;
        // 终态 reply 全文在任务记录的 reply artifact 里(recordEnd 已落)
        for (size_t i = 0; i < r->artifacts.size(); ++i)
        {
            Json::Value a;
            if (!parseJson(r->artifacts[i], a) || !a.isObject())
                continue;
            if (a.get("artifactId", "").asString() != "reply")
                continue;
            const Json::Value &parts = a["parts"];
            if (parts.isArray() && parts.size() && parts[0].isObject())
                run.text = parts[0].get("text", "").asString();
            break;
        }
        if (run.text.empty())
        {
            // 老数据没有 reply artifact: 从事件流最后一条 reply 事件兜底
            for (int i = (int)r->events.size() - 1; i >= 0; --i)
            {
                Json::Value ev;
                if (!parseJson(r->events[i], ev) || !ev.isObject())
                    continue;
                if (ev.get("type", "").asString() != "reply")
                    continue;
                run.text = ev.get("text", "").asString();
                break;
            }
        }
    }

    // 这一轮是不是被"打断"的: 停止执行 / 单轮超时总结。有标记就写进消息, 界面上要能看出
    // 这条不是完整答复(只落残段/总结), 而不是当成正常回复。
    string interruptStatus;
    {
        auto si = m_chatInterruptStatus.find(taskId);
        if (si != m_chatInterruptStatus.end())
        {
            interruptStatus = si->second;
            m_chatInterruptStatus.erase(si);
        }
    }

    // 计费已由 recordEnd(任务完成)算好落进任务表, 这里只管把回复落到群消息。
    string text = str_trimmed(run.text);
    if (text.empty() && !run.stopping)
        text = run.failed ? "（执行失败，详情见任务记录）" : "（没有回复）";
    // 被「停止执行」且一字未产出: 群里那条"谁停止了执行"已经说清了, text 留空 -> 不补消息

    // 任务失败(压缩失败或其它失败)统一: bot 进入"无法服务"状态 + 群里 @管理员 请求干预。
    // 失败态下再次 @bot 只重复这条错误消息; 管理员干预、状态恢复后才正常派活。
    // 用任务终态判断(recordEnd 已先落状态), 避免"中间报错但最终成功"被误判成失败。
    JZAgentCliServer::TaskRecord *fr = m_cliLink->findTask(taskId);
    if (fr && fr->state == "TASK_STATE_FAILED")
    {
        const string hkey = run.channelId + "\x1f" + run.botKey;
        ChatBotHealth &h = m_chatBotHealth[hkey];
        h.failed = true;
        h.taskId = taskId;
        h.reason = run.contextFailed;             // 压缩失败用 cli 上报的原因
        if (h.reason.empty())
            h.reason = fr->error;                 // 其它失败用任务记录的错误信息
        if (h.reason.empty())
            h.reason = "任务执行失败";
        if (h.reason.size() > 200)
            h.reason = h.reason.substr(0, 200) + "…";
        JZChatMessage m;
        m.channelId = run.channelId;
        m.senderKind = "bot";
        m.senderId = run.botKey;
        m.senderName = run.botName;
        m.text = "@管理员 内部错误：" + h.reason + "，这个 bot 暂时无法服务，请帮我处理";
        m.taskId = taskId;
        string err;
        if (m_chat->addMessage(m, err))
            chatBroadcastChannel(run.channelId, "chat", messageJson(m, run.agentId));
        chatTyping(run.spaceId, run.channelId, run.botKey, run.botName, false);
        chatPushBotStates(run.spaceId);      // 失败态刚写进 m_chatBotHealth: 成员列表立刻标红
        return;
    }

    // 群文件产物走 file_sync 落到 <dataDir>/spaces/<channelId>/, 链接由 agent 按提示词给的
    // 前缀自己拼(或从 group_info 的 fileSpace.files[] 里拿); 正文原样入库, server 不再解析改写。
    if (!text.empty())
    {
        JZChatMessage m;
        m.channelId = run.channelId;
        m.senderKind = "bot";
        m.senderId = run.botKey;
        m.senderName = run.botName;
        m.text = text;
        m.taskId = taskId;
        m.status = interruptStatus;
        string err;
        if (m_chat->addMessage(m, err))
            chatBroadcastChannel(run.channelId, "chat", messageJson(m, run.agentId));
        else
            jzWarning() << "群聊消息落盘失败:" << err.c_str();
    }

    chatTyping(run.spaceId, run.channelId, run.botKey, run.botName, false);
    chatPushBotStates(run.spaceId);          // 收尾: 成员列表从"干活中"回到空闲
    jzInfo().noquote().nospace() << "群聊回帖: " << run.botName << " -> " << run.channelId
                                 << " (" << text.size() << " 字节"
                                 << (interruptStatus.empty() ? "" : ", 打断=") << interruptStatus.c_str()
                                 << ")";

    // 这次收尾时任务可能还没终态(停止执行的 15s 兜底): 记一笔, 真终态回来时跳过,
    // 否则同一轮会在群里出现两条回复。
    {
        JZAgentCliServer::TaskRecord *r2 = m_cliLink->findTask(taskId);
        if (r2 && r2->endMs == 0)
            m_chatClosedTasks[taskId] = (long long)JZDateTime::currentMSecsSinceEpoch();
    }
}

// 控制台/接口对群聊任务接着说: 把管理员这轮输入同步成一条群消息。
// 回复本身由 chatFinishRun(任务结束)回发, 这里只落"人说了什么"。
void JZAgentHttpServer::chatMirrorConsoleTurn(const string &channelId, const string &senderId,
                                             const string &text, const Json::Value &images)
{
    if (channelId.empty() || senderId.empty() || text.empty())
        return;
    const string spaceId = chatSpaceOfChannel(channelId);
    if (spaceId.empty())
        return;
    JZChatMessage m;
    m.channelId = channelId;
    m.senderKind = "user";
    m.senderId = senderId;
    JZChatUser u;
    m.senderName = (m_chat && m_chat->findUser(senderId, u)) ? u.name : senderId;
    m.text = text;
    if (images.isArray() && !images.empty())
        m.imagesJson = jsonLine(images);
    string err;
    if (m_chat && m_chat->addMessage(m, err))
        chatBroadcastChannel(channelId, "chat", messageJson(m));
    else if (!err.empty())
        jzWarning() << "控制台消息同步到群聊失败:" << err.c_str();
}

// 控制台/接口对群聊任务继续说: 和群里 @bot 一样给这轮补上"群聊最近对话 + 说话人身份",
// 让 bot 知道话是谁说的(群聊是多人场景)。非群聊来源任务返回空串, 调用方照旧用原文。
std::string JZAgentHttpServer::chatContextualPrompt(const std::string &taskId, const Json::Value &body)
{
    // bot 互派的回执轮: prompt 已经是一段写给 bot 的说明, 不是"某人在群里说话",
    // 再套一层群聊背景只会把它污染成用户发言。
    if (body.get("wakeup", false).asBool())
        return string();
    JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId);
    if (!r || r->origin != "chat" || !r->billing.isObject())
        return string();
    const string channelId = r->billing.get("channelId", "").asString();
    if (channelId.empty())
        return string();
    const string submitter = body.get("submitter", "").asString();
    JZChatUser u;
    const string whoName = (m_chat && m_chat->findUser(submitter, u)) ? u.name : submitter;
    // 本轮输入原文(与 JZAgentHttpServer.cpp 的 messageText 同一口径, 跨文件不共享 static)
    string raw;
    {
        const Json::Value &msg = body.get("message", Json::Value::null);
        const Json::Value &parts = msg.isObject() ? msg["parts"] : Json::Value(Json::nullValue);
        if (parts.isArray() && parts.size() && parts[0].isObject())
            raw = parts[0].get("text", "").asString();
    }
    // 已经是带群聊背景的 prompt 了(前一轮/控制台继续说/插队带过来的): 别再套一层,
    // 否则 A2A history 里会出现 "请处理这条消息 → 以下是群聊里最近的对话 → ..." 反复嵌套。
    if (raw.find("在群里 @ 了你") != string::npos ||
        raw.find("在群里继续说了") != string::npos ||
        raw.find("请处理这条消息") != string::npos ||
        raw.find("以下是群聊里最近的对话") != string::npos)
        return string();

    // 只补"上次 @ 之后"的群聊消息(与 chatDispatchMentions 同一游标口径)
    const long long lastSeq = r->billing.get("lastMsgSeq", (Json::Int64)0).asInt64();
    vector<JZChatMessage> recent = (m_chat && lastSeq > 0)
        ? m_chat->listMessages(channelId, lastSeq, (long long)0x7FFFFFFFFFFFFFFFLL, 2000)
        : vector<JZChatMessage>();
    const string history = formatChatHistory(recent, r->billing.get("botKey", "").asString());
    string prompt;
    if (!history.empty())
        prompt += "以下是群聊里最近的对话:\n" + history + "\n";
    prompt += "现在 " + whoName + " 在群里继续说了(回复会回显到群聊):\n";
    prompt += raw;
    return prompt;
}

// ---------------------------------------------------------------------------
// bot 互派(sub-agent): 群里的 bot 把一件事交给同群另一个 bot。
//   异步语义: cli 发 botCallReq → 这里校验 + 建子任务 + 群里留痕 → 立刻回 ack(子任务 id),
//   父 bot 这一轮正常收尾; 子任务到终态后由 chatWakeParent 唤醒父 bot 再走一轮。
//   四道闸: 目标必须是本群成员里的 bot / 禁自调 / 目标不能正忙 / 只允许一层委派。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onCliBotCallReq(uint64_t conn, const JZHubPackBotCallReq &req)
{
    JZHubPackBotCallAck ack;
    ack.reqId = req.reqId;

    auto fail = [&](const string &why)
    {
        ack.ok = false;
        ack.error = why;
        m_cliLink->sendPack(conn, &ack);
        jzWarning().noquote() << "bot 派活被拒:" << why.c_str();
    };
    auto trimText = [](const string &s)
    {
        const size_t b = s.find_first_not_of(" \t\r\n");
        if (b == string::npos)
            return string();
        const size_t e = s.find_last_not_of(" \t\r\n");
        return s.substr(b, e - b + 1);
    };
    // 按码点截断(消息是 UTF-8, 按字节切会把中文切坏)
    auto clip = [](const string &s, size_t maxCp)
    {
        size_t cp = 0, i = 0;
        while (i < s.size() && cp < maxCp)
        {
            const unsigned char c = (unsigned char)s[i];
            i += (c < 0x80) ? 1 : ((c >> 5) == 0x6 ? 2 : ((c >> 4) == 0xE ? 3 : 4));
            ++cp;
        }
        return i >= s.size() ? s : s.substr(0, i) + "…";
    };

    if (!m_chat)
    {
        fail("聊天库未打开");
        return;
    }
    JZCliServerOnlineAgent *from = m_cliLink->agentOf(conn);
    if (!from || from->agentId.empty())
    {
        fail("连接未登记");
        return;
    }
    const string target = trimText(req.target);
    const string text = trimText(req.text);
    if (req.parentTaskId.empty())
    {
        fail("缺少父任务");
        return;
    }
    if (target.empty())
    {
        fail("没有指定目标 bot");
        return;
    }
    if (text.empty())
    {
        fail("任务内容为空");
        return;
    }

    JZAgentCliServer::TaskRecord *parent = m_cliLink->findTask(req.parentTaskId);
    if (!parent)
    {
        fail("父任务不存在或已过期");
        return;
    }
    if (parent->agentId != from->agentId)
    {
        fail("父任务不属于这条连接");
        return;
    }
    // 只允许一层: 子任务自己不能再往外派, 否则 A→B→C 无限套, 责任也说不清。
    if (!parent->parentTaskId.empty())
    {
        fail("这已经是别的 bot 交给你的任务，不能再往下派（最多一层）");
        return;
    }
    const string channelId = parent->billing.isObject()
                                 ? parent->billing.get("channelId", "").asString()
                                 : string();
    if (channelId.empty())
    {
        fail("当前任务不在群聊里，不能派活");
        return;
    }
    const string spaceId = chatSpaceOfChannel(channelId);
    if (spaceId.empty())
    {
        fail("群不存在或已删除");
        return;
    }
    const string fromBotKey = parent->billing.isObject()
                                  ? parent->billing.get("botKey", "").asString()
                                  : string();
    if (fromBotKey.empty())
    {
        fail("当前任务没有绑定 bot");
        return;
    }
    Json::Value fromBot;
    string fAid, fBid;
    const string fromName = findBot(fromBotKey, fromBot, fAid, fBid)
                                ? fromBot.get("name", fromBotKey).asString()
                                : string("另一个 bot");

    // 目标必须是本群成员里的 bot: 群由父任务决定, 模型不能指定别的群(防跨群串数据)。
    Json::Value targetBot;
    string targetAgentId, targetBotKey;
    const vector<pair<string, string> > members = m_chat->spaceMembers(spaceId);
    for (size_t i = 0; i < members.size(); ++i)
    {
        if (members[i].first != "bot")
            continue;
        Json::Value bot;
        string aid, bid;
        if (!findBot(members[i].second, bot, aid, bid))
            continue;
        if (members[i].second == target || bot.get("name", bid).asString() == target)
        {
            targetBot = bot;
            targetAgentId = aid;
            targetBotKey = members[i].second;
            break;
        }
    }
    if (targetBotKey.empty())
    {
        fail("群里没有叫「" + target + "」的 bot");
        return;
    }
    const string targetName = targetBot.get("name", targetBotKey).asString();
    if (targetBotKey == fromBotKey)
    {
        fail("不能把任务派给自己");
        return;
    }
    if (m_cliLink->connOf(targetAgentId) == 0)
    {
        fail("「" + targetName + "」所在的 cli 不在线");
        return;
    }
    // 目标正忙(它在任何群里有 run): 不排队 —— 排队等于把派活插进它当前那轮, 语义会乱。
    for (auto &rk : m_chatRuns)
    {
        if (rk.second.botKey == targetBotKey)
        {
            fail("「" + targetName + "」正在忙，稍后再派或换一个 bot");
            return;
        }
    }
    {
        auto hit = m_chatBotHealth.find(channelId + "\x1f" + targetBotKey);
        if (hit != m_chatBotHealth.end() && hit->second.failed)
        {
            fail("「" + targetName + "」暂时无法服务：" + hit->second.reason);
            return;
        }
    }

    // 群里留痕(入库 + 广播): 刷新/切群都在, 事后能对上"谁把活给了谁"。
    JZChatMessage note;
    note.channelId = channelId;
    note.senderKind = "system";
    note.text = "「" + fromName + "」把一件事交给了「" + targetName + "」：" + clip(text, 120);
    long long noteSeq = 0;
    {
        string err;
        if (m_chat->addMessage(note, err))
        {
            noteSeq = note.seq;
            chatBroadcastChannel(channelId, "chat", messageJson(note));
        }
        else
            jzWarning().noquote() << "bot 派活留痕写库失败:" << err.c_str();
    }

    const string ctxId = chatContextIdFor(channelId, targetBotKey);
    const string chainTaskId = chatTaskIdFor(channelId, targetBotKey);

    // 群背景走 groupContext(system prompt), 用户消息只留这一轮的协作说明
    string prompt;
    prompt += "群里的另一个 bot「" + fromName + "」把一件事交给你（这是 bot 之间的协作，不是用户消息）。\n";
    prompt += "做完把结果直接写进回复（回复会显示在群聊里）；需要群内背景可以用 group_info：\n";
    prompt += text;

    Json::Value body(Json::objectValue);
    body["agentId"] = targetAgentId;
    body["bot"] = targetBotKey;
    body["botConfig"] = targetBot;
    {
        const string ws = botWorkspaceOf(targetAgentId, targetBot.get("dir", "").asString());
        if (!ws.empty())
            body["project"] = ws;
    }
    body["channelId"] = channelId;
    body["groupContext"] = chatGroupPreamble(channelId, targetBotKey);
    // 归属派活的 bot: 群聊日配额按"人"算, 子任务不该算到被 @ 的那个人头上
    body["submitter"] = fromBotKey;
    body["contextId"] = ctxId;
    body["origin"] = "chat";
    body["botKey"] = targetBotKey;
    body["taskTimeoutMs"] = 900000;
    body["lastMsgSeq"] = (Json::Int64)noteSeq;
    {
        Json::Value part(Json::objectValue);
        part["text"] = prompt;
        body["message"]["parts"].append(part);
    }
    if (!chainTaskId.empty())
        body["taskId"] = chainTaskId;   // 空闲链: 同一个 taskId 接着说

    Json::Value subAck;
    string error;
    int code = submitTask(body, nullptr, subAck, error, "chat", req.parentTaskId);
    if (code >= 400 && !chainTaskId.empty())
    {
        // 链在但 ctx 存档没了(清过 data/ctx): 退化成新任务, 别让派活卡死
        body.removeMember("taskId");
        code = submitTask(body, nullptr, subAck, error, "chat", req.parentTaskId);
    }
    if (code >= 400)
    {
        fail("派活失败: " + (error.empty() ? string("未知原因") : error));
        return;
    }
    const string childTaskId = subAck.get("id", "").asString();
    if (childTaskId.empty())
    {
        fail("派活失败（没有拿到任务 id）");
        return;
    }

    m_chatTaskIdCurrent[channelId + "\x1f" + targetBotKey] = childTaskId;
    {
        JZChatChannelState st;
        st.channelId = channelId;
        st.userId = targetBotKey;
        st.ctxId = ctxId;
        st.taskId = childTaskId;
        st.lastMsgSeq = noteSeq;
        st.updatedAt = (long long)JZDateTime::currentMSecsSinceEpoch();
        string base;
        int ep = 1;
        chatCtxParseEpoch(ctxId, base, ep);
        st.currentEpoch = ep;
        m_chat->upsertChannelState(st);
    }
    m_chatLastDispatchSeq[channelId + "\x1f" + targetBotKey] = noteSeq;

    ChatRun run;
    run.taskId = childTaskId;
    run.channelId = channelId;
    run.spaceId = spaceId;
    run.botKey = targetBotKey;
    run.agentId = targetAgentId;
    run.botName = targetName;
    run.startedAt = (long long)JZDateTime::currentMSecsSinceEpoch();
    m_chatRuns[childTaskId] = run;

    chatTyping(spaceId, channelId, targetBotKey, targetName, true);
    chatPushBotStates(spaceId);

    ack.ok = true;
    ack.taskId = childTaskId;
    ack.botName = targetName;
    m_cliLink->sendPack(conn, &ack);
    jzInfo().noquote().nospace() << "bot 派活: " << childTaskId << " " << fromBotKey << " -> "
                                 << targetBotKey << " (channel=" << channelId << ")";
}

// 子任务最终回复: 优先 artifacts(终态落的完整正文); 兜底从事件流拼(reply 事件是增量分片)。
std::string JZAgentHttpServer::chatTaskReplyText(const string &taskId) const
{
    const JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId);
    if (!r)
        return string();
    for (size_t i = 0; i < r->artifacts.size(); ++i)
    {
        Json::Value a;
        if (!parseJson(r->artifacts[i], a) || !a.isObject())
            continue;
        if (a.get("artifactId", "").asString() != "reply")
            continue;
        const Json::Value &parts = a["parts"];
        string text;
        if (parts.isArray())
        {
            for (Json::ArrayIndex k = 0; k < parts.size(); ++k)
                if (parts[k].isObject())
                    text += parts[k].get("text", "").asString();
        }
        if (!text.empty())
            return text;
    }
    string text;
    for (size_t i = 0; i < r->events.size(); ++i)
    {
        Json::Value ev;
        if (!parseJson(r->events[i], ev) || !ev.isObject())
            continue;
        if (ev.get("type", "").asString() != "reply")
            continue;
        const Json::Value &d = ev["data"];
        if (d.isObject())
            text += d.get("text", "").asString();
    }
    return text;
}

// 子任务到终态 -> 让父 bot 接着走一轮(recordContinue 追加到父任务, 消息回显到群聊)。
// 幂等: 同一个子任务只唤醒一次(它可能先后收到 end/fail 两条终态)。
void JZAgentHttpServer::chatWakeParent(const string &childTaskId)
{
    if (childTaskId.empty() || !m_chat)
        return;
    if (m_botCallWoken.count(childTaskId))
    {
        m_botCallWakes.erase(childTaskId);
        return;
    }
    JZAgentCliServer::TaskRecord *child = m_cliLink->findTask(childTaskId);
    if (!child || child->parentTaskId.empty())
        return;   // 不是派活产生的子任务
    const bool working = (child->state == "TASK_STATE_SUBMITTED" ||
                          child->state == "TASK_STATE_WORKING" ||
                          child->state == "TASK_STATE_INPUT_REQUIRED" ||
                          child->state == "TASK_STATE_AUTH_REQUIRED");
    if (working)
    {
        m_botCallWakes.erase(childTaskId);
        return;
    }

    JZAgentCliServer::TaskRecord *parent = m_cliLink->findTask(child->parentTaskId);
    if (!parent || !parent->billing.isObject())
    {
        m_botCallWoken.insert(childTaskId);
        m_botCallWakes.erase(childTaskId);
        return;
    }
    if (parent->state != "TASK_STATE_COMPLETED")
    {
        // 父任务被取消/失败/超时: 没有"接着干"的人了, 回执丢掉(任务记录里仍能追溯到)。
        m_botCallWoken.insert(childTaskId);
        m_botCallWakes.erase(childTaskId);
        jzInfo().noquote() << "子任务回执丢弃(父任务未正常完成):" << childTaskId;
        return;
    }
    const string channelId = parent->billing.get("channelId", "").asString();
    const string parentBotKey = parent->billing.get("botKey", "").asString();
    const string spaceId = chatSpaceOfChannel(channelId);
    if (channelId.empty() || parentBotKey.empty() || spaceId.empty())
    {
        m_botCallWoken.insert(childTaskId);
        m_botCallWakes.erase(childTaskId);
        return;
    }
    Json::Value bot;
    string aid, bid;
    if (!findBot(parentBotKey, bot, aid, bid))
    {
        m_botCallWoken.insert(childTaskId);
        m_botCallWakes.erase(childTaskId);
        return;
    }

    const bool ok = (child->state == "TASK_STATE_COMPLETED");
    string text = chatTaskReplyText(childTaskId);
    if (text.empty())
        text = ok ? "(它没有给出文字回复)"
                  : ("失败: " + (child->error.empty() ? string("未知原因") : child->error));
    if (text.size() > 8000)
        text = text.substr(0, 8000) + "\n…(已截断)";
    string childBotName = child->billing.isObject()
                              ? child->billing.get("botKey", "").asString()
                              : string();
    {
        Json::Value cbot;
        string caid, cbid;
        if (findBot(childBotName, cbot, caid, cbid))
            childBotName = cbot.get("name", childBotName).asString();
    }

    string prompt;
    prompt += "你交给「" + childBotName + "」的事已经结束（子任务 " + childTaskId + "，";
    prompt += ok ? "成功）。\n" : "失败）。\n";
    prompt += ok ? "它的回复是:\n" : "它的错误信息是:\n";
    prompt += text + "\n";
    prompt += "这是子任务的回执（不是用户在说话）。请据此继续：需要就在群里给用户一个交代，"
              "不要在群里整段复述它的回复，摘要即可；已经完成就正常收尾。";

    Json::Value body(Json::objectValue);
    body["agentId"] = aid;
    body["bot"] = bid;
    body["botConfig"] = bot;
    {
        const string ws = botWorkspaceOf(aid, bot.get("dir", "").asString());
        if (!ws.empty())
            body["project"] = ws;
    }
    body["channelId"] = channelId;
    // 父任务若是新建(而不是接着说), system prompt 也要带群背景; 接着说的轮次这个字段会被忽略
    body["groupContext"] = chatGroupPreamble(channelId, bid);
    body["submitter"] = parent->submitterId;
    body["contextId"] = parent->contextId;
    body["origin"] = "chat";
    body["botKey"] = parentBotKey;
    body["taskId"] = child->parentTaskId;
    body["wakeup"] = true;
    body["taskTimeoutMs"] = 900000;
    {
        Json::Value part(Json::objectValue);
        part["text"] = prompt;
        body["message"]["parts"].append(part);
    }

    Json::Value ack;
    string error;
    const int code = submitTask(body, nullptr, ack, error, "chat");
    if (code >= 400)
    {
        // 父 bot 可能还在收尾(子任务秒级完成): 5s 巡检重试, 最多约 1 分钟
        BotWakeup &w = m_botCallWakes[childTaskId];
        if (++w.tries <= 20)
        {
            w.nextMs = (long long)JZDateTime::currentMSecsSinceEpoch() + 3000;
            return;
        }
        m_botCallWakes.erase(childTaskId);
        m_botCallWoken.insert(childTaskId);
        jzWarning().noquote() << "子任务回执送不回父 bot:" << childTaskId << " " << error.c_str();
        return;
    }
    m_botCallWakes.erase(childTaskId);
    m_botCallWoken.insert(childTaskId);

    // 父 bot 这一轮回复同样要回显到群聊: 和派活时一样建 ChatRun
    ChatRun run;
    run.taskId = child->parentTaskId;
    run.channelId = channelId;
    run.spaceId = spaceId;
    run.botKey = parentBotKey;
    run.agentId = aid;
    run.botName = bot.get("name", parentBotKey).asString();
    run.startedAt = (long long)JZDateTime::currentMSecsSinceEpoch();
    m_chatRuns[child->parentTaskId] = run;

    chatTyping(spaceId, channelId, parentBotKey, run.botName, true);
    chatPushBotStates(spaceId);
    jzInfo().noquote().nospace() << "子任务回执 -> 父 bot: " << childTaskId << " -> "
                                 << child->parentTaskId;
}

void JZAgentHttpServer::chatRetryBotWakes()
{
    if (m_botCallWakes.empty())
        return;
    const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
    vector<string> due;
    for (auto &kv : m_botCallWakes)
        if (kv.second.nextMs <= now)
            due.push_back(kv.first);
    for (size_t i = 0; i < due.size(); ++i)
        chatWakeParent(due[i]);   // 内部再判状态/重建 body, 失败自己续期
}

// cli 回传的插队未命中: 该任务已不在跑(竞态窗口, 任务结束/未开始)。消息不丢弃 ——
// 若 server 端任务还在跑(终态未到)先缓存, 任务终态后由 taskEnd/recordFail 补 recordContinue。
void JZAgentHttpServer::onHubTaskInputMiss(const string &taskId, const string &text)
{
    if (taskId.empty() || text.empty())
        return;
    JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId);
    if (!r)
        return;
    const bool working = (r->state == "TASK_STATE_SUBMITTED" || r->state == "TASK_STATE_WORKING" ||
                          r->state == "TASK_STATE_INPUT_REQUIRED" || r->state == "TASK_STATE_AUTH_REQUIRED");
    if (working || m_cliLink->runningTasks().count(taskId) > 0)
    {
        m_missInputs[taskId].push_back(text);   // 等终态再补
        return;
    }
    flushTaskMissInputs(taskId, text);          // 已空闲: 立即补
}

// 把漏掉的插队消息补成一次 recordContinue(同一 taskId 接着追加轮次)。
// 终态后批量调用(taskEnd/recordFail); 空闲时按单条调用。
void JZAgentHttpServer::flushTaskMissInputs(const string &taskId, const string &onlyText)
{
    JZAgentCliServer::TaskRecord *r = m_cliLink->findTask(taskId);
    if (!r)
        return;
    const string botKey = r->billing.isObject() ? r->billing.get("botKey", "").asString() : "";
    string botId;
    const size_t hash = botKey.find('#');
    botId = hash != string::npos ? botKey.substr(hash + 1) : botKey;
    if (botId.empty())
        botId = r->agentId;

    vector<string> texts;
    if (!onlyText.empty())
        texts.push_back(onlyText);
    else
    {
        auto it = m_missInputs.find(taskId);
        if (it != m_missInputs.end())
        {
            texts = it->second;
            m_missInputs.erase(it);
        }
    }
    for (const auto &text : texts)
    {
        Json::Value body(Json::objectValue);
        body["agentId"] = r->agentId;
        body["bot"] = botId;
        body["taskId"] = taskId;
        body["contextId"] = r->contextId;
        body["submitter"] = r->submitterId;
        body["taskTimeoutMs"] = 900000;
        Json::Value part(Json::objectValue);
        part["text"] = text;
        body["message"]["parts"].append(part);
        Json::Value ack;
        string error;
        const int code = submitTask(body, nullptr, ack, error, "chat");
        if (code >= 400)
        {
            // 提交失败(如任务又被占用): 批量路径放回缓存不丢
            if (onlyText.empty())
                m_missInputs[taskId].push_back(text);
            jzWarning().noquote().nospace() << "插队消息补提交失败(" << taskId << "): " << error;
        }
    }
}

// ---------------------------------------------------------------------------
// 体验页: /site/<agentId>/<botId>/<path>
//   同源静态, 响应头强制 CSP sandbox —— 页面跑在不透明源里, 读不到 cookie,
//   也拿不到 /api/* 的响应(跨源且无 CORS)。这是不开独立端口的唯一理由。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onSiteFile(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        // 体验页本身也要求登录: 它可能包含内部产品设计稿。
        // 这是页面不是 API, 直接 302 到 /login(带 next 回跳), 不扔一个 401 纯文本给用户。
        redirectToLogin(client, req);
        return;
    }

    string rest = req.path();
    if (rest.compare(0, 6, "/site/") == 0)
        rest = rest.substr(6);
    // 路径: /site/<botUserId>/<rel>。bot 就是 users 一行, 换 cli 不用改链接。
    const size_t p1 = rest.find('/');
    if (p1 == string::npos)
    {
        respondText(client, req, 404, "路径不完整");
        return;
    }
    const string botUserId = rest.substr(0, p1);
    string rel = rest.substr(p1 + 1);
    if (rel.empty())
        rel = "index.html";

    // bot 的目录 = agent rootDir + bots[].dir
    Json::Value bot;
    string agentId, bid;
    if (!findBot(botUserId, bot, agentId, bid))
    {
        respondText(client, req, 404, "bot 不存在");
        return;
    }
    string agentRoot;
    const uint64_t conn = m_cliLink->connOf(agentId);
    const JZCliServerOnlineAgent *o = conn ? m_cliLink->agentOf(conn) : nullptr;
    if (o)
        agentRoot = o->rootDir;
    if (agentRoot.empty())
    {
        auto ki = m_known.find(agentId);
        if (ki != m_known.end())
            agentRoot = ki->second.rootDir;
    }
    if (agentRoot.empty())
    {
        respondText(client, req, 503, "agent 不在线且没有历史目录记录");
        return;
    }

    string base = agentRoot;
    const string bdir = bot.get("dir", "").asString();
    if (!bdir.empty())
        base += "/" + bdir;
    const string full = codeNormalizePath(base + "/" + rel);
    const string normalizedBase = codeNormalizePath(base);

    // 目录穿越/符号链接: 规范化之后必须仍在 bot 目录之内
    if (full.size() <= normalizedBase.size() ||
        full.compare(0, normalizedBase.size(), normalizedBase) != 0)
    {
        respondText(client, req, 403, "路径越界");
        return;
    }

    ifstream ifs(full.c_str(), ios::binary);
    if (!ifs)
    {
        respondText(client, req, 404, "文件不存在: " + rel);
        return;
    }
    stringstream ss;
    ss << ifs.rdbuf();
    const string data = ss.str();

    string ctype = "text/html; charset=utf-8";
    auto endsWith = [](const string &v, const char *suffix)
    {
        const size_t n = strlen(suffix);
        return v.size() >= n && v.compare(v.size() - n, n, suffix) == 0;
    };
    if (endsWith(full, ".js")) ctype = "text/javascript; charset=utf-8";
    else if (endsWith(full, ".css")) ctype = "text/css; charset=utf-8";
    else if (endsWith(full, ".json")) ctype = "application/json; charset=utf-8";
    else if (endsWith(full, ".png")) ctype = "image/png";
    else if (endsWith(full, ".jpg") || endsWith(full, ".jpeg")) ctype = "image/jpeg";
    else if (endsWith(full, ".svg")) ctype = "image/svg+xml";
    else if (endsWith(full, ".gif")) ctype = "image/gif";
    else if (endsWith(full, ".webp")) ctype = "image/webp";

    JZHttpRespone resp;
    resp.setStatusCode(200);
    resp.setContentType(ctype);
    resp.setBody(data);
    resp.setHeader("Cache-Control", "no-cache");
    // ⚠ 硬门: 没有这一行, agent 产出的任意 HTML 就能以同源身份调 /api/*,
    //   等于把管理接口交给一个模型生成的文件。allow-scripts 保留以便交互稿能跑。
    resp.setHeader("Content-Security-Policy",
                   "sandbox allow-scripts allow-forms allow-popups; "
                   "default-src 'self' data: blob: 'unsafe-inline' 'unsafe-eval'; "
                   "img-src 'self' data: blob: https: http:; "
                   "style-src 'self' data: 'unsafe-inline'; "
                   "font-src 'self' data: https: http:;");
    resp.setHeader("X-Content-Type-Options", "nosniff");
    client->response(resp, req);
}

// ---------------------------------------------------------------------------
// 群聊里的 HTML 预览卡片已经取消(不再向页面注入尺寸探针):
// 聊天不支持渲染 HTML(用户明确要求)。/space/*.html 仍然能下载/打开,
// 但它就是一个普通文件链接, 而不是嵌在消息流里的 iframe。
// 对应地, 这里也不再向 HTML 响应里插任何脚本。
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 群文件空间: /space/<channelId>/<space>/<name>
//   产物由 bot 经 FileTrans 推到 server 侧 <dataDir>/spaces, 这里只做
//   鉴权 + 读取。权限: 登录 + 该群成员或 admin; HTML 保留 CSP sandbox,
//   其它文件 Content-Disposition attachment 下载。
// ---------------------------------------------------------------------------
void JZAgentHttpServer::onSpaceFile(JZHttpServerClient *client, const JZHttpRequest &req)
{
    const JZChatSession s = sessionOf(req);
    if (!s.valid)
    {
        redirectToLogin(client, req);
        return;
    }

    string rest = req.path();
    if (rest.compare(0, 7, "/space/") == 0)
        rest = rest.substr(7);
    // 任务文件区的 channelId 本身带一个斜杠("task/<taskId>"): 先把它整段取出来,
    // 否则 "task" 会被当成 channelId、"<taskId>" 被当成 space 名。
    const size_t taskAt = rest.compare(0, strlen(kChatTaskSpacePrefix), kChatTaskSpacePrefix);
    string channelId, sub;
    if (taskAt == 0)
    {
        const size_t p = rest.find('/', strlen(kChatTaskSpacePrefix));
        if (p == string::npos)
        {
            respondText(client, req, 404, "路径不完整");
            return;
        }
        channelId = rest.substr(0, p);            // "task/<taskId>"
        sub = rest.substr(p + 1);
    }
    else
    {
        const size_t p1 = rest.find('/');
        if (p1 == string::npos)
        {
            respondText(client, req, 404, "路径不完整");
            return;
        }
        channelId = rest.substr(0, p1);
        sub = rest.substr(p1 + 1);
    }
    if (channelId.empty() || sub.empty())
    {
        respondText(client, req, 404, "路径不完整");
        return;
    }

    // 群成员 / 管理员才能下载(与聊天可见性同一套判定); 公共空间("public")登录即可;
    // 任务文件区("task/<taskId>")只有发起者或 admin(见 chatCanSeeSpace)。
    string spaceId;
    if (!chatCanSeeSpace(s, channelId, spaceId))
    {
        respondText(client, req, 403,
                    channelId == kChatPublicSpaceId
                        ? "没有权限下载公共空间文件(先登录)"
                        : (channelId.compare(0, strlen(kChatTaskSpacePrefix), kChatTaskSpacePrefix) == 0
                            ? "没有权限下载该任务的产物(仅发起者或管理员)"
                            : "没有权限下载该群文件(仅群成员或管理员)"));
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
    const string base = m_cliLink ? m_cliLink->spaceRootDir() : string();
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
    // 播放器(<audio>/<video>)要靠这个才能拖进度条 / 边下边播 —— 否则整段一次拉完,
    // 拖动时要么不生效要么重下整个文件。逻辑与 JZHttpStaticFiles 的 parseRange 同口径
    // (只支持单范围, 多范围回退成完整 200)。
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
        // HTML 不在聊天里预览(已取消卡片), 但直接打开它仍然是一个页面 ——
        // 所以 sandbox / nosniff 这套硬门保留(命中就不能让它以同源身份跑脚本)。
        client->response(resp, req);
        return;
    }
    if (isSvg)
    {
        // SVG 也是完整 XML 文档: 直接打开时 <script>/onload 会在本站 origin 执行。
        // 跟 HTML 预览一样用 sandbox 隔成 opaque origin, 但不给 allow-scripts,
        // 并显式 script-src 'none' —— 保留内联预览, 脚本彻底不跑。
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
    // (它们本来的 disposition 是 attachment —— 那会让 <video> 只能整段下完再播)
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
    // 与 JZHttpStaticFiles::parseRange 同口径: 只支持单范围, 多范围/格式怪的一律回完整 200
    // (回 416 会让播放器误判放弃)。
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
            resp.setHeader("Content-Range", "bytes */" + std::to_string(total));
            resp.setBody(string());
            client->response(resp, req);
            return;
        }
        if (rc == 1)
        {
            resp.setStatusCode(206);
            resp.setHeader("Content-Range", "bytes " + std::to_string(rstart) + "-" +
                                               std::to_string(rend) + "/" + std::to_string(total));
            resp.setBody(data.substr((size_t)rstart, (size_t)(rend - rstart + 1)));
        }
    }
    client->response(resp, req);
}

// ---------------------------------------------------------------------------
// 定时任务(群聊 × bot)
//
// 设计取舍(与 doc/数据流字典.md §0.8 对齐, 但定义放 chat.db.schedules 而不是
// tasks.schedule_json):
//   · 任务记录是"一次执行"的历史, 会被裁剪/删除; 定时任务定义是长期配置, 必须独立存,
//     否则删一次任务记录就把计划弄丢了。挂在 chat.db 是因为它属于"群 + bot"这个协作域。
//   · 触发不走新链路: 到点后按群聊派活的同一套语义 submitTask(origin='schedule'),
//     回复经 ChatRun 回发到原群 —— 群里看到的就是 bot 定时发了一条消息。
//   · 计划用简化版 rrule(spec_json): once / interval / daily / weekly。够用且不用引 cron 解析。
//
// 一次触发的完整顺序:
//   先算下次触发并落库 → 校验(bot/群/在线/失败态/正忙) → 失败只记 last_error 并跳过
//   → 写一条 system 消息(群里能看到触发点) → 以 origin='schedule' 提交
//   → 成功建 ChatRun(回复落群) / 失败记错误并广播系统提示
//
// ⚠ 先落 nextRun 再派活: 派活失败/agent 离线时也不能让这条计划每 5s 命中一次。
// ---------------------------------------------------------------------------

static string scheduleTitleOf(const JZChatSchedule &s)
{
    if (!str_trimmed(s.title).empty())
        return str_trimmed(s.title);
    return str_utf8_truncate(str_trimmed(s.prompt), 24);
}

long long JZAgentHttpServer::nextScheduleRunMs(const std::string &specJson, long long fromMs,
                                               std::string &error)
{
    error.clear();
    Json::Value spec;
    if (!parseJson(specJson, spec) || !spec.isObject())
    {
        error = "计划必须是 JSON 对象";
        return 0;
    }
    const string kind = spec.get("kind", "").asString();
    const JZDateTime from = JZDateTime::fromMSecsSinceEpoch(fromMs);

    if (kind == "interval")
    {
        int mins = spec.get("minutes", 0).asInt();
        if (mins < 1)
            mins = 1;
        if (mins > 7 * 24 * 60)
            mins = 7 * 24 * 60;      // 上限一周: 再长直接改用 daily/weekly
        return fromMs + (long long)mins * 60 * 1000;
    }

    if (kind == "daily" || kind == "weekly")
    {
        const int hour = spec.get("hour", 9).asInt();
        const int minute = spec.get("minute", 0).asInt();
        if (hour < 0 || hour > 23 || minute < 0 || minute > 59)
        {
            error = "hour 必须 0..23, minute 必须 0..59";
            return 0;
        }
        // 今天的目标时刻; <= from 就往后挪(日任务 +1 天, 周任务找下一个同日)
        JZDateTime cand(from.year(), from.month(), from.day(), hour, minute, 0);
        long long ms = cand.toMSecsSinceEpoch();
        if (kind == "daily")
            return ms > fromMs ? ms : cand.addDays(1).toMSecsSinceEpoch();

        const int weekday = spec.get("weekday", 1).asInt();   // 0=周日 … 6=周六(tm_wday 同口径)
        if (weekday < 0 || weekday > 6)
        {
            error = "weekday 必须 0..6(0=周日)";
            return 0;
        }
        int days = (weekday - from.weekDay() + 7) % 7;
        if (days == 0 && ms <= fromMs)
            days = 7;
        return days > 0 ? cand.addDays(days).toMSecsSinceEpoch() : ms;
    }

    if (kind == "once")
    {
        const long long atMs = (long long)spec.get("atMs", (Json::Int64)0).asInt64();
        if (atMs <= 0)
        {
            error = "once 缺少 atMs(epoch 毫秒)";
            return 0;
        }
        if (atMs <= fromMs)
        {
            error = "一次性任务的时间已过";
            return 0;
        }
        return atMs;
    }

    error = "kind 只支持 once / interval / daily / weekly";
    return 0;
}

Json::Value JZAgentHttpServer::scheduleJson(const JZChatSchedule &s) const
{
    Json::Value o(Json::objectValue);
    o["id"] = s.id;
    o["channelId"] = s.channelId;
    JZChatChannel ch;
    o["channelName"] = (m_chat && m_chat->findChannel(s.channelId, ch)) ? ch.name : s.channelId;
    o["userId"] = s.userId;
    Json::Value bot;
    string agentId, botId;
    const bool found = findBot(s.userId, bot, agentId, botId);
    o["botName"] = found ? bot.get("name", s.userId).asString() : s.userId;
    o["agentId"] = found ? agentId : string();
    o["agentOnline"] = found && m_cliLink && m_cliLink->connOf(agentId) != 0;
    o["title"] = s.title;
    o["prompt"] = s.prompt;
    Json::Value spec;
    o["spec"] = parseJson(s.specJson, spec) ? spec : Json::Value();
    o["nextRunMs"] = (Json::Int64)s.nextRunMs;
    o["enabled"] = s.enabled;
    o["createdBy"] = s.createdBy;
    o["createdAt"] = (Json::Int64)s.createdAt;
    o["lastRunMs"] = (Json::Int64)s.lastRunMs;
    o["lastTaskId"] = s.lastTaskId;
    o["lastError"] = s.lastError;
    o["runCount"] = s.runCount;
    return o;
}

void JZAgentHttpServer::runDueSchedules()
{
    if (!m_chat || !m_cliLink)
        return;
    const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();
    // 一次最多 8 条: 服务停机一天后重启, 不能一口气把几十条计划全补跑一遍。
    vector<JZChatSchedule> due = m_chat->listDueSchedules(now, 8);
    for (size_t i = 0; i < due.size(); ++i)
        fireSchedule(due[i], now);
}

void JZAgentHttpServer::fireSchedule(JZChatSchedule &sch, long long nowMs)
{
    Json::Value spec;
    if (!parseJson(sch.specJson, spec) || !spec.isObject())
    {
        m_chat->setScheduleEnabled(sch.id, false);
        m_chat->markScheduleRun(sch.id, nowMs, 0, string(), "计划格式非法, 已自动停用");
        jzWarning() << "定时任务计划非法, 已停用:" << sch.id.c_str();
        return;
    }
    const string kind = spec.get("kind", "").asString();
    const bool once = (kind == "once");

    // 先算下次触发(一次性任务跑完即 nextRun=0); 后面任何一次跳过都写这一份。
    string specError;
    const long long nextRun = once ? 0 : nextScheduleRunMs(sch.specJson, nowMs, specError);
    if (!once && nextRun <= 0)
    {
        m_chat->setScheduleEnabled(sch.id, false);
        m_chat->markScheduleRun(sch.id, nowMs, 0, string(),
                                specError.empty() ? string("计划已失效") : specError);
        jzWarning().noquote() << "定时任务计划失效, 已停用: " << sch.id << " " << specError.c_str();
        return;
    }

    auto skip = [&](const string &why)
    {
        m_chat->markScheduleRun(sch.id, nowMs, nextRun, string(), why);
        if (once)
            m_chat->setScheduleEnabled(sch.id, false);   // 一次性任务错过就不再补
        jzInfo().noquote() << "定时任务跳过(" << why.c_str() << "): " << sch.id.c_str();
    };

    JZChatBot b;
    if (!m_chat->findBot(sch.userId, b) || !b.enabled)
    {
        skip("bot 已删除或停用");
        return;
    }
    JZChatChannel ch;
    if (!m_chat->findChannel(sch.channelId, ch))
    {
        skip("群已删除");
        return;
    }
    const string spaceId = ch.spaceId;
    if (spaceId.empty())
    {
        skip("群空间不存在");
        return;
    }
    if (m_cliLink->connOf(b.agentId) == 0)
    {
        skip("所属 cli 不在线");
        return;
    }

    // 失败态(上下文压缩失败等)下不派活: 与群里 @bot 同一口径, 等管理员在后台恢复。
    auto hit = m_chatBotHealth.find(sch.channelId + "\x1f" + sch.userId);
    if (hit != m_chatBotHealth.end() && hit->second.failed)
    {
        skip("bot 处于失败态, 待管理员恢复");
        return;
    }

    const string key = sch.channelId + "\x1f" + sch.userId;
    const string chainTaskId = chatTaskIdFor(sch.channelId, sch.userId);
    if (!chainTaskId.empty())
    {
        JZAgentCliServer::TaskRecord *rec = m_cliLink->findTask(chainTaskId);
        const bool busy = rec && (rec->state == "TASK_STATE_SUBMITTED" ||
                                  rec->state == "TASK_STATE_WORKING" ||
                                  rec->state == "TASK_STATE_INPUT_REQUIRED" ||
                                  rec->state == "TASK_STATE_AUTH_REQUIRED");
        if (busy)
        {
            skip("bot 正在忙, 本次跳过");
            return;
        }
    }

    const string title = scheduleTitleOf(sch);
    const string ctxId = chatContextIdFor(sch.channelId, sch.userId);

    // 触发留痕: 群里先落一条系统消息, bot 的回复不会凭空出现。
    {
        JZChatMessage note;
        note.channelId = sch.channelId;
        note.senderKind = "system";
        note.senderId = "schedule";
        note.senderName = "定时任务";
        note.text = "⏰ 定时任务「" + title + "」触发";
        string err;
        if (m_chat->addMessage(note, err))
            chatBroadcastChannel(sch.channelId, "chat", messageJson(note));
    }

    // 群背景走 groupContext(system prompt), 与 @bot 派活/bot 互派同一口径;
    // 用户消息只放这一次触发要它做的事。
    string prompt;
    prompt += "【定时任务「" + title + "」自动触发】这一轮不是用户在说话，是定时计划到点自动执行的。\n";
    prompt += "请完成下面这件事，结果直接作为回复发在本群（群成员会看到）：\n";
    prompt += sch.prompt;

    Json::Value body(Json::objectValue);
    body["agentId"] = b.agentId;
    body["bot"] = b.userId;                 // cli 按 users.id 认人
    body["botConfig"] = botJsonOf(b);       // 定义以 server 的 bots 表为准
    {
        const string ws = botWorkspaceOf(b.agentId, botDirOf(b));
        if (!ws.empty())
            body["project"] = ws;
    }
    body["channelId"] = sch.channelId;
    body["groupContext"] = chatGroupPreamble(sch.channelId, b.userId);
    body["submitter"] = sch.createdBy;      // 计费/追溯记在计划创建人头上
    body["contextId"] = ctxId;
    body["origin"] = "schedule";
    body["botKey"] = sch.userId;
    // prompt 已经是写给 bot 的完整说明: 不再套"某人正在群里说话"那层背景
    // (chatContextualPrompt 见 wakeup 直接返回空; 复用 bot 互派的同一标志)。
    body["wakeup"] = true;
    body["taskTimeoutMs"] = 900000;
    if (!chainTaskId.empty())
        body["taskId"] = chainTaskId;       // 空闲: 接着这条群聊任务链走(上下文连续)
    {
        Json::Value part(Json::objectValue);
        part["text"] = prompt;
        body["message"]["parts"].append(part);
    }

    Json::Value ack;
    string error;
    const int code = submitTask(body, nullptr, ack, error, "schedule");
    if (code >= 400)
    {
        m_chat->markScheduleRun(sch.id, nowMs, nextRun, string(), error);
        if (once)
            m_chat->setScheduleEnabled(sch.id, false);
        Json::Value sys;
        sys["channelId"] = sch.channelId;
        sys["text"] = "定时任务「" + title + "」派活失败: " + error;
        chatBroadcastChannel(sch.channelId, "chat_system", sys);
        jzWarning().noquote() << "定时任务派活失败: " << sch.id << " " << error.c_str();
        return;
    }

    const string taskId = ack.get("id", "").asString();
    m_chatTaskIdCurrent[key] = taskId;
    if (m_chat)
    {
        JZChatChannelState st;
        st.channelId = sch.channelId;
        st.userId = sch.userId;
        st.ctxId = ctxId;
        st.taskId = taskId;
        st.lastMsgSeq = chatLastDispatchSeq(sch.channelId, sch.userId);
        st.updatedAt = (long long)JZDateTime::currentMSecsSinceEpoch();
        string base;
        int ep = 1;
        chatCtxParseEpoch(ctxId, base, ep);
        st.currentEpoch = ep;
        m_chat->upsertChannelState(st);
    }

    // 这一轮回复同样要回显到群聊: 与派活时一样建 ChatRun。
    ChatRun run;
    run.taskId = taskId;
    run.channelId = sch.channelId;
    run.spaceId = spaceId;
    run.botKey = sch.userId;
    run.agentId = b.agentId;
    run.botName = b.name;
    run.startedAt = (long long)JZDateTime::currentMSecsSinceEpoch();
    m_chatRuns[taskId] = run;

    chatTyping(spaceId, sch.channelId, sch.userId, run.botName, true);
    chatPushBotStates(spaceId);
    m_chat->markScheduleRun(sch.id, nowMs, nextRun, taskId, string());
    // 一次性任务跑完即收尾: next_run=0 本来就不会再命中, 但把 enabled 也置 0 才能让
    // 列表/接口一眼看出"这条已经结束", 而不是永远挂着一个"启用"的空计划。
    if (once)
        m_chat->setScheduleEnabled(sch.id, false);
    jzInfo().noquote().nospace() << "定时任务触发: " << sch.id << " \"" << title.c_str()
                                 << "\" -> " << taskId << " (" << b.agentId.c_str() << ")";
}

void JZAgentHttpServer::onApiAdminSchedules(JZHttpServerClient *client, const JZHttpRequest &req)
{
    if (!adminGuard(client, req))
        return;
    if (!m_chat)
    {
        respondJson(client, req, 503, Json::Value("聊天库未打开"));
        return;
    }

    if (req.methodString() == "GET")
    {
        vector<JZChatSchedule> list = m_chat->listSchedules(req.queryParam("channelId"));
        Json::Value arr(Json::arrayValue);
        for (size_t i = 0; i < list.size(); ++i)
            arr.append(scheduleJson(list[i]));
        Json::Value j(Json::objectValue);
        j["schedules"] = arr;
        respondJson(client, req, 200, j);
        return;
    }

    if (!requirePost(client, req))
        return;
    Json::Value body;
    if (!parseJson(bodyText(req), body) || !body.isObject())
    {
        respondJson(client, req, 400, Json::Value("请求体必须是 JSON"));
        return;
    }
    const string action = body.get("action", "").asString();
    const string id = body.get("id", "").asString();

    if (action == "delete")
    {
        if (id.empty() || !m_chat->deleteSchedule(id))
        {
            respondJson(client, req, 404, Json::Value("定时任务不存在"));
            return;
        }
        Json::Value j(Json::objectValue);
        j["ok"] = true;
        respondJson(client, req, 200, j);
        return;
    }

    if (action == "toggle")
    {
        JZChatSchedule s;
        if (!m_chat->findSchedule(id, s))
        {
            respondJson(client, req, 404, Json::Value("定时任务不存在"));
            return;
        }
        const bool enabled = body.get("enabled", !s.enabled).asBool();
        // 停用再启用: 到点时刻若已过去, 从"现在"重新算一次, 避免一启用就补跑旧时刻。
        if (enabled && s.nextRunMs > 0 &&
            s.nextRunMs <= (long long)JZDateTime::currentMSecsSinceEpoch())
        {
            string err;
            const long long next =
                nextScheduleRunMs(s.specJson, JZDateTime::currentMSecsSinceEpoch(), err);
            s.nextRunMs = next > 0 ? next : 0;
            m_chat->updateSchedule(s);
        }
        m_chat->setScheduleEnabled(id, enabled);
        m_chat->findSchedule(id, s);
        Json::Value j(Json::objectValue);
        j["ok"] = true;
        j["schedule"] = scheduleJson(s);
        respondJson(client, req, 200, j);
        return;
    }

    if (action == "run")
    {
        JZChatSchedule s;
        if (!m_chat->findSchedule(id, s))
        {
            respondJson(client, req, 404, Json::Value("定时任务不存在"));
            return;
        }
        // "立即执行" = 把下次触发时刻改成现在, 交给 5s 巡检走同一条触发路径
        // (不在这里直接派活: 校验/失败处理/留痕只有一份)。
        s.nextRunMs = (long long)JZDateTime::currentMSecsSinceEpoch();
        s.enabled = true;
        m_chat->updateSchedule(s);
        Json::Value j(Json::objectValue);
        j["ok"] = true;
        j["schedule"] = scheduleJson(s);
        respondJson(client, req, 200, j);
        return;
    }

    JZChatSchedule s;
    if (action == "update")
    {
        if (id.empty() || !m_chat->findSchedule(id, s))
        {
            respondJson(client, req, 404, Json::Value("定时任务不存在"));
            return;
        }
    }
    else
    {
        s.createdBy = sessionOf(req).userId;   // 缺省 action = 新建
        s.enabled = true;
    }

    if (body.isMember("channelId"))
        s.channelId = body["channelId"].asString();
    if (body.isMember("userId"))
        s.userId = body["userId"].asString();
    if (body.isMember("title"))
        s.title = body["title"].asString();
    if (body.isMember("prompt"))
        s.prompt = body["prompt"].asString();
    if (body.isMember("enabled"))
        s.enabled = body["enabled"].asBool();

    s.prompt = str_utf8_truncate(str_trimmed(s.prompt), 4000);
    if (s.channelId.empty() || s.userId.empty() || s.prompt.empty())
    {
        respondJson(client, req, 400, Json::Value("channelId / userId / prompt 都不能为空"));
        return;
    }

    JZChatChannel ch;
    if (!m_chat->findChannel(s.channelId, ch))
    {
        respondJson(client, req, 404, Json::Value("群聊不存在"));
        return;
    }
    JZChatBot bot;
    if (!m_chat->findBot(s.userId, bot) || !bot.enabled)
    {
        respondJson(client, req, 400, Json::Value("bot 不存在或已停用"));
        return;
    }
    // 注意不能用 isSpaceMember(): 它按 kind='user' 过滤, bot 在 space_members 里是 kind='bot'。
    // 这里要的是"这个 bot(userId) 在这个群的空间成员里", 人和 bot 一视同仁按 user_id 比。
    bool inSpace = false;
    {
        vector<pair<string, string> > ms = m_chat->spaceMembers(ch.spaceId);
        for (size_t i = 0; i < ms.size(); ++i)
            if (ms[i].second == s.userId)
            {
                inSpace = true;
                break;
            }
    }
    if (!inSpace)
    {
        respondJson(client, req, 400, Json::Value("这个 bot 不在该群里, 先把它加进群成员"));
        return;
    }

    Json::Value spec = body["spec"];
    if (!spec.isObject())
    {
        respondJson(client, req, 400, Json::Value("缺少 spec(计划)"));
        return;
    }
    string specError;
    const long long next = nextScheduleRunMs(jsonLine(spec),
                                             (long long)JZDateTime::currentMSecsSinceEpoch(),
                                             specError);
    if (next <= 0)
    {
        respondJson(client, req, 400, Json::Value(specError.empty() ? "计划无效" : specError));
        return;
    }
    s.specJson = jsonLine(spec);
    s.nextRunMs = next;
    s.lastError.clear();

    bool ok = false;
    if (action == "update")
        ok = m_chat->updateSchedule(s);
    else
    {
        const string newId = m_chat->createSchedule(s);
        ok = !newId.empty();
        if (ok)
            s.id = newId;
    }
    if (!ok)
    {
        respondJson(client, req, 500, Json::Value("保存失败"));
        return;
    }
    if (!s.id.empty())
        m_chat->findSchedule(s.id, s);   // 取回落库后的完整记录(含自动生成的时间/id)

    Json::Value j(Json::objectValue);
    j["ok"] = true;
    j["schedule"] = scheduleJson(s);
    respondJson(client, req, 200, j);
    jzInfo().noquote().nospace() << "定时任务保存: " << s.id << " channel=" << s.channelId
                                 << " bot=" << s.userId;
}
