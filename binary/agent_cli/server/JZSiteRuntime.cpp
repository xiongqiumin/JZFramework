#include "JZSiteRuntime.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "JZDebug.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZSemaphore.h"
#include "JZSqlDatabase.h"
#include "JZThread.h"
#include "JZJSEngine.h"
#include "JZJSBind.h"

namespace
{

long long siteNowMs()
{
    using namespace std::chrono;
    return (long long)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string readTextFile(const std::string &path)
{
    std::ifstream ifs(path.c_str(), std::ios::binary);
    if (!ifs)
        return std::string();
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::string jsToString(JSContext *ctx, JSValue v)
{
    if (!ctx || JS_IsException(v) || JS_IsUndefined(v) || JS_IsNull(v))
        return std::string();
    const char *s = JS_ToCString(ctx, v);
    std::string out = s ? s : "";
    if (s)
        JS_FreeCString(ctx, s);
    return out;
}

// Json -> JS 对象/值(不用绑定层的 Json 转换: 数字/undefined 那条路会抛空消息异常)
JSValue jsonToJs(JSContext *ctx, const Json::Value &v)
{
    if (v.isNull())
        return JS_NULL;
    if (v.isBool())
        return JS_NewBool(ctx, v.asBool());
    if (v.isInt())
        return JS_NewInt32(ctx, v.asInt());
    if (v.isUInt())
        return JS_NewInt32(ctx, (int)v.asUInt());
    if (v.isDouble())
        return JS_NewFloat64(ctx, v.asDouble());
    if (v.isString())
    {
        const std::string s = v.asString();
        return JS_NewStringLen(ctx, s.data(), s.size());
    }
    if (v.isArray())
    {
        JSValue arr = JS_NewArray(ctx);
        for (Json::ArrayIndex i = 0; i < v.size(); ++i)
            JS_SetPropertyUint32(ctx, arr, i, jsonToJs(ctx, v[i]));
        return arr;
    }
    if (v.isObject())
    {
        JSValue obj = JS_NewObject(ctx);
        for (auto it = v.begin(); it != v.end(); ++it)
        {
            const std::string key = it.key().asString();
            JS_SetPropertyStr(ctx, obj, key.c_str(), jsonToJs(ctx, *it));
        }
        return obj;
    }
    return JS_NULL;
}

std::string randomToken()
{
    static const char *kHex = "0123456789abcdef";
    std::random_device rd;
    std::mt19937_64 gen(((long long)rd() << 32) ^ (long long)siteNowMs());
    std::string s;
    for (int i = 0; i < 8; ++i)
    {
        unsigned long long v = gen();
        for (int j = 0; j < 8; ++j)
            s.push_back(kHex[(v >> (j * 4)) & 0xF]);
    }
    return s;
}

} // namespace

// ===========================================================================
// 一个页面应用 = 一条线程 + 一份引擎
//   server.js 只做"数据面": 拿 ctx、返回页面/接口内容; **不提供 fetch** —— 它不主动拉数据,
//   数据由 server 通过数据 API 中转(浏览器那边自己 fetch)。
// ===========================================================================
class JZSiteApp : public JZThread
{
public:
    JZSiteApp(std::string dir, int timeoutMs);
    ~JZSiteApp() override;

    const std::string &dir() const { return m_dir; }
    bool isFailed() const { return m_failed.load(); }
    const std::string &loadError() const { return m_loadError; }

    bool waitReady(int timeoutMs, std::string &error);
    void invoke(const Json::Value &request, JZSiteResponse &out, int timeoutMs);
    void stopAndWait();

protected:
    void run() override;

private:
    bool loadApp(std::string &error);
    bool invokeLocal(const Json::Value &request, JZSiteResponse &out);
    std::string scriptPath() const;

    std::string m_dir;
    int m_timeoutMs;
    JZJSEngine m_engine;
    std::string m_loadError;
    bool m_hasRender = false;
    bool m_hasHandle = false;

    std::mutex m_readyMutex;
    std::condition_variable m_readyCv;
    bool m_ready = false;
    std::atomic<bool> m_failed{false};
    std::atomic<bool> m_stopping{false};
};

JZSiteApp::JZSiteApp(std::string dir, int timeoutMs)
    : m_dir(std::move(dir)), m_timeoutMs(timeoutMs), m_engine(this)
{
}

JZSiteApp::~JZSiteApp() = default;

std::string JZSiteApp::scriptPath() const
{
    // ⚠ JZDir::exists(path) 判的是**目录**(内部走 dirExists), 判文件要用 JZFile::exists
    const std::string dist = m_dir + "/dist/server.js";
    if (JZFile::exists(dist))
        return dist;
    const std::string plain = m_dir + "/server.js";
    if (JZFile::exists(plain))
        return plain;
    return std::string();
}

void JZSiteApp::run()
{
    std::string error;
    if (!loadApp(error))
    {
        m_loadError = error;
        m_failed.store(true);
        {
            std::lock_guard<std::mutex> lock(m_readyMutex);
            m_ready = true;
        }
        m_readyCv.notify_all();
        jzWarning().noquote() << "[site] 应用加载失败 " << m_dir << ": " << error;
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_readyMutex);
        m_ready = true;
    }
    m_readyCv.notify_all();

    // 事件循环: 请求投递(runOnThread)、引擎自己的 setTimeout/setInterval 都靠它泵
    JZThread::exec();

    m_engine.clearInterrupt();
    m_engine.deinit();
    jzInfo().noquote() << "[site] 应用已释放 " << m_dir;
}

bool JZSiteApp::waitReady(int timeoutMs, std::string &error)
{
    std::unique_lock<std::mutex> lock(m_readyMutex);
    if (!m_readyCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this]() { return m_ready; }))
    {
        error = "应用启动超时(等待引擎就绪)";
        return false;
    }
    if (m_failed.load())
    {
        error = m_loadError.empty() ? std::string("应用加载失败") : m_loadError;
        return false;
    }
    return true;
}

bool JZSiteApp::loadApp(std::string &error)
{
    const std::string script = scriptPath();
    if (script.empty())
    {
        error = "目录里没有 dist/server.js(也没有 server.js)";
        return false;
    }

    m_engine.setWorkDir(m_dir);
    m_engine.init();

    // 页面 JS 里**不注册任何宿主能力**(没有 kv/fs/net/fetch):
    //   它的职责只是"拿 ctx、返回内容"; 数据读写由 server 的数据 API 中转(见 onApiSiteData),
    //   浏览器里的页面自己 fetch 那条 API。
    JSValue global = m_engine.globalObject();

    const std::string code = readTextFile(script);
    if (code.empty())
    {
        error = "脚本为空或读不出来: " + script;
        return false;
    }
    m_engine.eval(code);
    if (m_engine.status() == Engine_error)
    {
        error = "脚本执行失败: " + m_engine.runtimeError();
        return false;
    }

    JSContext *ctx = m_engine.context();
    JSValue renderFn = m_engine.getProperty(global, "render");
    JSValue handleFn = m_engine.getProperty(global, "handle");
    m_hasRender = JS_IsFunction(ctx, renderFn);
    m_hasHandle = JS_IsFunction(ctx, handleFn);
    JS_FreeValue(ctx, renderFn);
    JS_FreeValue(ctx, handleFn);
    if (!m_hasRender && !m_hasHandle)
    {
        error = "脚本里既没有 render(ctx) 也没有 handle(ctx)";
        return false;
    }

    jzInfo().noquote() << "[site] 应用已加载 " << script;
    return true;
}

void JZSiteApp::invoke(const Json::Value &request, JZSiteResponse &out, int timeoutMs)
{
    if (m_failed.load())
    {
        out.status = 503;
        out.error = m_loadError;
        out.body = m_loadError;
        return;
    }

    auto result = std::make_shared<JZSiteResponse>();
    auto done = std::make_shared<JZSemaphore>();
    auto req = std::make_shared<Json::Value>(request);
    // ⚠ 超时后这个 lambda 仍可能稍后执行 ⇒ 捕获的一律是 shared_ptr/值, 不碰调用方栈
    runOnThread(this, [this, req, result, done]() {
        invokeLocal(*req, *result);
        done->release();
    });

    if (!done->tryAcquire(1, timeoutMs + 1000))
    {
        out.status = 504;
        out.error = "请求超时(引擎仍在执行, 已放弃等待)";
        out.body = out.error;
        return;
    }
    out = *result;
}

bool JZSiteApp::invokeLocal(const Json::Value &request, JZSiteResponse &out)
{
    out.status = 500;
    out.ok = false;

    const std::string method = request.get("method", "GET").asString();
    const char *fname = (method != "GET" && m_hasHandle) ? "handle" : "render";

    m_engine.clearInterrupt();
    m_engine.setInterruptDeadline(m_timeoutMs);   // 死循环/超长计算由 quickjs 中断钩子兜住

    JSContext *ctx = m_engine.context();
    JSValue arg = jsonToJs(ctx, request);
    std::vector<JZJSValuePtr> ret = m_engine.callFunction(fname, {m_engine.makeValuePtr(arg)});

    m_engine.clearInterrupt();

    if (ret.empty())
    {
        out.error = "JS 调用失败: " + m_engine.runtimeError();
        if (out.error.find("interrupted") != std::string::npos)
        {
            // 抢占式中断打回来的: 这是"脚本跑太久", 不是脚本有 bug —— 给 504 + 人话
            out.status = 504;
            out.contentType = "text/html; charset=utf-8";
            out.body = "<!doctype html><meta charset=\"utf-8\"><h1>页面脚本执行超时</h1>"
                       "<p>单次执行超过 " + std::to_string(m_timeoutMs) +
                       "ms, 已被中断。请检查页面 JS 里有没有死循环/超大计算。</p>";
        }
        else
        {
            out.contentType = "text/plain; charset=utf-8";
            out.body = out.error;
        }
        // 中断/异常都把引擎置成了 Engine_error。**不要**用 resetUncaughtError():
        //   它最后是 setStatus(Engine_pause), 而状态机只允许 error -> none(见 JZJSEngine::setStatus),
        //   Debug 下会直接断言崩溃(踩过)。用 stop() -> start() 走合法路径复位。
        if (m_engine.status() == Engine_error)
        {
            m_engine.stop();      // error -> none
            m_engine.start();     // none  -> running(顺带重启引擎定时器)
        }
        return false;
    }

    JSValue v = ret[0].get();
    if (JS_IsUndefined(v) || JS_IsNull(v))
    {
        out.status = 200;
        out.contentType = "text/html; charset=utf-8";
        out.body.clear();
        out.ok = true;
        return true;
    }

    if (JS_IsString(v))
    {
        out.status = 200;
        out.contentType = "text/html; charset=utf-8";
        out.body = jsToString(ctx, v);
        out.ok = true;
        return true;
    }

    // 非字符串: 按 { status, html|json, contentType } 解释
    JSValue jsonStr = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    const std::string text = jsToString(ctx, jsonStr);
    JS_FreeValue(ctx, jsonStr);

    Json::Value r;
    Json::Reader reader;
    if (!reader.parse(text, r) || !r.isObject())
    {
        out.error = "JS 返回值既不是字符串也不是对象: " + text.substr(0, 200);
        out.contentType = "text/plain; charset=utf-8";
        out.body = out.error;
        if (m_engine.status() == Engine_error)
        {
            m_engine.stop();
            m_engine.start();
        }
        return false;
    }

    out.status = r.get("status", 200).asInt();
    if (r.isMember("html"))
    {
        out.contentType = r.get("contentType", "text/html; charset=utf-8").asString();
        out.body = r["html"].asString();
    }
    else if (r.isMember("json"))
    {
        out.contentType = r.get("contentType", "application/json; charset=utf-8").asString();
        out.body = Json::FastWriter().write(r["json"]);
    }
    else
    {
        out.contentType = r.get("contentType", "application/json; charset=utf-8").asString();
        out.body = Json::FastWriter().write(r);
    }
    out.ok = true;
    return true;
}

void JZSiteApp::stopAndWait()
{
    if (m_stopping.exchange(true))
        return;

    // 引擎可能正卡在一段死循环里: 先 abortSoon(只动原子量, 跨线程安全), 再投递 quit
    m_engine.abortSoon();
    m_engine.setInterruptDeadline(500);

    runOnThread(this, [this]() { this->quit(); });
    wait();     // join: run() 里 exec() 退出后销毁引擎
}

// ===========================================================================
// 运行时: 引擎表 + 数据 API(按 app 分库) + 空闲回收
// ===========================================================================
struct JZSiteRuntime::Impl
{
    struct Entry
    {
        std::shared_ptr<JZSiteApp> app;
        long long lastUsed = 0;
        int refs = 0;
    };

    struct AppRec
    {
        std::string dir;
        std::string token;
    };

    struct KvConn
    {
        JZSqlDatabase db;
        std::mutex mu;
        bool ready = false;
        std::string error;
    };

    mutable std::mutex mutex;
    std::map<std::string, Entry> apps;          // appKey -> 引擎实例
    std::map<std::string, AppRec> recs;         // appKey -> 目录/token(引擎释放后仍保留)
    std::map<std::string, std::string> byToken; // token -> appKey
    std::map<std::string, std::shared_ptr<KvConn>> kvs;   // appKey -> SQLite(HTTP 线程用)

    JZSiteLimits limits;
    std::string apiBase;

    std::thread janitor;
    std::condition_variable janitorCv;
    std::mutex janitorMutex;
    bool stopped = false;

    ~Impl() { stopJanitor(); }

    void stopJanitor()
    {
        {
            std::lock_guard<std::mutex> lock(janitorMutex);
            stopped = true;
        }
        janitorCv.notify_all();
        if (janitor.joinable())
            janitor.join();
    }

    void sweep()
    {
        std::vector<std::shared_ptr<JZSiteApp>> dead;
        const long long now = siteNowMs();
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto it = apps.begin(); it != apps.end();)
            {
                Entry &e = it->second;
                if (e.refs == 0 && now - e.lastUsed >= (long long)limits.idleMs)
                {
                    dead.push_back(e.app);
                    it = apps.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        for (auto &app : dead)
        {
            jzInfo().noquote() << "[site] 空闲释放 " << app->dir();
            app->stopAndWait();
        }
    }

    bool makeRoom()
    {
        std::shared_ptr<JZSiteApp> victim;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if ((int)apps.size() < limits.maxApps)
                return true;
            auto best = apps.end();
            for (auto it = apps.begin(); it != apps.end(); ++it)
            {
                if (it->second.refs != 0)
                    continue;
                if (best == apps.end() || it->second.lastUsed < best->second.lastUsed)
                    best = it;
            }
            if (best == apps.end())
                return false;
            victim = best->second.app;
            apps.erase(best);
        }
        victim->stopAndWait();
        return true;
    }

    std::string ensureRec(const std::string &appKey, const std::string &appDir)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = recs.find(appKey);
        if (it == recs.end())
        {
            AppRec rec;
            rec.dir = appDir;
            rec.token = randomToken();
            byToken[rec.token] = appKey;
            it = recs.insert(std::make_pair(appKey, rec)).first;
        }
        else if (!appDir.empty())
        {
            it->second.dir = appDir;
        }
        return it->second.token;
    }

    std::string resolveDir(const std::string &appKey)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = recs.find(appKey);
        return it == recs.end() ? std::string() : it->second.dir;
    }

    std::shared_ptr<KvConn> kvOf(const std::string &appKey, const std::string &dir)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = kvs.find(appKey);
        if (it != kvs.end())
            return it->second;

        auto conn = std::make_shared<KvConn>();
        const std::string dataDir = dir + "/data";
        JZDir().mkpath(dataDir);
        if (!conn->db.open(dataDir + "/app.db"))
        {
            conn->error = "打不开 kv 库: " + conn->db.lastError();
        }
        else
        {
            conn->db.setBusyTimeout(3000);
            if (!conn->db.exec("PRAGMA journal_mode=WAL;"
                               "CREATE TABLE IF NOT EXISTS kv("
                               "  key TEXT PRIMARY KEY,"
                               "  value TEXT NOT NULL,"
                               "  updated_at INTEGER NOT NULL"
                               ");"))
                conn->error = "建表失败: " + conn->db.lastError();
            else
                conn->ready = true;
        }
        kvs[appKey] = conn;
        return conn;
    }

    // 数据 API 的读/写: 不经过引擎线程(页面 JS 正卡在 fetch 里等它)
    JZSiteDataResult read(const std::string &token, const std::string &key)
    {
        JZSiteDataResult r;
        std::string appKey;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = byToken.find(token);
            if (it == byToken.end())
            {
                r.error = "未知的数据 API token";
                return r;
            }
            appKey = it->second;
        }
        auto conn = kvOf(appKey, resolveDir(appKey));
        if (!conn->ready)
        {
            r.error = conn->error;
            return r;
        }
        std::lock_guard<std::mutex> lock(conn->mu);
        JZSqlQuery q;
        if (!q.prepare(conn->db, "SELECT value FROM kv WHERE key=?"))
        {
            r.error = "查询失败: " + q.lastError();
            return r;
        }
        q.bind(1, key);
        if (!q.step())
        {
            r.ok = true;
            r.json = "null";
            return r;
        }
        r.ok = true;
        r.json = q.columnText(0);
        return r;
    }

    JZSiteDataResult write(const std::string &token, const std::string &key,
                           const std::string &value)
    {
        JZSiteDataResult r;
        std::string appKey;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = byToken.find(token);
            if (it == byToken.end())
            {
                r.error = "未知的数据 API token";
                return r;
            }
            appKey = it->second;
        }
        if (key.empty())
        {
            r.error = "key 不能为空";
            return r;
        }
        auto conn = kvOf(appKey, resolveDir(appKey));
        if (!conn->ready)
        {
            r.error = conn->error;
            return r;
        }
        std::lock_guard<std::mutex> lock(conn->mu);
        JZSqlQuery q;
        if (value.empty() || value == "null")
        {
            // 写 null = 删除: 两个原语就够(bot 不用再记一个 delete)
            if (!q.prepare(conn->db, "DELETE FROM kv WHERE key=?"))
            {
                r.error = "删除失败: " + q.lastError();
                return r;
            }
            q.bind(1, key);
            q.step();
            r.ok = true;
            return r;
        }
        if (!q.prepare(conn->db, "INSERT OR REPLACE INTO kv(key, value, updated_at) VALUES(?,?,?)"))
        {
            r.error = "写入失败: " + q.lastError();
            return r;
        }
        q.bind(1, key);
        q.bind(2, value);
        q.bind(3, (int64_t)siteNowMs());
        // ⚠ INSERT/DELETE 的 step() 返回 false 是**正常结束**(没有行可取), 不是失败:
        //   只有 isDone()==false 才是真出错(见 JZSqlQuery::step 的约定)。
        q.step();
        if (!q.isDone())
        {
            r.error = "写入失败: " + q.lastError();
            return r;
        }
        r.ok = true;
        return r;
    }

};

JZSiteRuntime::JZSiteRuntime() : m_impl(new Impl())
{
    Impl *impl = m_impl.get();
    impl->janitor = std::thread([impl]() {
        while (true)
        {
            std::unique_lock<std::mutex> lock(impl->janitorMutex);
            if (impl->janitorCv.wait_for(lock, std::chrono::seconds(5), [impl]() { return impl->stopped; }))
                break;
            lock.unlock();
            impl->sweep();
        }
    });
}

JZSiteRuntime::~JZSiteRuntime()
{
    shutdown();
}

void JZSiteRuntime::setLimits(const JZSiteLimits &limits)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->limits = limits;
}

JZSiteLimits JZSiteRuntime::limits() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->limits;
}

void JZSiteRuntime::setApiBase(const std::string &base)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    std::string b = base;
    while (!b.empty() && b[b.size() - 1] == '/')
        b.pop_back();
    m_impl->apiBase = b;
}

std::string JZSiteRuntime::apiBase() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->apiBase;
}

std::string JZSiteRuntime::apiUrlFor(const std::string &appKey, const std::string &appDir,
                                     const std::string &publicBase)
{
    const std::string token = m_impl->ensureRec(appKey, appDir);
    std::string base = publicBase;
    while (!base.empty() && base[base.size() - 1] == '/')
        base.pop_back();
    if (!base.empty())
        base += "/api/site/data";
    else
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        base = m_impl->apiBase;
    }
    if (base.empty())
        return std::string();
    return base + "/" + token;
}

int JZSiteRuntime::appCount() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return (int)m_impl->apps.size();
}

void JZSiteRuntime::shutdown()
{
    std::vector<std::shared_ptr<JZSiteApp>> all;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        for (auto &kv : m_impl->apps)
            all.push_back(kv.second.app);
        m_impl->apps.clear();
    }
    for (auto &app : all)
        app->stopAndWait();
    m_impl->stopJanitor();
}

JZSiteDataResult JZSiteRuntime::dataRead(const std::string &token, const std::string &key)
{
    return m_impl->read(token, key);
}

JZSiteDataResult JZSiteRuntime::dataWrite(const std::string &token, const std::string &key,
                                          const std::string &jsonValue)
{
    return m_impl->write(token, key, jsonValue);
}

JZSiteResponse JZSiteRuntime::run(const std::string &appKey, const std::string &appDir,
                                  const Json::Value &request)
{
    JZSiteResponse out;
    out.status = 500;

    if (!m_impl->makeRoom())
    {
        out.status = 503;
        out.error = "同时运行的页面应用已达上限, 请稍后再试";
        out.body = out.error;
        return out;
    }

    // 登记目录 + token(数据 API 要按 token 找到这个 app 的库; 引擎释放后仍保留)
    m_impl->ensureRec(appKey, appDir);

    std::shared_ptr<JZSiteApp> app;
    bool created = false;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        auto it = m_impl->apps.find(appKey);
        if (it != m_impl->apps.end())
        {
            if (it->second.app->isFailed())
            {
                // 上次加载失败: 丢掉, 下次请求重新加载(改了脚本就能自愈)
                m_impl->apps.erase(it);
            }
            else
            {
                app = it->second.app;
                it->second.refs++;
                it->second.lastUsed = siteNowMs();
            }
        }
        if (!app)
        {
            JZSiteLimits lim = m_impl->limits;
            app = std::make_shared<JZSiteApp>(appDir, lim.requestTimeoutMs);
            Impl::Entry e;
            e.app = app;
            e.refs = 1;
            e.lastUsed = siteNowMs();
            m_impl->apps[appKey] = e;
            created = true;
        }
    }

    if (created)
    {
        app->start();          // 线程体 = run(): init 引擎 + eval 脚本
        jzInfo().noquote() << "[site] 按需启动 " << appDir;
    }

    std::string readyError;
    if (!app->waitReady(m_impl->limits.requestTimeoutMs + 3000, readyError))
    {
        out.status = 503;
        out.error = readyError;
        out.body = readyError;
    }
    else
    {
        app->invoke(request, out, m_impl->limits.requestTimeoutMs);
    }

    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        auto it = m_impl->apps.find(appKey);
        if (it != m_impl->apps.end())
        {
            if (it->second.refs > 0)
                it->second.refs--;
            it->second.lastUsed = siteNowMs();
        }
    }
    return out;
}
