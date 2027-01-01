#include "JZAgentCli.h"

#include "JZByteArray.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZFileInfo.h"
#include "JZJson.h"              // Json::Reader(server 下发的 llm.body 文本 -> 请求体附加字段)
#include "JZCliConfigIO.h"            // jzCliGlobalSkillsDir
#include "JZNetworkAccessManager.h"   // 联网工具共享的访问管理器(+ JZProxyConfig)
#include "JZPlatform.h"
#include "JZProcess.h"       // 验证命令的异步执行(超时/进程树收尾)
#include "JZStd.h"           // str_toLower / str_trimmed
#include "JZTimer.h"
#include "JZVirtualTerminal.h"
#include "JZFileOps.h"          // 远端文件操作(管理台文件树): 与本机 /api/fs 同一份实现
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

JZCliToolHost::JZCliToolHost(const JZCliTaskConfig *config)
    : m_config(config)
{
}


// ==========================================================================

bool JZAgentCli::init(const JZCliTaskConfig &config, std::string &error)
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

    // 会话上下文缓存: <exeDir>/data/context_cache, 每小时清一次超过 7 天的文件。
    // 目录建不出来就禁用缓存(增量提交会自动退回全量, 不影响功能)。
    const std::string cacheDir = JZPlatform::applicationDirPath() + "/data/context_cache";
    JZDir mkCache(cacheDir);
    if (mkCache.exists() || mkCache.mkpath(cacheDir))
    {
        m_contextCache.setDir(cacheDir);
        m_contextCache.cleanupExpired(7LL * 24 * 3600 * 1000);
        m_ctxCacheTimer = new JZTimer(this);
        connect(&m_ctxCacheTimer->sigTimeout, this, [this]() {
            m_contextCache.cleanupExpired(7LL * 24 * 3600 * 1000);
        });
        m_ctxCacheTimer->start(3600 * 1000);
    }
    error.clear();
    return true;
}

std::string JZAgentCli::resolveRootDir(const jz_hub::TaskSubmitBody &req, std::string &error) const
{
    std::string want = req.rootDir;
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

std::string JZAgentCli::resolveModelName(const jz_hub::TaskSubmitBody &req, std::string &error) const
{
    // modelName 与网页 /api/agent 的字段同名(脚本侧的 model 短别名在 HTTP 边界已归一)
    std::string want = str_trimmed(req.modelName);
    if (want.empty())
    {
        // 模型清单由 server 下发; 一条都还没收到 = 连上 hub 之前就来任务了(或 server 没配)
        if (m_config.selectedModel.empty())
        {
            error = "还没有可用模型: server 没有下发模型清单(config.json 的 llm.models)";
            return std::string();
        }
        return m_config.selectedModel;
    }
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
            error = "模型不在 server 下发的模型清单里: " + want;
            return std::string();
        }
    }
    return want;
}

bool JZAgentCli::resolveBot(const jz_hub::TaskSubmitBody &req, JZCliBotConfig &out) const
{
    const std::string id = req.bot;
    if (id.empty())
        return false;
    // bot 定义唯一真源在 server 的 bots 表(chat.db): 随任务下发 req.botConfig,
    // cli 侧不缓存、也没有本地 bots[] 可查。
    if (req.botConfig.isSome())
    {
        const jz_hub::BotConfig &b = req.botConfig.value();
        out = JZCliBotConfig();
        out.description = b.description;
        out.dir = b.dir;
        out.tools = b.tools;
        out.model = b.model;
        out.memoryOverride = b.memoryOverride;
        // 前台接待 bot: 只做路由(不挂终端/文件/联网工具), 由 acquireTask 按它裁剪工具表
        out.routeOnly = b.routeOnly;
        out.id = id;    // id 以任务里的 bot 名为准(botConfig.id 只是冗余)
        // dir / model 必填(管理台保证非空): 这里不再兜底成 bots/<id> 或 selectedModel,
        // 缺项由 acquireTask 直接报错 —— 宁可这条任务失败, 也别悄悄继承 cli 的配置。
        out.name = b.name.empty() ? id : b.name;
        return true;
    }
    jzWarning() << "任务请求里的 bot 没有下发定义(botConfig), 已按普通任务执行:" << id.c_str();
    return false;
}

static bool isAbsPath(const std::string &p)
{
    return !p.empty() && (p[0] == '/' || p[0] == '\\' || (p.size() > 1 && p[1] == ':'));
}

JZAgentCliTask *JZAgentCli::acquireTask(const std::string &wantRoot, const std::string &wantModel,
                                        const JZCliBotConfig *bot, const jz_hub::LlmModel *llm,
                                        std::string &error)
{
    std::string root = wantRoot.empty() ? m_config.rootDir : wantRoot;
    // bot 必须自带独立目录与固定模型(管理台已强制必填): 缺一项直接报错,
    //   不退回共享 rootDir、也不继承 selectedModel —— 产物与 .jzagent/memory 都跟着 bot->dir 走。
    if (bot)
    {
        if (bot->dir.empty())
        {
            error = "bot " + bot->id + " 没有配产物目录(管理台 bot 页必填)";
            return nullptr;
        }
        if (bot->model.empty())
        {
            error = "bot " + bot->id + " 没有配固定模型(管理台 bot 页必填)";
            return nullptr;
        }
        root = isAbsPath(bot->dir) ? bot->dir : (root + "/" + bot->dir);
        // bot 的 dir 就是它**唯一的工作目录**(产物、.jzagent/memory 都跟着它走)。部署会预建,
        // 但新建 bot / 换机器 / 手工删掉时可能没有 —— 不存在就建出来: 否则 terminal_run
        // 第一条命令就因为"工作目录不存在"整条失败, 模型只能先用 write_file 造目录(实测烧
        // 十几轮工具调用)。
        if (!JZFileInfo(root).isDir())
        {
            JZDir mk;
            mk.mkpath(root);
            if (!JZFileInfo(root).isDir())
                jzWarning() << "bot 工作目录建不出来: " << root.c_str();
        }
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
    JZCliTaskConfig cfg = m_config;
    cfg.rootDir = root;
    if (!wantModel.empty())
        cfg.selectedModel = wantModel;   // 一次性的任务对象, 改这里不会串到别的任务
    // bot 覆盖: 人格 + 工具白名单 + 模型 + 记忆开关 —— 全部独立, 一项都不继承 cli。
    if (bot)
    {
        // 白名单生效: 哪怕 tools 为空也 gated, 表示"一个工具都不给"(不继承 cli 的工具集)
        cfg.toolGated = true;
        cfg.toolAllow = bot->tools;
        cfg.selectedModel = bot->model;   // 上面已保证非空
        cfg.memoryEnabled = (bot->memoryOverride == 1);   // 记忆默认关
        // 前台 bot 只做路由: 一句话能答的直接答, 要动手的活 call_bot 交给后台。
        // 所以前台**不挂**终端/文件/联网那些重工具, 只保留派活要用的那几个
        // (group_info 在 attachGroupTools 里无条件挂, call_bot 必须在白名单里)。
        if (bot->routeOnly)
        {
            cfg.allowTerminal = false;
            cfg.allowFileTools = false;
            cfg.allowNetworkTools = false;
            cfg.memoryEnabled = false;          // 路由 bot 不攒长期记忆(每轮白烧 token)
            cfg.routeOnly = true;               // system prompt 里写明"你是前台接待"
        }
    }
    // 任务级模型端点(server 号池借号后下发): 端点/token/上下文/能力全部以它为准,
    // cli 与 bot 都不再持有这些。同名条目直接替换 —— 模型名就是表里的 key。
    if (llm)
    {
        if (llm->name.empty() || llm->url.empty() || llm->contextWindow <= 0)
        {
            error = "server 下发的模型定义不完整(需要 name/url/contextWindow): " + llm->name;
            t->deleteLater();
            return nullptr;
        }
        JZCliModelEntry e;
        e.name = llm->name;
        e.url = llm->url;
        e.token = llm->token;
        e.contextWindow = llm->contextWindow;
        e.thinking = llm->thinking;
        e.vision = llm->vision;
        e.body = llm->body;
        bool replaced = false;
        for (auto &m : cfg.model.models)
            if (m.name == e.name)
            {
                m = e;
                replaced = true;
                break;
            }
        if (!replaced)
            cfg.model.models.insert(cfg.model.models.begin(), e);   // find() 取首个匹配
        cfg.selectedModel = e.name;
        // 思考开关: 模型声明优先, 空 = auto(与配置口径一致)
        if (e.thinking == "on")        cfg.model.thinkMode = ThinkMode::On;
        else if (e.thinking == "off")  cfg.model.thinkMode = ThinkMode::Off;
        else                           cfg.model.thinkMode = ThinkMode::Auto;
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

void JZAgentCli::dispatchTo(JZAgentCliTask *task, const jz_hub::TaskSubmitBody &req,
                            const std::string &taskId,
                            std::function<void(const jz_hub::TaskEndResult &)> respond)
{
    task->setTaskId(taskId);
    task->markBusy();
    // 任务对象是"一次性"的: 回完包就销毁(deleteLater, 不会在回调栈里析构)。
    // 注意必须先去 taskId 再销毁 —— 中间不要再碰 task。
    std::function<void(const jz_hub::TaskEndResult &)> cb = [this, task, respond](
                                                                const jz_hub::TaskEndResult &res)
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
        // bot 定义入队时就已从请求(botConfig)解析好, 这里直接带过去(不用再查配置)
        const JZCliBotConfig *bot = m_pending.front().hasBot ? &m_pending.front().bot : nullptr;
        const jz_hub::LlmModel *llm = m_pending.front().req.llm.isSome()
                                          ? &m_pending.front().req.llm.value() : nullptr;
        JZAgentCliTask *t = acquireTask(m_pending.front().rootDir, m_pending.front().modelName,
                                        bot, llm, error);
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

void JZAgentCli::submitTask(const jz_hub::TaskSubmitBody &req,
                            std::function<void(const jz_hub::TaskEndResult &)> respond,
                            std::function<void(JZAgentCliTask *)> onReady)
{
    const std::string taskId = m_currentTaskId;
    // 这条任务的工作目录(网页上切换目录后由任务自己带着, 不改进程配置)
    std::string rootError;
    const std::string root = resolveRootDir(req, rootError);
    if (root.empty())
    {
        jz_hub::TaskEndResult e;
        // 早期拒绝(工作目录不存在 / 模型不认识 / 排队满)也必须给终态: status 空着, 任务表会停在
        // TASK_STATE_UNSPECIFIED, 网页上就显示"结果未知"(2026-12-11 实测)。
        e.status = "failed";
        e.error = rootError;
        if (respond) respond(e);
        return;
    }
    std::string modelError;
    const std::string model = resolveModelName(req, modelError);
    if (model.empty())
    {
        jz_hub::TaskEndResult e;
        e.status = "failed";        // 同上: 早期拒绝也要终态
        e.error = modelError;
        if (respond) respond(e);
        return;
    }
    // 控制台对话附件: server 已分配 taskId, 任务启动前同步落到 <工作区>/.jzagent/upload/<taskId>/。
    // 目录按需创建(.jzagent 不是总存在), 与文件树右键上传的固定路径模式分开。
    if (!req.uploads.empty())
    {
        if (taskId.empty() || !JZFileOps::validEntryName(taskId))
        {
            jz_hub::TaskEndResult e;
            e.status = "failed";
            e.error = "任务附件上传失败: taskId 不合法";
            if (respond) respond(e);
            return;
        }
        const std::string dir = root + "/.jzagent/upload/" + taskId;
        JZDir mk;
        if (!mk.mkpath(dir))
        {
            jz_hub::TaskEndResult e;
            e.status = "failed";
            e.error = "创建上传目录失败: " + dir;
            if (respond) respond(e);
            return;
        }
        for (const auto &f : req.uploads)
        {
            if (!JZFileOps::validEntryName(f.name))
            {
                jz_hub::TaskEndResult e;
                e.status = "failed";
                e.error = "附件名不合法: " + f.name;
                if (respond) respond(e);
                return;
            }
            JZByteArray raw = JZByteArray::fromBase64(
                JZByteArray(f.data.data(), (int)f.data.size()));
            if (f.data.size() > 10 * 1024 * 1024 || raw.size() > 7 * 1024 * 1024)
            {
                jz_hub::TaskEndResult e;
                e.status = "failed";
                e.error = "附件 " + f.name + " 超过 7MB，不能上传";
                if (respond) respond(e);
                return;
            }
            std::string outPath, error;
            int64_t size = 0;
            if (!JZFileOps::writeFile(root, dir + "/" + f.name,
                                      std::string(raw.constData(), raw.size()), 0,
                                      outPath, size, error))
            {
                jz_hub::TaskEndResult e;
                e.status = "failed";
                e.error = "附件落盘失败: " + error;
                if (respond) respond(e);
                return;
            }
        }
    }
    JZCliBotConfig botCfg;
    const bool hasBot = resolveBot(req, botCfg);
    const JZCliBotConfig *bot = hasBot ? &botCfg : nullptr;
    if (m_pending.empty())
    {
        std::string error;
        JZAgentCliTask *t = acquireTask(root, model, bot,
                                        req.llm.isSome() ? &req.llm.value() : nullptr, error);
        if (t)
        {
            if (onReady)
                onReady(t);
            dispatchTo(t, req, taskId, respond);
            return;
        }
        if (!error.empty())
        {
            jz_hub::TaskEndResult e;
            e.status = "failed";    // bot 目录/模型没配之类: 也要终态
            e.error = error;
            if (respond) respond(e);
            return;
        }
    }

    const int cap = m_config.task.maxPending;
    if (cap <= 0 || (int)m_pending.size() >= cap)
    {
        jz_hub::TaskEndResult e;
        e.status = "failed";        // 排队满 = 这条没被接收, 同样是终态
        e.error = "所有任务都在跑, 且排队已满(" + std::to_string(m_pending.size()) + "/" +
                  std::to_string(cap) + "), 稍后重试";
        e.queue_full = true;
        e.queues = (int)m_tasks.size();
        if (respond) respond(e);
        return;
    }
    QueuedTask q;
    q.req = req;
    q.taskId = taskId;
    q.rootDir = root;
    q.modelName = model;
    q.hasBot = (bot != nullptr);
    if (bot)
        q.bot = *bot;
    q.respond = respond;
    q.onReady = onReady;
    m_pending.push_back(q);
    jzInfo() << "任务排队: " << m_pending.size() << "/" << cap;
}

JZAgentCliTask *JZAgentCli::submitTaskForHost(const jz_hub::TaskSubmitBody &req,
                                              std::function<void(const jz_hub::TaskEndResult &)> respond,
                                              std::function<void(JZAgentCliTask *)> onReady,
                                              std::string &error)
{
    // 用 shared_ptr 捕获状态: 若任务被排队, 回调会在之后异步触发, 不能捕栈上引用。
    auto out = std::make_shared<JZAgentCliTask *>(nullptr);
    auto responded = std::make_shared<bool>(false);
    auto wrappedRespond = [responded, respond](const jz_hub::TaskEndResult &r) {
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
    // 工作区变动提示: 监视线程发信号 -> AutoConnection 转主线程, 只入待发集合。
    connect(&m_fileWatcher.sigFileAdded, this,
            [this](const std::string &p) { onWorkspaceFileChanged(p, "added"); });
    connect(&m_fileWatcher.sigFileRemoved, this,
            [this](const std::string &p) { onWorkspaceFileChanged(p, "removed"); });
    connect(&m_fileWatcher.sigFileModified, this,
            [this](const std::string &p) { onWorkspaceFileChanged(p, "modified"); });
    connect(&m_fileWatcher.sigFileRenamed, this,
            [this](const std::string &p) { onWorkspaceFileChanged(p, "renamed"); });
    m_watchTimer = new JZTimer(this);
    m_watchTimer->setSingleShot(true);
    connect(&m_watchTimer->sigTimeout, this, [this]() { flushWorkspaceFiles(); });
}

JZAgentCli::~JZAgentCli()
{
}

void JZAgentCli::applyBotConfig(const std::vector<jz_hub::BotPackage> &bots)
{
    // 定义真源在 server(chat.db bots 表): 收到就按这份落盘, 分别是
    //   <rootDir>/<bot.dir>/bot.json   定义快照(给人看/排查用)
    //   <rootDir>/<bot.dir>/.jzagent/skills/**    bot 专属 skills(项目 skills, 自动生效)
    // 只写不删: 清单外的旧目录可能是它的工作区(产物 / .jzagent/memory), 删除是人的决定。
    for (size_t i = 0; i < bots.size(); ++i)
    {
        const jz_hub::BotPackage &pkg = bots[i];
        const std::string userId = pkg.bot.userId;
        if (userId.empty())
            continue;
        std::string dir = pkg.bot.dir;
        if (dir.empty())
            dir = "bots/" + userId;
        if (isAbsPath(dir))
        {
            jzWarning() << "bot 目录必须是相对 rootDir 的路径, 已跳过:" << dir.c_str();
            continue;
        }
        const std::string root = codeNormalizePath(m_config.rootDir + "/" + dir);
        if (!JZFileInfo(root).isDir())
        {
            JZDir mk;
            mk.mkpath(root);
        }
        int wrote = 0;
        for (size_t j = 0; j < pkg.files.size(); ++j)
        {
            const std::string rel = pkg.files[j].path;
            if (rel.empty() || isAbsPath(rel) || rel.find("..") != std::string::npos)
            {
                jzWarning() << "bot 文件路径非法, 已跳过:" << rel.c_str();
                continue;
            }
            const std::string path = root + "/" + rel;
            const size_t cut = path.find_last_of('/');
            if (cut != std::string::npos)
            {
                JZDir mk;
                mk.mkpath(path.substr(0, cut));
            }
            std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
            if (!ofs)
            {
                jzWarning() << "bot 文件写不进去:" << path.c_str();
                continue;
            }
            ofs.write(pkg.files[j].content.data(), (std::streamsize)pkg.files[j].content.size());
            ++wrote;
        }
        jzInfo().noquote().nospace() << "bot 已同步: " << pkg.bot.name << " (" << userId
                                     << ") dir=" << dir << " files=" << wrote;
    }
}

void JZAgentCli::applyWorkspace(const std::string &userId, const std::string &rootDir)
{
    // 控制台"当前工作区"= 某用户此刻在看哪个目录, 与任务 rootDir 是两回事:
    // 只启停监视 + 上报变动, 绝不改 m_config.rootDir(改了会影响在跑任务的口径)。
    // ⚠ 同一台 cli 上多用户并存: 每人一份, 切一个人不影响其他人。
    if (userId.empty())
        return;
    const std::string want = str_trimmed(rootDir).empty()
        ? std::string() : codeNormalizePath(str_trimmed(rootDir));

    std::set<std::string> desired;
    {
        std::lock_guard<std::mutex> lock(m_watchMutex);
        if (want.empty())
            m_watchRoots.erase(userId);
        else
            m_watchRoots[userId] = want;
        m_pendingFiles.erase(userId);       // 旧目录的待发变动没意义了
        for (const auto &kv : m_watchRoots)
            if (!kv.second.empty())
                desired.insert(kv.second);
    }
    if (desired == m_activeWatches)
        return;

    // 先撤没人再看的目录, 再加新目录。两个用户看同一目录时只挂一份监视。
    for (auto it = m_activeWatches.begin(); it != m_activeWatches.end();)
    {
        if (desired.count(*it))
        {
            ++it;
            continue;
        }
        m_fileWatcher.removePath(*it);
        it = m_activeWatches.erase(it);
    }
    for (const auto &root : desired)
    {
        if (m_activeWatches.count(root))
            continue;
        if (!JZFileInfo(root).isDir())
        {
            jzWarning() << "工作区不是目录, 不监视:" << root.c_str();
            continue;
        }
        if (m_fileWatcher.addPath(root))
        {
            m_activeWatches.insert(root);
            jzInfo().noquote().nospace() << "工作区文件监视: " << root;
        }
        else
            jzWarning() << "工作区监视启动失败:" << root.c_str();
    }
}

void JZAgentCli::onWorkspaceFileChanged(const std::string &path, const std::string &kind)
{
    if (path.empty())
        return;
    bool any = false;
    {
        std::lock_guard<std::mutex> lock(m_watchMutex);
        // 一条变动可能落在多个用户的工作区里(目录嵌套), 各自记一份。
        // 只发属于该用户工作区的相对路径 —— 绝不把绝对路径或别人的目录推给前端。
        for (const auto &kv : m_watchRoots)
        {
            const std::string &root = kv.second;
            if (root.empty() || path.size() <= root.size()
                || path.compare(0, root.size(), root) != 0
                || path[root.size()] != '/')
                continue;
            const std::string rel = path.substr(root.size() + 1);
            if (rel.empty())
                continue;
            auto &perUser = m_pendingFiles[kv.first];
            perUser[rel] = kind;   // 同一路径短时间内多种事件只留最后一种
            if (perUser.size() > 200)
                perUser.erase(perUser.begin());   // 防一次批量落盘把包撑爆
            any = true;
        }
    }
    if (any && m_watchTimer && !m_watchTimer->isActive())
        m_watchTimer->start(1000);
}

void JZAgentCli::flushWorkspaceFiles()
{
    std::map<std::string, std::map<std::string, std::string>> batch;
    std::map<std::string, std::string> roots;
    {
        std::lock_guard<std::mutex> lock(m_watchMutex);
        batch.swap(m_pendingFiles);
        roots = m_watchRoots;
    }
    if (!m_hub)
        return;
    for (const auto &user : batch)
    {
        auto it = roots.find(user.first);
        if (it == roots.end() || it->second.empty())   // 用户此刻已停止监视: 丢掉过期提示
            continue;
        std::vector<std::string> paths, kinds;
        paths.reserve(user.second.size());
        kinds.reserve(user.second.size());
        for (const auto &kv : user.second)
        {
            paths.push_back(kv.first);
            kinds.push_back(kv.second);
        }
        m_hub->sendWorkspaceFiles(user.first, it->second, paths, kinds);
    }
}

void JZAgentCli::clearWorkspaceWatches()
{
    if (m_watchTimer)
        m_watchTimer->stop();
    {
        std::lock_guard<std::mutex> lock(m_watchMutex);
        m_watchRoots.clear();
        m_pendingFiles.clear();
    }
    for (const auto &dir : m_activeWatches)
        m_fileWatcher.removePath(dir);
    m_activeWatches.clear();
}

void JZAgentCli::applyLlmConfig(const jz_hub::LlmConfig &llm)
{
    // 定义真源在 server(config.json 的 llm): cli 配置文件里没有 llm 段, 这里整体替换。
    // 只影响之后拿到的任务; 正在跑的任务各自持有自己的 JZAgent, 不会被改到一半。
    std::vector<JZCliModelEntry> entries;
    for (const auto &m : llm.models)
    {
        JZCliModelEntry e;
        e.name = str_trimmed(m.name);
        e.url = str_trimmed(m.url);
        e.token = str_trimmed(m.token);
        e.contextWindow = m.contextWindow;
        e.thinking = str_trimmed(m.thinking);
        e.vision = m.vision;
        e.body = m.body;
        if (e.name.empty() || e.url.empty() || e.contextWindow <= 0)
        {
            jzWarning().noquote().nospace() << "模型配置被忽略(缺 name/url/contextWindow): " << e.name;
            continue;
        }
        entries.push_back(e);
    }
    if (entries.empty())
    {
        jzWarning() << "server 下发的模型清单为空, 保留 cli 当前模型配置";
        return;
    }

    m_config.model.models = entries;
    m_config.selectedModel = str_trimmed(llm.selected);
    if (m_config.selectedModel.empty() || !m_config.model.find(m_config.selectedModel))
        m_config.selectedModel = m_config.model.models.front().name;

    if (llm.netTimeoutMs > 0)
        m_config.model.netTimeout = llm.netTimeoutMs;

    const std::string think = str_toLower(str_trimmed(llm.thinking));
    if (think == "on" || think == "true" || think == "1")
        m_config.model.thinkMode = ThinkMode::On;
    else if (think == "off" || think == "false" || think == "0")
        m_config.model.thinkMode = ThinkMode::Off;
    else
        m_config.model.thinkMode = ThinkMode::Auto;

    if (!llm.body.empty())
    {
        Json::Value body;
        Json::Reader reader;
        if (reader.parse(llm.body, body) && body.isObject())
            m_config.model.extraBody = body;
        else
            jzWarning() << "server 下发的 llm.body 不是合法 JSON 对象, 已忽略";
    }
    else
        m_config.model.extraBody = Json::Value(Json::objectValue);

    std::string names;
    for (const auto &m : m_config.model.models)
        names += (names.empty() ? "" : ", ") + m.name;
    agentLog("模型清单(server 下发): 默认=" + m_config.selectedModel + "  候选=" + names);
}

void JZAgentCli::applySearchConfig(const jz_hub::SearchConfig &search)
{
    // 定义真源在 server(config.json 的 search): cli 配置文件里不再有 searchUrl, 这里整体替换。
    // 只影响之后拿到的任务; 正在跑的任务各自持有自己的 JZAgent, 不会被改到一半。
    if (search.sources.empty())
    {
        m_config.webSearchSources.clear();
        m_config.webSearchSourceName.clear();
        m_config.webSearchType.clear();
        m_config.webSearchUrl.clear();
        m_config.webSearchUser.clear();
        m_config.webSearchPassword.clear();
        m_config.webSearchToken.clear();
        m_config.webSearchInsecure = false;
        agentLog("搜索源(server 下发): 空清单, 停用 web_search");
        return;
    }
    // 严格按 sources[] 顺序保留所有候选源(前面的失败才回退到后面)，不做重排。
    // ⚠ 不再要求 url 非空: bing/baidu/deepseek 后端可在策略自带默认端点, 配置由后端自己解析；
    //   但 type 必填(server 已校验, 这里再兜底过滤一次)。
    vector<jz_hub::SearchSource> ordered;
    for (const auto &s : search.sources)
        if (!s.name.empty() && !s.type.empty())
            ordered.push_back(s);
    if (ordered.empty())
    {
        jzWarning() << "server 下发的搜索源缺 name/type, 已忽略";
        return;
    }

    m_config.webSearchSources = ordered;
    const jz_hub::SearchSource &first = ordered.front();
    m_config.webSearchSourceName = first.name;
    m_config.webSearchType = first.type;
    m_config.webSearchUrl = first.url;
    m_config.webSearchUser = first.user;
    m_config.webSearchPassword = first.password;
    m_config.webSearchToken = first.token;
    m_config.webSearchInsecure = false;
    string names;
    for (const auto &s : ordered)
    {
        names += (names.empty() ? "" : " -> ") + s.name + "(" + s.type + ")";
        if (s.insecure)
            m_config.webSearchInsecure = true;
    }
    agentLog("搜索源(server 下发, 按序回退): " + names);
}

void JZAgentCli::applyNodeConfig(const std::vector<jz_hub::CliNode> &nodes)
{
    // 包类型要两端一致: 不注册的话收到的 execResult 会被当成 unknown packet 丢掉
    JZAgentNodePacketInit();

    // 目标清单: name/host 必填(server 侧已校验, 这里只兜底), port 缺省 7500
    std::vector<JZCliNodeConfig> want;
    want.reserve(nodes.size());
    for (const jz_hub::CliNode &n : nodes)
    {
        if (n.name.empty() || n.host.empty())
        {
            jzWarning() << "节点配置缺 name/host, 已跳过:" << n.name.c_str();
            continue;
        }
        JZCliNodeConfig c;
        c.id = n.id;
        c.name = n.name;
        c.host = n.host;
        c.port = n.port > 0 ? n.port : 7500;
        c.token = n.token;
        c.rootDir = n.rootDir;      // 空 = 用 node 自己配置里的(节点 helloAck 会上报真实值)
        want.push_back(c);
    }

    // 与现有连接做差集: 名字/地址/端口/token/rootDir 全同才算"没变"(改了 token 或 rootDir
    // 必须重连才生效)
    std::vector<JZNodeLink *> keep;
    std::vector<JZCliNodeConfig> create;
    std::vector<JZNodeLink *> stale;
    for (JZNodeLink *link : m_nodeLinks)
        if (link)
            stale.push_back(link);

    for (const JZCliNodeConfig &w : want)
    {
        JZNodeLink *reuse = nullptr;
        for (std::vector<JZNodeLink *>::iterator it = stale.begin(); it != stale.end(); ++it)
        {
            const JZNodeLink::Config &old = (*it)->config();
            // ⚠ rootDir 比的是**节点实际在用的**(*it->rootDir(), 来自 helloAck)与这份配置的
            //   期望值: node 自己改了 config.json 而 server 那份没跟着改时也要重连, 否则
            //   env 里打给模型的工作目录一直是旧的。两边都空 = 还没上报, 等价于旧行为。
            if (old.name == w.name && old.host == w.host && old.port == w.port &&
                old.token == w.token && (*it)->rootDir() == w.rootDir)
            {
                reuse = *it;
                stale.erase(it);
                break;
            }
        }
        if (reuse)
            keep.push_back(reuse);
        else
            create.push_back(w);
    }

    // 没了/变了的: 先停掉在跑的命令再销毁 —— 不能悄悄改走本地, 模型要看到"这个节点没了"
    for (JZNodeLink *link : stale)
    {
        jzInfo() << "节点已从后台移除或改动, 断开连接:" << link->config().name.c_str();
        link->cancelRunning(nullptr);
        link->deleteLater();
    }

    m_nodeLinks = keep;
    for (const JZCliNodeConfig &nc : create)
    {
        JZNodeLink::Config cfg;
        cfg.id = nc.id;
        cfg.name = nc.name;
        cfg.host = nc.host;
        cfg.port = nc.port;
        cfg.token = nc.token;

        auto *link = new JZNodeLink(cfg, m_config.agentName, this);
        // 同一台 cli 的 hub 与各 nodeLink 共属一个逻辑端点, 共享同一张全局路由表
        if (m_hub && m_hub->fileTrans())
            link->shareRouteStore(m_hub->routeStore());
        m_nodeLinks.push_back(link);
        link->connectToNode();
    }

    // 任务层按 m_config.nodes 决定挂不挂 remote_ssh: 下一个任务就生效
    // (改配置时正在跑的会话不受影响, 它手里的工具已按旧清单建好)
    m_config.nodes = want;

    if (m_nodeLinks.empty())
        jzInfo() << "远端节点: 无(纯本地执行)";
    else
    {
        std::string names;
        for (JZNodeLink *link : m_nodeLinks)
            names += (names.empty() ? "" : ", ") + link->config().name + "(" +
                     link->config().host + ":" + std::to_string(link->config().port) + ")";
        jzInfo() << "远端节点:" << names.c_str();
    }

    // 立刻让下一次心跳带上新清单(后台页/管理端不用等 5s)
    syncHubState();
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
    for (const auto &m : m_config.model.models)
        if (m.contextWindow > 0)
            cfg.modelWindows[m.name] = m.contextWindow;
    cfg.host = m_config.server.host;
    cfg.port = m_config.server.port;
    cfg.hubToken = m_config.server.hubToken;   // 传输层口令(所有 cli 共用)
    cfg.token = m_config.server.token;         // 这台 cli 自己的接入 token(hello 里上报)

    m_hub = new JZHubLink(cfg, this);
    m_hub->setNodesProvider([this]() { return nodesStruct(); });
    // 远端节点的定义真源在 server(后台「CLI」页): cli 不再读自己的配置, 只认这里下发的清单
    m_hub->setNodeConfigHandler([this](const std::vector<jz_hub::CliNode> &nodes)
    {
        applyNodeConfig(nodes);
    });
    // 模型清单同理: 真源在 server(config.json 的 llm), cli 配置文件里不再有 llm 段
    m_hub->setLlmConfigHandler([this](const jz_hub::LlmConfig &llm)
    {
        applyLlmConfig(llm);
    });
    // 搜索源同理: 真源在 server(config.json 的 search), cli 配置文件里不再有 searchUrl
    m_hub->setSearchConfigHandler([this](const jz_hub::SearchConfig &search)
    {
        applySearchConfig(search);
    });
    // bot 定义同理: 真源在 server, cli 只按包落盘(bots/<userId>/bot.json + 专属 skills)
    m_hub->setBotConfigHandler([this](const std::vector<jz_hub::BotPackage> &bots)
    {
        applyBotConfig(bots);
    });
    // 控制台当前工作区(按用户): 只启停文件监视, 不改任务 rootDir
    m_hub->setWorkspaceHandler([this](const std::string &userId, const std::string &rootDir)
    {
        applyWorkspace(userId, rootDir);
    });
    m_hub->setTaskSubmitHandler([this](const std::string &taskId,
                                       const jz_hub::TaskSubmitBody &body)
    {
        onHubTaskSubmit(taskId, body);
    });
    m_hub->setTaskCancelHandler([this](const std::string &taskId) { onHubTaskCancel(taskId); });
    m_hub->setResetHandler([this](const std::string &scope) { onHubReset(scope); });
    // 群聊/控制台插队(普通排队): addPendingRequest —— 随工具/回复完成后一起提交, 不打断当前轮。
    // 落一条 user_msg 事件让控制台会话区也能看到这句(server 端不重复写, 未命中时由
    // taskInputMiss 的 recordContinue 补写)。未命中在跑任务(竞态窗口, 任务已结束/未开始)
    // 不丢弃也不报错: 回传 server, 由它补 recordContinue。
    m_hub->setTaskInputHandler([this](const std::string &taskId, const std::string &text)
    {
        for (JZAgentCliTask *w : m_tasks)
        {
            if (w->taskId() == taskId && w->busy() && w->agent())
            {
                w->agent()->addPendingRequest(text);
                jz_hub::TaskEventData d;
                d.text = text;
                w->pushEvent("user_msg", d);
                return;
            }
        }
        agentLog("taskInput 未命中在跑任务, 回传 server 补提交: " + taskId);
        m_hub->sendTaskInputMiss(taskId, text);
    });
    // 打断在跑任务(用户语义打断 / 群聊单轮超时共用): 提示词由 server 下发, cli 不写死。
    // interruptRun = abortRun(关在途 LLM/工具, 保持会话与历史) + 禁工具 + 起一个收尾轮。
    m_hub->setTaskInterruptHandler([this](const std::string &taskId, const std::string &text)
    {
        for (JZAgentCliTask *w : m_tasks)
        {
            if (w->taskId() == taskId && w->busy() && w->agent())
            {
                agentLog("taskInterrupt: " + taskId);
                w->interruptRun(text);
                return;
            }
        }
        agentLog("taskInterrupt 未命中在跑任务: " + taskId);
    });
    // 管理台的文件树: 在**本机**执行 server 发来的文件操作, 结果原样带回
    m_hub->setFsHandler([this](const std::string &op, const jz_hub::FsReqBody &body,
                               const JZByteArray &data)
    {
        JZHubLink::FsResult r;
        onHubFs(op, body, data, r);
        return r;
    });
    m_hub->setStateHandler([this]()
    {
        if (!m_hub)
            return;
        if (m_hub->online())
            jzInfo().noquote().nospace() << "控制面就绪(受 server 调度): " << m_config.server.host
                                         << ":" << m_config.server.port;
        else
        {
            // 掉线/对端重启: 所有工作区监视立刻全停 —— 变动包发不出去, 继续扫盘没意义。
            // 重连后 server 会按当时仍在线的用户重新下发工作区, 不用自己恢复。
            clearWorkspaceWatches();
            if (!m_hub->lastError().empty())
                jzWarning().noquote().nospace() << "控制面不可用: " << m_hub->lastError();
        }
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

void JZAgentCli::onHubTaskSubmit(const std::string &taskId, const jz_hub::TaskSubmitBody &body)
{
    // 增量上下文优化: server 先只发 contextId + contextHash, 不带全量历史。
    // 命中本地缓存 → 把缓存快照填进 body.context, 后面走与全量相同的加载 + hash 校验;
    // 未命中/指纹不符 → 回 contextMiss 请 server 全量推一次, **不建任务对象也不判失败**。
    // 放在这里(而不是 runTask 里)是因为 runTask 的 respond 回调负责释放任务对象,
    // 提前 return 会漏掉 releaseTask 占死队列槽位。
    jz_hub::TaskSubmitBody resolved = body;
    if (body.contextIncremental)
    {
        jz_hub::TaskContext cached;
        const bool hit = m_contextCache.load(body.contextId, cached) &&
                         !cached.contextHash.empty() && cached.contextHash == body.contextHash;
        if (hit)
        {
            resolved.context = JZOptional<jz_hub::TaskContext>::Some(cached);
            // 保持 contextIncremental=true: 标记这份 context 来自本地缓存而非 server 全量。
            // 若 runTask 加载后重算 hash 仍不符(缓存基线被污染), 回 contextMiss 让 server
            // 全量兜底, 而不是直接判失败 —— 这样也能自愈旧版本遗留的残缺缓存。
            agentLog("增量上下文: 命中本地缓存, 历史 " +
                     std::to_string(cached.history.size()) + " 条");
        }
        else
        {
            agentLog("增量上下文: 本地缓存未命中/指纹不符, 请求 server 全量: " + body.contextId);
            if (m_hub)
                m_hub->sendContextMiss(taskId);
            return;
        }
    }
    else if (!body.contextId.empty() && body.context.isSome() &&
             !body.context.value().history.empty())
    {
        // 全量下发(server 权威快照): 重建本地缓存基线, 使缓存 history 与末尾 contextHash 自洽。
        // 否则之后 onLLMHistory 只追加增量, 缓存会缺基线而 hash 仍是完整的 → 下次增量命中必失败。
        m_contextCache.replace(body.contextId, body.context.value());
    }

    // 提交统一走 submitTask 调度: 有空闲队列立即跑, 全忙进 FIFO 排队(maxPending 上限)。
    // ⚠ submitTask 的"排队已满/参数错"是**同步**回调的, 那时在跑的任务还没结束 ——
    //   所以失败时要把 m_currentTaskId 恢复成上一个值, 否则在跑任务的事件会丢 id。
    const std::string prev = m_currentTaskId;
    m_currentTaskId = taskId;

    const std::string tid = taskId;
    submitTask(resolved, [this, tid, prev](const jz_hub::TaskEndResult &res)
    {
        // 增量命中后 runTask 重算校验不过的内部哨兵: 回 contextMiss 请 server 全量重发,
        // 不发 taskEnd / 不判失败。respond 已被调用, 任务对象照常释放, 不漏队列槽位。
        if (res.status == "__context_miss__")
        {
            if (m_hub)
                m_hub->sendContextMiss(tid);
            m_currentTaskId = prev;
            syncHubState();
            return;
        }
        if (m_hub)
            m_hub->sendTaskEnd(tid, res);

        const bool earlyFail = res.status.empty();   // 同步失败只带 error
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
        jz_hub::TaskEndResult r;
        r.status = "cancelled";
        r.error = "任务在排队中被取消";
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
bool JZAgentCli::onHubFs(const std::string &op, const jz_hub::FsReqBody &body,
                         const JZByteArray &data, JZHubLink::FsResult &out)
{
    out = JZHubLink::FsResult();
    const std::string path = body.path;

    if (op == "list")
    {
        // defaultDir: 没给 path 时从哪开始(一般就是这台 cli 的工作区)
        JZFileOps::ListResult r;
        if (!JZFileOps::list(path, body.defaultDir.empty() ? m_config.rootDir : body.defaultDir,
                             r, out.error))
            return false;
        out.list.path = r.path;
        out.list.parent = r.parent;
        out.list.home = r.home;
        out.list.drives = r.drives;
        for (const auto &d : r.dirs)
        {
            jz_hub::FsDirEntry e;
            e.name = d.name;
            e.path = d.path;
            out.list.dirs.push_back(e);
        }
        for (const auto &f : r.files)
        {
            jz_hub::FsFileEntry e;
            e.name = f.name;
            e.path = f.path;
            e.size = f.size;
            e.mtime = f.mtime;
            out.list.files.push_back(e);
        }
        out.ok = true;
        return true;
    }
    if (op == "read")
    {
        int64_t maxBytes = body.maxBytes;
        if (maxBytes <= 0)
            maxBytes = 160 * 1024;      // 网页预览可用量(调用方一般显式给)
        if (maxBytes > 8 * 1024 * 1024)
            maxBytes = 8 * 1024 * 1024; // 控制面单包上限 10MB, 留余量给包头和 path
        const int64_t offset = body.offset > 0 ? body.offset : 0;
        if (!JZFileOps::readFile(path, maxBytes, out.data, out.size, out.mtime, out.truncated,
                                 out.error, offset))
            return false;
        out.ok = true;
        return true;
    }
    if (op == "write")
    {
        // root 空 = 落到这台 cli 的工作区; 给 root 时由 JZFileOps 强制只写工作区内
        const std::string root = body.root.empty() ? m_config.rootDir : body.root;
        const std::string bytes(data.constData(), data.size());
        if (!JZFileOps::writeFile(root, path, bytes, body.offset,
                                  out.change.path, out.size, out.error))
            return false;
        out.change.kind = "file";
        out.ok = true;
        return true;
    }
    if (op == "upload")
    {
        // 上传固定落在本机工作区的 .jzagent/upload/<taskId>/ 下: 目录按需创建, 不由调用方指定路径。
        // defaultDir 复用为 taskId(单层合法名, 空 = 直接落在 upload/ 根)。
        const std::string root = m_config.rootDir;
        const std::string taskId = body.defaultDir;
        const std::string name = body.name;
        if (!taskId.empty() && !JZFileOps::validEntryName(taskId))
        {
            out.error = "taskId 不合法: " + taskId;
            return false;
        }
        if (!JZFileOps::validEntryName(name))
        {
            out.error = "文件名不合法: " + name;
            return false;
        }
        std::string dir = root + "/.jzagent/upload";
        if (!taskId.empty())
            dir += "/" + taskId;
        JZDir mk;
        if (!mk.mkpath(dir))
        {
            out.error = "创建上传目录失败: " + dir;
            return false;
        }
        const std::string bytes(data.constData(), data.size());
        if (!JZFileOps::writeFile(root, dir + "/" + name, bytes, body.offset,
                                  out.change.path, out.size, out.error))
            return false;
        out.change.kind = "file";
        out.ok = true;
        return true;
    }
    if (op == "create")
    {
        const bool isDir = body.kind.empty() || body.kind == "dir";
        std::string outPath;
        if (!JZFileOps::create(body.root, body.dir, body.name, isDir, outPath, out.error))
            return false;
        out.change.path = outPath;
        out.change.kind = isDir ? "dir" : "file";
        out.ok = true;
        return true;
    }
    if (op == "rename")
    {
        std::string outPath;
        if (!JZFileOps::renamePath(body.root, path, body.name, outPath, out.error))
            return false;
        out.change.path = outPath;
        out.change.kind = "file";
        out.ok = true;
        return true;
    }
    if (op == "delete")
    {
        if (!JZFileOps::remove(body.root, path, out.error))
            return false;
        out.change.path = path;
        out.change.kind = "file";
        out.ok = true;
        return true;
    }
    if (op == "copy" || op == "move")
    {
        std::string outPath;
        const bool ok = (op == "copy")
            ? JZFileOps::copyTo(body.root, path, body.dir, body.name, outPath, out.error)
            : JZFileOps::moveTo(body.root, path, body.dir, body.name, outPath, out.error);
        if (!ok)
            return false;
        out.change.path = outPath;
        out.change.kind = JZFileInfo(outPath).isDir() ? "dir" : "file";
        out.ok = true;
        return true;
    }

    out.error = "不支持的文件操作: " + op;
    return false;
}

std::vector<jz_hub::NodeInfo> JZAgentCli::nodesStruct() const
{
    std::vector<jz_hub::NodeInfo> nodes;
    for (JZNodeLink *link : m_nodeLinks)
    {
        jz_hub::NodeInfo n;
        n.id = link->config().id;
        n.name = link->config().name;
        n.target = link->config().host + ":" + std::to_string(link->config().port);
        n.online = link->online();
        n.busy = link->busy();
        n.nodeName = link->nodeName();
        n.rootDir = link->rootDir();
        n.shell = link->shell();
        n.error = link->lastError();
        nodes.push_back(n);
    }
    return nodes;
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

std::string JZAgentCli::nodeRootDir(const std::string &name) const
{
    JZNodeLink *link = nodeLink(name);
    return link ? link->rootDir() : string();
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
        jz_hub::TaskEndResult r;
        r.status = "cancelled";
        r.error = reason;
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


