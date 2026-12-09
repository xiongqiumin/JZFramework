#include "JZAgentCli.h"

#include "JZByteArray.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZFileInfo.h"
#include "JZCliConfigIO.h"            // jzCliGlobalSkillsDir
#include "JZNetworkAccessManager.h"   // 联网工具共享的访问管理器(+ JZProxyConfig)
#include "JZPlatform.h"
#include "JZProcess.h"       // 验证命令的异步执行(超时/进程树收尾)
#include "JZStd.h"           // str_toLower / str_trimmed
#include "JZVirtualTerminal.h"
#include "JZFileOps.h"          // 远端文件操作(管理台文件树): 与本机 /api/fs 同一份实现
#include "json/json.h"
#include "JZLog.h"              // JZLogManager / LogModule_Agent / LOG_INFO
#include "JZUtf8Iterator.h"     // 验证输出按字符(码点)截断, 不切坏多字节字符

#include <algorithm>            // std::min(日志摘要里取首行片段)
#include <cstdio>               // snprintf(SSE chunked 长度前缀)
#include <fstream>              // 网页页面从磁盘读
#include <memory>               // shared_ptr(异步回包的状态)
#include <sstream>
#include <string>

// 回合诊断日志: 把工具调用 / 思考 / 回复 / 输入 记进独立的 Agent 日志模块(模块 id = LogModule_Agent)。
// 该模块不走 Console, 只有配置 logFile 才落盘到 <logFile目录>/Agent.log, 没配就不打印。
//
// 精简口径(骨架优先, 大文本只留摘要): 日志是给人**排查流程**看的, 不是模型上下文的备份 ——
//   * 工具行: "<工具> args=<简写> => ok/fail <结果摘要>"。长结果一律折叠(只留头 + 尾 + 总长),
//     read_file 成功更进一步只记大小(整份文件内容对排查没意义, 要看直接看文件)。
//   * think/reply/input: 只记"单行摘要"(标签 + 字节数 + 首行片段), 不写全文 —— 长思考/长回复
//     整段落盘会把日志刷成几万行, 真正要复读全文看的是对话历史 / 网页事件流, 不是日志。
namespace {
const int kToolResultBytes = 300;   // 工具结果摘要里保留的字节数(超出折叠成 头…尾)
const int kTextPreviewBytes = 200;  // think/reply/input 摘要里保留的首行字节数

// 单行化: 换行/制表符折叠成空格, 便于日志一条占一行
std::string logOneLine(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s)
        out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
    return out;
}

// UTF-8 边界工具: 日志与验证输出都可能是中文/多字节, 按**字节** substr 会把一个字切成
// 半个(日志里表现为结尾一个乱码字符)。统一走框架的 JZUtf8Iterator(码点迭代 + byteIndex):
//   utf8CutAtByteLimit  = 按字节上限取前缀, 落点对齐到码点边界
//   utf8TailAtByteLimit = 按字节上限取后缀, 起点对齐到码点边界
//   utf8CountChars / utf8CutAtChar / utf8TailAtChar = 按码点个数取(验证输出用)
// 第 n 个码点的字节起始下标(不足 n 个码点则返回全长)
static int utf8CharByteOffset(const std::string &s, size_t chars)
{
    JZUtf8Iterator it(s);
    int n = 0;
    while (it.isValid() && (size_t)n < chars)
    {
        ++it;
        n++;
    }
    return it.byteIndex();
}

static size_t utf8CountChars(const std::string &s)
{
    return (size_t)JZUtf8Iterator::countCodepoints(s);
}

static std::string utf8CutAtChar(const std::string &s, size_t chars)
{
    return s.substr(0, (size_t)utf8CharByteOffset(s, chars));
}

// 按**字节上限**截断, 但落点对齐到码点边界(不留半个多字节字符)。
static std::string utf8CutAtByteLimit(const std::string &s, size_t maxBytes)
{
    if (s.size() <= maxBytes)
        return s;
    JZUtf8Iterator it(s);
    int last = 0;
    while (it.isValid() && (size_t)it.byteIndex() < maxBytes)
    {
        last = it.byteIndex();
        ++it;
    }
    return s.substr(0, (size_t)last);
}

// 从尾部按字节上限取后缀, 起点落在码点边界上(不会以半个字开头)。
static std::string utf8TailAtByteLimit(const std::string &s, size_t maxBytes)
{
    if (s.size() <= maxBytes)
        return s;
    const size_t floor = s.size() - maxBytes;
    JZUtf8Iterator it(s);
    size_t start = s.size();
    while (it.isValid())
    {
        if ((size_t)it.byteIndex() >= floor)
        {
            start = (size_t)it.byteIndex();
            break;
        }
        ++it;
    }
    return s.substr(start);
}

static std::string utf8TailAtChar(const std::string &s, size_t chars)
{
    size_t total = utf8CountChars(s);
    if (total <= chars)
        return s;
    return s.substr((size_t)utf8CharByteOffset(s, total - chars));
}

// 结果/文本摘要: 短就原样单行化; 长就给 "头…尾[共N字节]"。用于工具结果。
// 头尾都按 UTF-8 码点边界截, 中文不会被切成半个字。
std::string logSummary(const std::string &s, int keepBytes)
{
    if (keepBytes <= 0)
        return std::string();
    if ((int)s.size() <= keepBytes)
        return logOneLine(s);
    const size_t head = (size_t)keepBytes / 2;
    const size_t tail = (size_t)keepBytes - head;
    return logOneLine(utf8CutAtByteLimit(s, head)) + " … "
           + logOneLine(utf8TailAtByteLimit(s, tail))
           + "[共 " + std::to_string(s.size()) + " 字节]";
}

// Agent 模块日志。JZLog 多模块: 每个模块独立 type(Console/File/None), 互不干扰。
static void agentLog(const std::string &msg)
{
    JZLogManager::instance()->log(LogModule_Agent, LOG_INFO, msg);
}

// think/reply/input 摘要: 标签 + "N 字节" + 首行片段(不写全文)。
// 预览按 UTF-8 码点边界截, 结尾的 "…" 表示后面还有内容, 不是半个汉字。
static std::string logTextLine(const char *tag, const std::string &text)
{
    const std::string head = utf8CutAtByteLimit(text, (size_t)kTextPreviewBytes);
    std::string line = std::string(tag) + "[" + std::to_string(text.size()) + " 字节] " + logOneLine(head);
    if (head.size() < text.size())
        line += " …";
    return line;
}
}

#include "JZNet/JZNetPacket.h"  // JZNetPackInit(frpc 的 JZNetClient 依赖包注册)
#include "JZAgentNodePacket.h"  // link 模式 node 的执行面协议(remote_ssh)
#include "JZAgentHubPacket.h"   // 控制面: cli <-> server 的任务下发/上报
#include "JZNodeLink.h"         // cli -> node 的连接与 remote_ssh 工具
#include "JZHubLink.h"          // cli -> server 的控制面连接(managed 模式)

#include <cstdio>
#include <cstdlib>            // atoi(解析 "HTTP 402 ..." 里的状态码)
#ifndef _WIN32
#include <sys/wait.h>         // WIFEXITED / WEXITSTATUS(popen 取退出码)
#endif

#include "JZTimer.h"          // 重试前的延时(JZTimer::singleShot)

#include "JZTerminalTools.h"  // 本地终端工具(JZTerminalRunTool 等)
#include "JZMcpClient.h"      // MCP 客户端(连外部 MCP 服务器, 把远端工具挂进本 agent)

#include <iostream>
#include <fstream>            // system.extraFile(宿主常驻说明)读文件
#include <sstream>
#include <thread>
#include <chrono>             // 历史记录的起止时间戳(nowMs)

using namespace std;

// 单次读文件上限(与 node 一致): 避免把几百兆读进内存。
static const int kReadFileLimit = 8 * 1024 * 1024;

// /task 的图片附件上限(张数 / 单张字符数 / 合计字符数)。
//   张数与 code_agent 输入框的附图上限对齐; 字符上限按"截图 base64 通常几百 KB"给足余量,
//   但必须有硬上限 —— 整个 body 都要进内存, 还要再塞进 LLM 请求体。
//   ⚠ 合计上限必须明显小于 main.cpp 里抬高的 net maxRecvSize(32MB), 否则先被 mongoose
//     的接收缓冲上限掐断(客户端只看到 connection aborted, 没有任何错误回包)。
static const int kMaxTaskImages = 8;
static const int kMaxImageChars = 8 * 1024 * 1024;
static const int kMaxImagesTotalChars = 24 * 1024 * 1024;

// JZByteArray -> std::string(进程输出按字节接回来, 原样存)
static std::string bytesToText(const JZByteArray &data)
{
    if (data.size() <= 0 || !data.data())
        return std::string();
    return std::string(data.data(), data.size());
}

// UTF-8 边界工具集中在文件顶部的匿名命名空间(日志摘要与验证输出共用同一份实现)。

// 临时目录(放验证命令的包装脚本用): TEMP/TMPDIR 都没有就退回当前目录。
static std::string tempDirPath()
{
#ifdef _WIN32
    const char *t = std::getenv("TEMP");
    if (!t || !*t)
        t = std::getenv("TMP");
#else
    const char *t = std::getenv("TMPDIR");
#endif
    std::string dir = (t && *t) ? std::string(t) : std::string(".");
    for (size_t i = 0; i < dir.size(); i++)
    {
        if (dir[i] == '\\')
            dir[i] = '/';
    }
    while (dir.size() > 1 && dir.back() == '/')
        dir.pop_back();
    return dir;
}

// ==========================================================================
// JZCliToolHost
// ==========================================================================

JZCliToolHost::JZCliToolHost(const JZCliConfig *config)
    : m_config(config)
{
}


// ==========================================================================

bool JZAgentCli::init(const JZCliConfig &config, std::string &error)
{
    m_config = config;
    if (m_config.rootDir.empty())
        m_config.rootDir = JZDir::currentPath();
    m_config.rootDir = codeNormalizePath(m_config.rootDir);
    if (m_config.rootDir.empty())
        m_config.rootDir = codeNormalizePath(JZDir::currentPath());
    for (TrustedDir &dir : m_config.trustedDirs)
        dir.path = codeNormalizePath(dir.path);

    // project = rootDir(上面已兜底), 不再有单独的名字; 网页显示时取末段目录名即可。
    // 全局 skills 根: 归一到 <...>/.jzagent, 里面的 skills 总是加载; 空 = %USERPROFILE%
    m_config.skillsDir = jzCliGlobalSkillsDir(m_config);

    // 任务池: 启动时一个 task 都不建, 第一次提交(HTTP / hub)时按需创建。
    m_tasks.clear();
    m_pending.clear();
    // 空闲回收不能只靠任务结束那一下: 之后一直没新任务来就永远收不掉。
    m_recycleTimer = new JZTimer(this);
    connect(&m_recycleTimer->sigTimeout, this, [this]() { recycleIdleTasks(); });
    m_recycleTimer->start(5000);
    error.clear();
    return true;
}

std::string JZAgentCli::resolveRootDir(const Json::Value &req, std::string &error) const
{
    std::string want = req.isObject() ? req.get("rootDir", "").asString() : std::string();
    if (want.empty())
        return m_config.rootDir;      // 没指定 = 用配置的根目录
    want = codeNormalizePath(want);
    JZFileInfo info(want);
    if (!info.exists() || !info.isDir())
    {
        error = "工作目录不存在: " + want;
        return std::string();
    }
    return want;
}

std::string JZAgentCli::resolveModelName(const Json::Value &req, std::string &error) const
{
    std::string want;
    if (req.isObject())
    {
        // modelName 与网页 /api/agent 的字段同名; model 是给脚本用的短别名
        if (req.isMember("modelName") && req["modelName"].isString())
            want = req["modelName"].asString();
        else if (req.isMember("model") && req["model"].isString())
            want = req["model"].asString();
    }
    want = str_trimmed(want);
    if (want.empty())
        return m_config.selectedModel;
    // 配了候选名单就只认名单内的模型; 没配则允许任务临时指定(例如网页设置里的自定义名字)。
    if (!m_config.model.models.empty())
    {
        bool inList = false;
        for (const auto &m : m_config.model.models)
        {
            if (m.name == want) { inList = true; break; }
        }
        if (!inList)
        {
            error = "模型不在 llm.models 配置中: " + want;
            return std::string();
        }
    }
    return want;
}

bool JZAgentCli::resolveBot(const Json::Value &req, JZCliBotConfig &out) const
{
    if (!req.isObject() || !req.isMember("bot") || !req["bot"].isString())
        return false;
    const std::string id = req["bot"].asString();
    if (id.empty())
        return false;
    for (const JZCliBotConfig &b : m_config.bots)
    {
        if (b.id == id)
        {
            out = b;
            return true;
        }
    }
    // 本地没配这个 id: 用 server 下发的定义(bots 表权威在服务端)。
    if (req.isMember("botConfig") && req["botConfig"].isObject())
    {
        const Json::Value &j = req["botConfig"];
        out = JZCliBotConfig();
        out.id = id;
        out.name = j.get("name", id).asString();
        out.description = j.get("description", "").asString();
        out.dir = j.get("dir", "").asString();
        out.model = j.get("model", "").asString();
        if (j.isMember("memory") && j["memory"].isBool())
            out.memoryOverride = j["memory"].asBool() ? 1 : 0;
        if (j.isMember("tools") && j["tools"].isArray())
        {
            for (Json::ArrayIndex i = 0; i < j["tools"].size(); ++i)
                if (j["tools"][i].isString())
                    out.tools.push_back(j["tools"][i].asString());
        }
        // dir 空 = 这个 bot 独占 bots/<id>; 与配置解析同规则(不让 id 拼到工作区外)。
        if (out.dir.empty())
        {
            std::string safe = id;
            for (char &c : safe)
            {
                if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
                    c == '"' || c == '<' || c == '>' || c == '|')
                    c = '_';
            }
            out.dir = "bots/" + safe;
        }
        if (out.name.empty())
            out.name = id;
        jzInfo() << "bot 用 server 下发的定义执行:" << id.c_str();
        return true;
    }
    jzWarning() << "任务请求里的 bot 既不在配置中也没有下发定义, 已按普通任务执行:" << id.c_str();
    return false;
}

static bool isAbsPath(const std::string &p)
{
    return !p.empty() && (p[0] == '/' || p[0] == '\\' || (p.size() > 1 && p[1] == ':'));
}

JZAgentCliTask *JZAgentCli::acquireTask(const std::string &wantRoot, const std::string &wantModel,
                                        const JZCliBotConfig *bot, std::string &error)
{
    std::string root = wantRoot.empty() ? m_config.rootDir : wantRoot;
    // bot 以自己的目录为准(相对 rootDir 展开) —— "每个 bot 一个目录"的落点。
    //   空 dir 在解析配置时已回填成 bots/<id>, 所以这里不会退回共享 rootDir;
    //   保留空判断只为兜底手工构造的配置。产物与 .jzagent/memory 都跟着这个 root 走。
    if (bot && !bot->dir.empty())
    {
        root = isAbsPath(bot->dir) ? bot->dir : (root + "/" + bot->dir);
        root = codeNormalizePath(root);
    }
    // **不复用任务对象**: 一个任务 = 一个全新的 JZAgent + 终端 + 工具表 + 系统提示。
    // 重建就是 new 几个对象(毫秒级), 省这点开销不值得冒"残留状态串到下一轮"的风险;
    // 工作目录/模型/技能这些也天然不会串。所以这里只处理"腾位置 + 新建"。
    if ((int)m_tasks.size() >= m_config.task.queues)
    {
        for (auto it = m_tasks.begin(); it != m_tasks.end(); ++it)
        {
            JZAgentCliTask *old = *it;
            if (old->busy() || !old->taskId().empty())
                continue;
            m_tasks.erase(it);
            old->deleteLater();
            agentLog("丢弃已结束的任务对象, 给新任务腾位置(剩余 "
                     + std::to_string(m_tasks.size()) + " 个)");
            break;
        }
    }
    // 活动数到上限 -> 交给调用方排队
    if ((int)m_tasks.size() >= m_config.task.queues)
        return nullptr;
    JZAgentCliTask *t = new JZAgentCliTask(this, this);
    JZCliConfig cfg = m_config;
    cfg.rootDir = root;
    if (!wantModel.empty())
        cfg.selectedModel = wantModel;   // 一次性的任务对象, 改这里不会串到别的任务
    // bot 覆盖: 人格 + 工具白名单 + 模型 + 记忆开关。都只作用于这条任务的任务对象。
    if (bot)
    {
        if (!bot->description.empty())
            cfg.persona = bot->description;
        if (!bot->tools.empty())
            cfg.toolAllow = bot->tools;
        if (!bot->model.empty())
            cfg.selectedModel = bot->model;
        // 记忆: -1 继承顶层, 其余按 bots[].memory 显式开关(注入与 memory 工具同时生效)
        if (bot->memoryOverride >= 0)
            cfg.memoryEnabled = (bot->memoryOverride != 0);
    }
    if (!t->init(cfg, error))
    {
        t->deleteLater();
        return nullptr;
    }
    for (JZMcpClient *c : m_mcpClients)
        t->agent()->addMcp(c);
    m_tasks.push_back(t);
    agentLog("创建任务对象(共 " + std::to_string(m_tasks.size())
             + " 个, 上限 " + std::to_string(m_config.task.queues) + ")");
    return t;
}

void JZAgentCli::releaseTask(JZAgentCliTask *task)
{
    if (!task)
        return;
    auto it = std::find(m_tasks.begin(), m_tasks.end(), task);
    if (it == m_tasks.end())
        return;                     // 已在腾位置时被丢了
    m_tasks.erase(it);
    task->deleteLater();
    agentLog("任务结束, 销毁任务对象(剩余 " + std::to_string(m_tasks.size()) + " 个)");
}

void JZAgentCli::onTaskFinished(JZAgentCliTask *task)
{
    if (task)
        task->markIdle(JZAgentCliTask::nowMs());
    syncHubState();
    recycleIdleTasks();
    pumpQueue();
}

void JZAgentCli::recycleIdleTasks()
{
    const int keep = m_config.task.keepAlive;
    const int64_t maxIdle = (int64_t)m_config.task.idleRecycleSec * 1000;
    const int64_t now = JZAgentCliTask::nowMs();
    int idle = 0;
    for (auto it = m_tasks.begin(); it != m_tasks.end(); )
    {
        JZAgentCliTask *t = *it;
        if (t->busy() || !t->taskId().empty())
        {
            ++it;
            continue;
        }
        ++idle;
        if (idle > keep && t->idleSinceMs() > 0 && now - t->idleSinceMs() >= maxIdle)
        {
            it = m_tasks.erase(it);
            t->deleteLater();
            agentLog("回收空闲任务对象(剩余 " + std::to_string(m_tasks.size()) + " 个)");
            continue;
        }
        ++it;
    }
}

int JZAgentCli::idleWorker() const
{
    for (size_t i = 0; i < m_tasks.size(); ++i)
        if (!m_tasks[i]->busy() && m_tasks[i]->taskId().empty())
            return (int)i;
    return -1;
}

void JZAgentCli::dispatchTo(JZAgentCliTask *task, const Json::Value &req,
                            const std::string &taskId,
                            std::function<void(const Json::Value &)> respond)
{
    task->setTaskId(taskId);
    task->markBusy();
    // 任务对象是"一次性"的: 回完包就销毁(deleteLater, 不会在回调栈里析构)。
    // 注意必须先去 taskId 再销毁 —— 中间不要再碰 task。
    std::function<void(const Json::Value &)> cb = [this, task, respond](const Json::Value &res)
    {
        task->setTaskId("");
        if (respond)
            respond(res);
        releaseTask(task);
        syncHubState();
    };
    task->runTask(req, cb);
    syncHubState();
}

void JZAgentCli::pumpQueue()
{
    if (m_cancelling || m_pumping)
        return;
    m_pumping = true;
    struct PumpGuard
    {
        bool &flag;
        ~PumpGuard() { flag = false; }
    } guard{m_pumping};
    while (!m_pending.empty())
    {
        std::string error;
        const JZCliBotConfig *bot = nullptr;
        if (!m_pending.front().botId.empty())
        {
            for (const JZCliBotConfig &b : m_config.bots)
            {
                if (b.id == m_pending.front().botId)
                {
                    bot = &b;
                    break;
                }
            }
        }
        JZAgentCliTask *t = acquireTask(m_pending.front().rootDir, m_pending.front().modelName,
                                        bot, error);
        if (!t)
            break;
        QueuedTask q = m_pending.front();
        m_pending.pop_front();
        if (q.onReady)
            q.onReady(t);
        jzInfo() << "派发排队任务(剩 " << m_pending.size() << " 条)";
        dispatchTo(t, q.req, q.taskId, q.respond);
    }
}

void JZAgentCli::submitTask(const Json::Value &req, std::function<void(const Json::Value &)> respond,
                            std::function<void(JZAgentCliTask *)> onReady)
{
    const std::string taskId = m_currentTaskId;
    // 这条任务的工作目录(网页上切换目录后由任务自己带着, 不改进程配置)
    std::string rootError;
    const std::string root = resolveRootDir(req, rootError);
    if (root.empty())
    {
        Json::Value e;
        e["error"] = rootError;
        if (respond) respond(e);
        return;
    }
    std::string modelError;
    const std::string model = resolveModelName(req, modelError);
    if (model.empty())
    {
        Json::Value e;
        e["error"] = modelError;
        if (respond) respond(e);
        return;
    }
    JZCliBotConfig botCfg;
    const bool hasBot = resolveBot(req, botCfg);
    const JZCliBotConfig *bot = hasBot ? &botCfg : nullptr;
    if (m_pending.empty())
    {
        std::string error;
        JZAgentCliTask *t = acquireTask(root, model, bot, error);
        if (t)
        {
            if (onReady)
                onReady(t);
            dispatchTo(t, req, taskId, respond);
            return;
        }
        if (!error.empty())
        {
            Json::Value e;
            e["error"] = error;
            if (respond) respond(e);
            return;
        }
    }

    const int cap = m_config.task.maxPending;
    if (cap <= 0 || (int)m_pending.size() >= cap)
    {
        Json::Value e;
        e["error"] = "所有任务都在跑, 且排队已满(" + std::to_string(m_pending.size()) + "/" +
                     std::to_string(cap) + "), 稍后重试";
        e["queue_full"] = true;
        e["queues"] = (int)m_tasks.size();
        if (respond) respond(e);
        return;
    }
    QueuedTask q;
    q.req = req;
    q.taskId = taskId;
    q.rootDir = root;
    q.modelName = model;
    q.botId = bot ? bot->id : std::string();
    q.respond = respond;
    q.onReady = onReady;
    m_pending.push_back(q);
    jzInfo() << "任务排队: " << m_pending.size() << "/" << cap;
}

JZAgentCliTask *JZAgentCli::submitTaskForHost(const Json::Value &req,
                                              std::function<void(const Json::Value &)> respond,
                                              std::function<void(JZAgentCliTask *)> onReady,
                                              std::string &error)
{
    // 用 shared_ptr 捕获状态: 若任务被排队, 回调会在之后异步触发, 不能捕栈上引用。
    auto out = std::make_shared<JZAgentCliTask *>(nullptr);
    auto responded = std::make_shared<bool>(false);
    auto wrappedRespond = [responded, respond](const Json::Value &r) {
        *responded = true;
        if (respond)
            respond(r);
    };
    auto wrapped = [out, onReady](JZAgentCliTask *t) {
        *out = t;
        if (onReady)
            onReady(t);
    };
    submitTask(req, wrappedRespond, wrapped);
    if (!*out && !*responded)
        error = "任务已排队(宿主模式暂不支持监控排队任务)";
    return *out;
}

void JZAgentCli::onWorkerEvent(int q, const std::string &type, const Json::Value &data)
{
    const std::string tid = (q >= 0 && q < (int)m_tasks.size()) ? m_tasks[q]->taskId() : std::string();
    if (m_hub && !tid.empty())
        m_hub->sendTaskEvent(tid, type, data);
}

Json::Value JZAgentCli::queuesJson() const
{
    Json::Value arr(Json::arrayValue);
    for (size_t i = 0; i < m_tasks.size(); ++i)
    {
        Json::Value q;
        q["queue"] = (int)i;
        q["busy"] = m_tasks[i]->busy();
        q["round"] = 0;
        q["taskId"] = m_tasks[i]->taskId();
        q["idleMs"] = (Json::Int64)m_tasks[i]->idleSinceMs();
        arr.append(q);
    }
    return arr;
}

bool JZAgentCli::anyBusy() const
{
    for (JZAgentCliTask *t : m_tasks)
        if (t->busy())
            return true;
    return false;
}

int JZAgentCli::pendingCount() const
{
    return (int)m_pending.size();
}

// ---- 任务 -> 宿主的事件出口(任务对象只回调这里, 不自己持有 SSE / hub 订阅者) ----
void JZAgentCli::onTaskReply(JZAgentCliTask *task, const std::string &text)
{
    Json::Value d; d["text"] = text;
    task->pushEvent("reply", d);
}

void JZAgentCli::onTaskThinking(JZAgentCliTask *task, const std::string &text)
{
    Json::Value d; d["text"] = text;
    task->pushEvent("thinking", d);
}

void JZAgentCli::onTaskToolCall(JZAgentCliTask *task, const ToolCall &call)
{
    Json::Value d; d["id"] = call.id; d["name"] = call.function_name; d["args"] = call.function_args;
    task->pushEvent("tool_call", d);
}

void JZAgentCli::onTaskToolResult(JZAgentCliTask *task, const ToolCallResult &result)
{
    Json::Value d; d["id"] = result.id; d["ok"] = result.isOk; d["result"] = result.result;
    task->pushEvent("tool_result", d);
}

void JZAgentCli::onTaskError(JZAgentCliTask *task, const std::string &err)
{
    Json::Value d; d["error"] = err;
    task->pushEvent("error", d);
}

void JZCliToolHost::refresh()
{
    m_terminalConfig.zone.workspace = m_config ? m_config->rootDir : string();
    m_terminalConfig.zone.trustedDirs = m_config ? m_config->trustedDirs : vector<TrustedDir>();
    if (m_config)
    {
        // 档位 = 预设: 先展开成字段, 再用显式配置的单项覆盖
        m_terminalConfig.applyProfile(m_config->profile);
        if (m_config->hasAllowPackageManager)
            m_terminalConfig.allowPackageManager = m_config->allowPackageManager;
        if (m_config->hasAllowNetwork)
            m_terminalConfig.allowNetwork = m_config->allowNetwork;
        if (m_config->hasAllowUnknownPrograms)
            m_terminalConfig.allowUnknownPrograms = m_config->allowUnknownPrograms;
        m_terminalConfig.programPaths = m_config->programPaths;
        m_terminalConfig.env = m_config->env;
    }
}

bool JZCliToolHost::toolReadFile(const std::string &absPath, std::string &text, std::string &error)
{
    JZFileInfo info(absPath);
    if (!info.exists())
    {
        error = "文件不存在: " + absPath;
        return false;
    }
    if (info.isDir())
    {
        error = "这是一个目录(用 list_dir): " + absPath;
        return false;
    }
    if (info.size() > kReadFileLimit)
    {
        error = "文件过大(>8MB), 读不了: " + absPath + "  可以改用终端里的命令按需处理";
        return false;
    }

    JZFile file;
    if (!file.open(absPath, "rb"))
    {
        error = "打开文件失败(权限?): " + absPath;
        return false;
    }
    JZByteArray data = file.readAll();
    file.close();

    text.assign(data.data(), data.size());
    return true;
}

// ==========================================================================
// JZAgentCli(执行体; 宿主 JZAgentCli 见 JZAgentCli.h 末尾)
// ==========================================================================

JZAgentCli::JZAgentCli(JZObject *parent)
    : JZObject(parent)
    
{
}

JZAgentCli::~JZAgentCli()
{
}

void JZAgentCli::startNodes()
{
    if (m_config.nodes.empty())
        return;

    // 包类型要两端一致: 不注册的话收到的 execResult 会被当成 unknown packet 丢掉
    JZAgentNodePacketInit();

    for (const JZCliNodeConfig &nc : m_config.nodes)
    {
        JZNodeLink::Config cfg;
        cfg.name = nc.name;
        cfg.host = nc.host;
        cfg.port = nc.port;
        cfg.token = nc.token;

        auto *link = new JZNodeLink(cfg, m_config.agentName, this);
        m_nodeLinks.push_back(link);
        link->connectToNode();
    }
}

void JZAgentCli::cancelNodeExec(const void *owner)
{
    if (m_nodeCancel)
    {
        m_nodeCancel(owner);
        return;
    }
    for (JZNodeLink *link : m_nodeLinks)
        if (link)
            link->cancelRunning(owner);
}

// ---------------------------------------------------------------------------
// 控制面(managed 模式): 连 server
// ---------------------------------------------------------------------------

void JZAgentCli::startServerLink()
{
    if (!m_config.managed())
        return;

    JZAgentHubPacketInit();

    JZHubLink::Config cfg;
    cfg.agentId = m_config.server.agentId.empty() ? m_config.agentName : m_config.server.agentId;
    cfg.name = m_config.agentName;
    cfg.version = m_config.version;
    cfg.rootDir = m_config.rootDir;
    cfg.project = m_config.rootDir;      // project 就是工作区根目录
    cfg.modelName = m_config.selectedModel;
    cfg.contextWindow = jzCliContextWindow(m_config, m_config.selectedModel);
    cfg.modelWindows = Json::FastWriter().write(modelWindowsJson());
    while (!cfg.modelWindows.empty() && (cfg.modelWindows.back() == '\n' || cfg.modelWindows.back() == '\r'))
        cfg.modelWindows.pop_back();
    // bot 清单: 群里能邀请的就是这里面的项。服务器只读不写, 定义始终以 cli 配置为准。
    {
        Json::Value arr(Json::arrayValue);
        for (const JZCliBotConfig &b : m_config.bots)
        {
            Json::Value o(Json::objectValue);
            o["id"] = b.id;
            o["name"] = b.name.empty() ? b.id : b.name;
            o["description"] = b.description;
            o["dir"] = b.dir;
            o["model"] = b.model;
            // 生效后的记忆开关(bot 覆盖优先, 否则继承顶层): 网页 bot 卡片直接显示这个值
            o["memory"] = (b.memoryOverride >= 0 ? b.memoryOverride != 0 : m_config.memoryEnabled);
            Json::Value tools(Json::arrayValue);
            for (const std::string &t : b.tools)
                tools.append(t);
            o["tools"] = tools;
            arr.append(o);
        }
        cfg.bots = Json::FastWriter().write(arr);
        while (!cfg.bots.empty() && (cfg.bots.back() == '\n' || cfg.bots.back() == '\r'))
            cfg.bots.pop_back();
    }
    cfg.host = m_config.server.host;
    cfg.port = m_config.server.port;
    cfg.token = m_config.server.token;

    m_hub = new JZHubLink(cfg, this);
    m_hub->setNodesProvider([this]() { return nodesJsonString(); });
    m_hub->setTaskSubmitHandler([this](const std::string &taskId, const Json::Value &body)
    {
        onHubTaskSubmit(taskId, body);
    });
    m_hub->setTaskCancelHandler([this](const std::string &taskId) { onHubTaskCancel(taskId); });
    m_hub->setResetHandler([this](const std::string &scope) { onHubReset(scope); });
    // 群聊插队: 运行中任务追加 pending 用户消息 → addPendingRequest(随工具/回复完成后一起提交)。
    // 未命中在跑任务(竞态窗口, 任务已结束/未开始)不丢弃: 回传 server, 由它补 recordContinue。
    m_hub->setTaskInputHandler([this](const std::string &taskId, const std::string &text)
    {
        for (JZAgentCliTask *w : m_tasks)
        {
            if (w->taskId() == taskId && w->busy())
            {
                if (w->agent())
                    w->agent()->addPendingRequest(text);
                return;
            }
        }
        agentLog("taskInput 未命中在跑任务, 回传 server 补提交: " + taskId);
        m_hub->sendTaskInputMiss(taskId, text);
    });
    // 群聊单轮时长超限: abortRun 立即中断在途 LLM/工具(abortRun=llmEnd(false), 不清历史、
    // 不发 sigFinished) → 禁工具 → request 基于当前上下文发起总结轮, 让 bot 收尾总结。
    m_hub->setTaskTurnTimeoutHandler([this](const std::string &taskId)
    {
        for (JZAgentCliTask *w : m_tasks)
        {
            if (w->taskId() == taskId && w->busy() && w->agent())
            {
                JZAgent *a = w->agent();
                a->abortRun();          // 立即中断当前生成/工具(保持会话与历史)
                a->disableToolCall();   // 后续轮次不再调工具(结果只回"已禁用")
                a->request("执行时间过长，是否遇到困难？请简单总结当前任务状态、遇到的困难以及下一步计划，不要调用工具。");
                return;
            }
        }
        agentLog("taskTurnTimeout 未命中在跑任务: " + taskId);
    });
    // 管理台的文件树: 在**本机**执行 server 发来的文件操作, 结果原样带回
    m_hub->setFsHandler([this](const std::string &op, const std::string &body)
    {
        JZHubLink::FsResult r;
        r.ok = onHubFs(op, body, r.body, r.size, r.mtime, r.truncated, r.error);
        return r;
    });
    m_hub->setStateHandler([this]()
    {
        if (!m_hub)
            return;
        if (m_hub->online())
            jzInfo().noquote().nospace() << "控制面就绪(受 server 调度): " << m_config.server.host
                                         << ":" << m_config.server.port;
        else if (!m_hub->lastError().empty())
            jzWarning().noquote().nospace() << "控制面不可用: " << m_hub->lastError();
    });
    m_hub->connectToServer();
}

bool JZAgentCli::hubOnline() const
{
    return m_hub && m_hub->online();
}

void JZAgentCli::syncHubState()
{
    if (!m_hub)
        return;

    int round = 0;
    std::string taskId;
    for (size_t i = 0; i < m_tasks.size(); ++i)
    {
        if (!m_tasks[i]->m_busy)
            continue;
        round = m_tasks[i]->m_loopRound;
        taskId = m_tasks[i]->taskId();
        break;  // 协议仍是单 currentTask; busy 必须按所有队列聚合, 展示第一个在跑任务
    }
    m_hub->setTaskState(anyBusy(), round, taskId);
}

void JZAgentCli::onHubTaskSubmit(const std::string &taskId, const Json::Value &body)
{
    // 提交统一走 submitTask 调度: 有空闲队列立即跑, 全忙进 FIFO 排队(maxPending 上限)。
    // ⚠ submitTask 的"排队已满/参数错"是**同步**回调的, 那时在跑的任务还没结束 ——
    //   所以失败时要把 m_currentTaskId 恢复成上一个值, 否则在跑任务的事件会丢 id。
    const std::string prev = m_currentTaskId;
    m_currentTaskId = taskId;

    const std::string tid = taskId;
    submitTask(body, [this, tid, prev](const Json::Value &res)
    {
        if (m_hub)
            m_hub->sendTaskEnd(tid, res);

        const bool earlyFail = !res.isMember("status");   // 同步失败只带 error
        m_currentTaskId = earlyFail ? prev : std::string();
        syncHubState();
    });
}

void JZAgentCli::onHubTaskCancel(const std::string &taskId)
{
    if (false)
    {
        if (m_currentTaskId.empty() || (!taskId.empty() && taskId != m_currentTaskId))
            return;
        cancelTask("任务已被 server 取消");
        return;
    }

    // master: 先看还在排队的(直接摘掉并回 cancelled, 不浪费队列)
    for (auto it = m_pending.begin(); it != m_pending.end(); ++it)
    {
        if (!taskId.empty() && it->taskId != taskId)
            continue;
        QueuedTask t = *it;
        m_pending.erase(it);
        Json::Value r;
        r["status"] = "cancelled";
        r["verify_rounds"] = 0;
        r["agent_reply"] = "";
        r["last_verify_output"] = "";
        r["error"] = "任务在排队中被取消";
        if (t.respond)
            t.respond(r);   // managed 的 respond 已负责发送 taskEnd, 不能再发第二次
        return;
    }

    // 再看各队列在跑的: 即使命中 q0 也只能停 q0, 不能走 master 的全局 reset
    for (size_t i = 0; i < m_tasks.size(); ++i)
    {
        const std::string cur = m_tasks[i]->taskId();
        if (!taskId.empty() && cur != taskId)
            continue;
        if (cur.empty() && !m_tasks[i]->m_busy)
            continue;
        m_tasks[i]->cancelLocalTask("任务已被 server 取消");
        return;
    }
}

void JZAgentCli::onHubReset(const std::string &scope)
{
    if (scope == "task")
        cancelTask("任务已被 server 重置");
    else
        resetHistory();
}

// ---------------------------------------------------------------------------
// 远端文件操作(管理台的文件树/目录选择器)
//   server 那边看到的是"这台 cli 上报的 rootDir", 但文件在 cli 所在的机器上,
//   所以只能由 cli 在本机执行, 再把结果原样带回去。
//   边界与 server 本机的 /api/fs 完全一致(见 JZFileOps.h): 读全盘, 写只能在 root 内。
//   ⚠ 单包上限 10MB: read 仍截到 160KB, truncated 让前端知道"只给了一段"。
// ---------------------------------------------------------------------------
bool JZAgentCli::onHubFs(const std::string &op, const std::string &bodyText, std::string &resBody,
                         int64_t &size, int64_t &mtime, bool &truncated, std::string &error)
{
    resBody.clear();
    size = 0;
    mtime = 0;
    truncated = false;
    error.clear();

    Json::Value body(Json::objectValue);
    if (!bodyText.empty())
    {
        Json::Reader reader;
        if (!reader.parse(bodyText, body) || !body.isObject())
        {
            error = "fsReq 的 body 不是 JSON 对象";
            return false;
        }
    }

    const std::string path = body.get("path", "").asString();

    if (op == "list")
    {
        // defaultDir: 没给 path 时从哪开始(一般就是这台 cli 的工作区)
        const std::string def = body.get("defaultDir", "").asString();
        const Json::Value j = JZFileOps::list(path, def.empty() ? m_config.rootDir : def, error);
        if (j.isNull())
            return false;
        resBody = Json::FastWriter().write(j);
        return true;
    }
    if (op == "read")
    {
        int64_t maxBytes = body.get("maxBytes", (int64_t)(160 * 1024)).asInt64();
        if (maxBytes <= 0 || maxBytes > 200 * 1024)
            maxBytes = 200 * 1024;      // 包上限的硬顶
        if (!JZFileOps::readFile(path, maxBytes, resBody, size, mtime, truncated, error))
            return false;
        return true;
    }
    if (op == "create")
    {
        const bool isDir = body.get("kind", "dir").asString() == "dir";
        std::string outPath;
        if (!JZFileOps::create(body.get("root", "").asString(), body.get("dir", "").asString(),
                               body.get("name", "").asString(), isDir, outPath, error))
            return false;
        Json::Value j(Json::objectValue);
        j["ok"] = true;
        j["path"] = outPath;
        j["kind"] = isDir ? "dir" : "file";
        resBody = Json::FastWriter().write(j);
        return true;
    }
    if (op == "rename")
    {
        std::string outPath;
        if (!JZFileOps::renamePath(body.get("root", "").asString(), path,
                                   body.get("name", "").asString(), outPath, error))
            return false;
        Json::Value j(Json::objectValue);
        j["ok"] = true;
        j["path"] = outPath;
        resBody = Json::FastWriter().write(j);
        return true;
    }
    if (op == "delete")
    {
        if (!JZFileOps::remove(body.get("root", "").asString(), path, error))
            return false;
        Json::Value j(Json::objectValue);
        j["ok"] = true;
        resBody = Json::FastWriter().write(j);
        return true;
    }

    error = "不支持的文件操作: " + op;
    return false;
}

Json::Value JZAgentCli::nodesJson() const
{
    // 节点状态只有一个出口: /info、控制面 hello/心跳、管理台都取这里, 免得三处口径不一。
    Json::Value nodes(Json::arrayValue);
    for (JZNodeLink *link : m_nodeLinks)
    {
        Json::Value item(Json::objectValue);
        item["name"] = link->config().name;
        item["target"] = link->config().host + ":" + std::to_string(link->config().port);
        item["online"] = link->online();
        item["busy"] = link->busy();
        item["nodeName"] = link->nodeName();
        item["rootDir"] = link->rootDir();
        item["shell"] = link->shell();
        item["error"] = link->lastError();
        nodes.append(item);
    }
    return nodes;
}

std::string JZAgentCli::nodesJsonString() const
{
    std::string s = Json::FastWriter().write(nodesJson());
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

JZNodeLink *JZAgentCli::nodeLink(const std::string &name) const
{
    if (name.empty())
        return nullptr;   // 没有"默认节点"这回事: host 必填
    for (JZNodeLink *link : m_nodeLinks)
    {
        if (link->config().name == name)
            return link;
    }
    return nullptr;
}


// ==========================================================================
// MCP 客户端(把外部 MCP 服务器的工具挂进本 agent)
//   配置驱动: 加减 server 只改 config.json(不用重编译); 启动时逐个连, 连上才登记工具。
//   两条必须知道的约束(详见 JZAgentCli.h 的 JZCliMcpServer):
//     ① 挂载只能在 Inactive(首个任务之前): JZAgent 拒绝在会话开始后改工具表
//        (会破坏 KV 前缀缓存, 见 rejectWhileActive) —— 晚到的连接只记警告;
//     ② 远端工具在对端执行, 不受本机 terminal 的区域/路径审核约束。
// ==========================================================================

void JZAgentCli::startMcp()
{
    if (!m_config.mcpEnabled || m_config.mcpServers.empty())
    {
        m_mcpInitDone = true;   // 没配 MCP: 不挡任务
        return;
    }

    m_mcpStates.clear();
    m_mcpStates.reserve(m_config.mcpServers.size());

    // 闸门: 从这一刻起新的 POST /task 先等着 —— 等下面每个连接都有结果(连上 / 连不上)。
    // 为什么必须等: JZAgent 只允许在 Inactive(首个任务之前)改工具表, 任务先跑起来以后
    // 连上的远端工具就挂不进去了(只能重启进程), 那还不如让提交方稍等几秒。
    m_mcpInitDone = false;
    m_mcpPending = 0;

    for (size_t i = 0; i < m_config.mcpServers.size(); i++)
    {
        const JZCliMcpServer &cfg = m_config.mcpServers[i];
        const std::string transport = str_toLower(cfg.transport);

        // 每条配置都先记一条状态(哪怕连不起来), 好让 /info 与日志能对账
        JZCliMcpState st;
        st.name = cfg.name.empty() ? transport : cfg.name;
        st.transport = transport;
        if (transport == "http")
            st.target = cfg.url;
        else
        {
            st.target = cfg.command;
            for (size_t k = 0; k < cfg.args.size(); k++)
                st.target += " " + cfg.args[k];
        }
        m_mcpStates.push_back(st);
        JZCliMcpState &state = m_mcpStates.back();

        // 配置校验在 loadConfig 已做过一遍, 这里再挡一次(防别的入口塞进来的配置)
        if (transport != "stdio" && transport != "http")
        {
            state.error = "transport 不支持(要用 stdio 或 http): " + cfg.transport;
            jzWarning() << "MCP server" << state.name << state.error;
            continue;
        }
        if (transport == "stdio" && cfg.command.empty())
        {
            state.error = "stdio 缺 command";
            jzWarning() << "MCP server" << state.name << state.error;
            continue;
        }
        if (transport == "http" && cfg.url.empty())
        {
            state.error = "http 缺 url";
            jzWarning() << "MCP server" << state.name << state.error;
            continue;
        }

        // 不给 parent: addMcp 要求接管时 client 还没有 parent(见 JZAgent::addMcp)。
        auto *client = new JZMcpClient();
        if (!cfg.toolPrefix.empty())
            client->setToolPrefix(cfg.toolPrefix);
        if (cfg.callTimeoutMs > 0)
            client->setCallTimeout(cfg.callTimeoutMs);

        // 先接好信号再发起连接(连接是异步的, 结束统一走 sigFinished)
        const int index = (int)i;
        connect(&client->sigFinished, [this, client, index]() { onMcpFinished(client, index); });

        const bool started = (transport == "http")
            ? client->startHttp(cfg.url, cfg.timeoutMs)
            : client->startProcess(cfg.command, cfg.args, cfg.timeoutMs);
        if (!started)
        {
            state.error = "发起连接失败: " + client->errorString();
            jzWarning() << "MCP" << state.name << state.error;
            client->deleteLater();
            continue;
        }
        m_mcpPending++;
        jzInfo() << "MCP 连接中:" << state.name
                 << (transport == "http" ? cfg.url : state.target);
    }

    // 一条都没发起成功(纯配置错误): 没有在途连接, 立刻放行, 别把任务卡死
    if (m_mcpPending == 0)
        m_mcpInitDone = true;
    else
        jzInfo() << "MCP 初始化中:" << m_mcpPending << " 个连接 —— 完成前提交任务会被拒绝";
}

void JZAgentCli::onMcpFinished(JZMcpClient *client, int index)
{
    // ⚠ 本函数**每个出口**都要走 finishMcpPending() 记账 —— 漏一个, 闸门就永远开不了。
    JZCliMcpState *state = (index >= 0 && index < (int)m_mcpStates.size())
                               ? &m_mcpStates[index] : nullptr;
    const std::string name = (state && !state->name.empty()) ? state->name : std::string("?");

    if (!client->isReady())
    {
        if (state)
            state->error = "连接失败: " + client->errorString();
        jzWarning() << "MCP 连接失败:" << name << client->errorString();
        client->deleteLater();
        finishMcpPending();
        return;
    }

    // addMcp 在 agent 非 Inactive 时会直接拒绝(只打 warning), 用 parent 判断是否真的接管了。
    JZAgent *agent = m_tasks.empty() ? nullptr : m_tasks.front()->agent();
    if (!agent)
    {
        m_mcpClients.push_back(client);   // 任务对象还没建, 等首次提交时挂
        finishMcpPending();
        return;
    }
    agent->addMcp(client);
    if (client->parent() != agent)
    {
        if (state)
            state->error = "挂载被拒: agent 已经有会话在跑(改工具表会作废 KV 前缀缓存), 需重启进程";
        jzWarning() << "MCP 工具挂载被拒:" << name
                    << " —— agent 已有会话在跑, 这个 server 的工具要重启进程才会生效";
        client->deleteLater();
        finishMcpPending();
        return;
    }

    std::string tools;
    for (const JZAgentTool *tool : client->tools())
    {
        if (!tools.empty())
            tools += ", ";
        tools += tool->toolName();
    }
    if (state)
    {
        state->ready = true;
        state->tools = (int)client->tools().size();
    }
    jzInfo() << "MCP 已挂载:" << client->serverName() << client->serverVersion()
             << "  工具数:" << (int)client->tools().size()
             << (tools.empty() ? std::string() : ("  [" + tools + "]"));
    finishMcpPending();
}

// 一个 MCP 连接流程结束了: 未结束数 -1; 减到 0 = 配置里的 server 全部有结果(连上或连不上),
// 此时放行新任务(见 submitTask 的 m_mcpInitDone 检查)。

void JZAgentCli::finishMcpPending()
{
    if (m_mcpPending > 0)
        m_mcpPending--;
    if (m_mcpPending == 0 && !m_mcpInitDone)
    {
        m_mcpInitDone = true;
        jzInfo() << "MCP 初始化完毕 —— 现在可以提交任务了";
    }
}

Json::Value JZAgentCli::modelWindowsJson() const
{
    Json::Value obj(Json::objectValue);
    for (const auto &m : m_config.model.models)
    {
        if (m.contextWindow > 0)
            obj[m.name] = m.contextWindow;
    }
    return obj;
}

void JZAgentCli::pushEvent(const std::string &type, const Json::Value &data)
{
    // 工作实例没有自己的控制面, 事件统一交给 master(带队列下标); master 侧这里无需本地广播。
    if (m_eventSink)
        m_eventSink(0, type, data);
}

bool JZAgentCli::cancelTask(const std::string &reason)
{
    // 排队任务也算"在途": 派发/回收的窗口里可能 m_tasks 已空但 m_pending 还有任务,
    // 只判 m_tasks 会让 /reset 直接返回 false, 把排队任务留在队列里, 之后照样被派发。
    if (m_tasks.empty() && m_pending.empty())
        return false;
    if (m_cancelling)
        return false;

    m_cancelling = true;
    bool cancelled = false;

    // 排队任务也要走完生命周期: 每条都回一次 cancelled, 不能静默 clear 让 HTTP/server 永久等待。
    std::deque<QueuedTask> pending;
    pending.swap(m_pending);
    for (QueuedTask &t : pending)
    {
        Json::Value r;
        r["status"] = "cancelled";
        r["verify_rounds"] = 0;
        r["agent_reply"] = "";
        r["last_verify_output"] = "";
        r["error"] = reason;
        if (t.respond)
        {
            t.respond(r);
            cancelled = true;
        }
    }

    // 各队列只停自己的验证、终端、远端 exec 与会话。取消期间的回包回调不得重入 pumpQueue。
    for (JZAgentCliTask *w : m_tasks)
        if (w->cancelLocalTask(reason))
            cancelled = true;

    m_cancelling = false;
    return cancelled;
}

// "HTTP 402 错误: ..." -> 1=瞬时(原样重发有意义) / 2=可修复(原样重发必然再失败)。
// 408/409/425/429 是超时/冲突/限流, 归瞬时; 其余 4xx 是"我们发出去的东西有问题"
// (400 参数或工具调用 JSON 不合法、413/422 等), 归可修复: 把原因丢回模型让它改一版。
// 没有状态码(连接失败/超时等)按瞬时处理。
static int httpErrorMode(const std::string &err)
{
    if (err.compare(0, 5, "HTTP ") != 0)
        return 1;

    int code = atoi(err.c_str() + 5);
    if (code <= 0)
        return 1;
    if (code >= 500 || code == 408 || code == 409 || code == 425 || code == 429)
        return 1;
    return (code < 400) ? 1 : 2;
}

void JZAgentCli::resetHistory()
{
    for (JZAgentCliTask *t : m_tasks)
        t->resetHistory();
}
