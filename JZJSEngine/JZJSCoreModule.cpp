#include "JZJSCoreModule.h"

#include <cstdio>
#include <random>

#include "JZJSBind.h"
#include "JZJSFileScope.h"
#include "JZUuid.h"
#include "JZCrypto.h"

JZJSCoreModule::JZJSCoreModule()
{
}

JZJSCoreModule::~JZJSCoreModule()
{
}

// ======================================================================
// 工具
// ======================================================================
JSValue JZJSCoreModule::makeUint8Array(const JZByteArray& data)
{
    return JS_NewUint8ArrayCopy(m_engine->context(), (const uint8_t*)data.data(), data.size());
}

JSValue JZJSCoreModule::throwError(const std::string& msg)
{
    JSContext* ctx = m_engine->context();
    return JS_ThrowTypeError(ctx, "%s", msg.c_str());
}

bool JZJSCoreModule::denyIfNotAllowed(const std::string& path, int need)
{
    if (!m_engine)
        return false;
    std::string error;
    if (m_engine->checkFileAccess(path, need, error))
        return false;
    throwError(error);
    return true;
}

static std::string jsValueToString(JSContext* ctx, JSValue v)
{
    const char* s = JS_ToCString(ctx, v);
    if (!s)
        return std::string();
    std::string r(s);
    JS_FreeCString(ctx, s);
    return r;
}

bool JZJSCoreModule::jsValueToBytes(JSContext* ctx, JSValue v, JZByteArray& out)
{
    if (JS_IsString(v))
    {
        JZByteArray data = str_toUtf8(jsValueToString(ctx, v));
        out = data;
        return true;
    }

    size_t size = 0;
    uint8_t* buf = jzUint8ArrayOrNull(ctx, &size, v);
    if (buf)
    {
        out = JZByteArray((const char*)buf, (int)size);
        return true;
    }

    if (JS_IsArrayBuffer(v))
    {
        size_t ab_size = 0;
        uint8_t* ab = JS_GetArrayBuffer(ctx, &ab_size, v);
        if (ab)
        {
            out = JZByteArray((const char*)ab, (int)ab_size);
            return true;
        }
    }

    return false;
}

// ======================================================================
// 原子 API: 直接映射到 JZCore 的同步实现
// ======================================================================
bool JZJSCoreModule::fileExists(const std::string& path)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Read))
        return false;
    return JZFileInfo::exists(path);
}

bool JZJSCoreModule::fileRemove(const std::string& path)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Write))
        return false;
    return JZFile::remove(path);
}

JSValue JZJSCoreModule::fileCopy(const std::string& from, const std::string& to, bool force)
{
    if (denyIfNotAllowed(from, jzjs::FileAccess::Read) ||
        denyIfNotAllowed(to, jzjs::FileAccess::Write))
        return JS_EXCEPTION;
    std::string error;
    if (!JZFile::copy(from, to, force, &error))
        return throwError(error);
    return JS_UNDEFINED;
}

JSValue JZJSCoreModule::fileRename(const std::string& from, const std::string& to)
{
    if (denyIfNotAllowed(from, jzjs::FileAccess::Read | jzjs::FileAccess::Write) ||
        denyIfNotAllowed(to, jzjs::FileAccess::Write))
        return JS_EXCEPTION;
    std::string error;
    if (!JZFile::rename(from, to, &error))
        return throwError(error);
    return JS_UNDEFINED;
}

JSValue JZJSCoreModule::dirCopy(const std::string& src, const std::string& dst, bool force)
{
    if (denyIfNotAllowed(src, jzjs::FileAccess::Read) ||
        denyIfNotAllowed(dst, jzjs::FileAccess::Write))
        return JS_EXCEPTION;
    std::string error;
    if (!JZDir::copyRecursively(src, dst, force, &error))
        return throwError(error);
    return JS_UNDEFINED;
}

JSValue JZJSCoreModule::readFile(const std::string& path)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Read))
        return JS_EXCEPTION;
    JZFile f;
    if (!f.open(path, "rb"))
        return throwError("ENOENT: no such file or directory, open '" + path + "'");
    JZByteArray data = f.readAll();
    f.close();
    return makeUint8Array(data);
}

JSValue JZJSCoreModule::writeFile(const std::string& path, JSValue data, bool append)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Write))
        return JS_EXCEPTION;
    JZByteArray buf;
    if (!jsValueToBytes(m_engine->context(), data, buf))
        return throwError("ERR_INVALID_ARG_TYPE: data must be string, Uint8Array or ArrayBuffer");
    JZFile f;
    if (!f.open(path, append ? "ab" : "wb"))
        return throwError("EACCES: unable to open file for writing '" + path + "'");
    f.write(buf);
    f.close();
    return JS_UNDEFINED;
}

Json::Value JZJSCoreModule::stat(const std::string& path)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Read))
        return Json::Value();
    JZFileInfo fi(path);
    if (!fi.exists())
        return Json::Value();
    Json::Value v;
    v["isFile"] = fi.isFile();
    v["isDir"] = fi.isDir();
    v["size"] = fi.size();
    v["lastModified"] = (Json::Int64)fi.lastModified();
    return v;
}

Json::Value JZJSCoreModule::dirEntryList(const std::string& path)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Read))
        return Json::Value();
    JZDir d(path);
    if (!d.exists())
        return Json::Value();
    std::vector<JZFileInfo> list = d.entryInfoList(JZDir::Files | JZDir::Dirs | JZDir::NoDotAndDotDot);
    Json::Value arr(Json::arrayValue);
    for (auto& fi : list)
    {
        Json::Value e;
        e["name"] = fi.fileName();
        e["isFile"] = fi.isFile();
        e["isDir"] = fi.isDir();
        e["size"] = fi.size();
        e["lastModified"] = (Json::Int64)fi.lastModified();
        arr.append(e);
    }
    return arr;
}

bool JZJSCoreModule::dirMkdir(const std::string& path, bool recursive)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Write))
        return false;
    JZDir d;
    return recursive ? d.mkpath(path) : d.mkdir(path);
}

bool JZJSCoreModule::dirRmdir(const std::string& path)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Write))
        return false;
    JZDir d;
    return d.rmdir(path);
}

bool JZJSCoreModule::dirRemove(const std::string& path, bool recursive)
{
    if (denyIfNotAllowed(path, jzjs::FileAccess::Write))
        return false;
    JZFileInfo fi(path);
    JZDir d(path);
    if (fi.exists() && fi.isDir())
    {
        if (recursive)
            return d.removeRecursively();
        return d.rmdir(path);
    }
    return JZFile::remove(path);
}

// ======================================================================
// 句柄(fd)级 IO: JZFile 句柄接口的直接映射
// ======================================================================
JZFile* JZJSCoreModule::fileByFd(int fd)
{
    auto it = m_files.find(fd);
    return (it == m_files.end()) ? nullptr : it->second.get();
}

int JZJSCoreModule::fdOpen(const std::string& path, const std::string& mode)
{
    int need = jzjs::FileAccess::None;
    for (char c : mode)
    {
        if (c == 'r')
            need |= jzjs::FileAccess::Read;
        else if (c == 'w' || c == 'a' || c == '+' || c == 'x')
            need |= jzjs::FileAccess::Write;
    }
    if (need == jzjs::FileAccess::None)
        need = jzjs::FileAccess::Read;
    if (denyIfNotAllowed(path, need))
        return -1;

    std::unique_ptr<JZFile> f(new JZFile());
    if (!f->open(path, mode))
        return -1;

    int fd = m_nextFd++;
    m_files[fd] = std::move(f);
    return fd;
}

bool JZJSCoreModule::fdClose(int fd)
{
    auto it = m_files.find(fd);
    if (it == m_files.end())
        return false;

    it->second->close();   // 显式关闭(unique_ptr 析构也会关, 不依赖析构顺序)
    m_files.erase(it);
    return true;
}

JSValue JZJSCoreModule::fdRead(int fd, int maxSize)
{
    JZFile* f = fileByFd(fd);
    if (!f)
        return throwError("EBADF: bad file descriptor, read");
    if (maxSize <= 0)
        return makeUint8Array(JZByteArray());

    JZByteArray data = f->read(maxSize);
    return makeUint8Array(data);
}

JSValue JZJSCoreModule::fdWrite(int fd, JSValue data)
{
    JZByteArray buf;
    if (!jsValueToBytes(m_engine->context(), data, buf))
        return throwError("ERR_INVALID_ARG_TYPE: data must be string, Uint8Array or ArrayBuffer");

    JZFile* f = fileByFd(fd);
    if (!f)
        return throwError("EBADF: bad file descriptor, write");

    return JS_NewInt32(m_engine->context(), f->write(buf));
}

bool JZJSCoreModule::fdSeek(int fd, int pos, int whence)
{
    JZFile* f = fileByFd(fd);
    if (!f)
        return false;

    f->seek(pos, whence);
    return true;
}

int JZJSCoreModule::fdTell(int fd)
{
    JZFile* f = fileByFd(fd);
    return f ? f->tell() : -1;
}

int JZJSCoreModule::fdSize(int fd)
{
    JZFile* f = fileByFd(fd);
    return f ? f->size() : -1;
}

bool JZJSCoreModule::fdAtEnd(int fd)
{
    JZFile* f = fileByFd(fd);
    return f ? f->atEnd() : true;
}

std::string JZJSCoreModule::fileName(const std::string& path)
{
    return JZFileInfo(path).fileName();
}

std::string JZJSCoreModule::dirName(const std::string& path)
{
    // JZFileInfo::path() 给目录时**带尾分隔符**(Qt 的 dirPath 习惯: "/a/b/"),
    // 而 Node 的 path.dirname 不带 => 这里按 Node 语义削掉尾分隔符(根例外: "/"、"C:/"、"C:\" 保留)。
    std::string d = JZFileInfo(path).path();
    while (d.size() > 1)
    {
        const char c = d.back();
        if (c != '/' && c != '\\')
            break;
        const std::string trimmed = d.substr(0, d.size() - 1);
        // "C:" 这种(盘符 + 冒号)再削就成相对路径了, 保留那个分隔符
        if (trimmed.size() == 2 && trimmed[1] == ':')
            break;
        d = trimmed;
    }
    return d;
}

std::string JZJSCoreModule::extName(const std::string& path)
{
    std::string s = JZFileInfo(path).suffix();
    return s.empty() ? std::string() : ("." + s);
}

bool JZJSCoreModule::isAbsolute(const std::string& path)
{
    return JZDir::isAbsolutePath(path);
}

std::string JZJSCoreModule::platform()
{
    std::string p = JZPlatform::platform();
    if (p == "windows")
        return "win32";
    return p;
}

std::string JZJSCoreModule::tmpdir()
{
    return JZPlatform::applicationTmpPath();
}

std::string JZJSCoreModule::cwd()
{
    return JZDir::currentPath();
}

// 引擎运行根: 入口脚本(main.js)所在目录。注意与 cwd() 的区别 —— cwd 是**进程**的当前目录
// (一个 app 里的多个引擎共享同一个), workDir 是**每个引擎**各自的运行根(见 JZJSEngine::setWorkDir)。
std::string JZJSCoreModule::workDir()
{
    return m_engine ? m_engine->workDirPath() : std::string();
}

// 入口脚本路径: QApplication.applicationFilePath() 的来源(applicationDirPath() = 它的目录)。
// JS 侧要目录就自己 dirName(appFile()) —— 不用再提供一份重复的字符串处理。
std::string JZJSCoreModule::appFile()
{
    return m_engine ? m_engine->appFilePath() : std::string();
}

std::string JZJSCoreModule::execPath()
{
    return JZPlatform::applicationFilePath();
}

// ---- crypto / 随机 / UUID ----
std::string JZJSCoreModule::uuid()
{
    return JZUuid::createUuid().toString(JZUuid::WithoutBraces);
}

JSValue JZJSCoreModule::randomBytes(int size)
{
    if (size < 0)
        return throwError("ERR_OUT_OF_RANGE: size must be >= 0");
    JZByteArray out;
    if (size > 0)
    {
        static std::random_device rd;
        static std::mt19937 gen(rd());
        std::uniform_int_distribution<int> dist(0, 255);
        out.resize(size);
        for (int i = 0; i < size; i++)
            out[i] = static_cast<char>(dist(gen));
    }
    return makeUint8Array(out);
}

JSValue JZJSCoreModule::randomInt(int min, int max)
{
    if (max <= min)
        return JS_ThrowRangeError(m_engine->context(),
            "ERR_OUT_OF_RANGE: max must be greater than min");
    static std::random_device rd;
    static std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dist(min, max - 1);
    return JS_NewInt32(m_engine->context(), dist(gen));
}

JSValue JZJSCoreModule::md5(JSValue data)
{
    JZByteArray buf;
    if (!jsValueToBytes(m_engine->context(), data, buf))
        return throwError("ERR_INVALID_ARG_TYPE: data must be string, Uint8Array or ArrayBuffer");
    JZByteArray digest = JZCrypto::hash(JZCrypto::HashAlgorithm::MD5, buf);
    return makeUint8Array(digest);
}

// ======================================================================
// JS 适配层: 把原子封装成 Node 风格 fs/path/os/process/crypto
// ======================================================================

// ======================================================================
// 引擎注册
// ======================================================================
void JZJSCoreModule::initEngine(JZJSEngine* engine)
{
    m_engine = engine;
    auto global = m_engine->globalObject();

    // 复用 net 模块已建的 __jz(不要覆盖其下的 net/dgram/... 子命名空间)。
    // getProperty 返回的是多 dup 的一份引用, 用完后必须释放, 否则 __jz 在
    // JS_FreeRuntime 时仍被 C++ 持有 -> gc_obj_list 非空触发断言。
    JSValue jz = m_engine->getProperty(global, "__jz");
    bool jzFromGet = !JS_IsUndefined(jz);
    if (!jzFromGet)
    {
        jz = m_engine->createObject();
        m_engine->setProperty(global, "__jz", jz);
    }

    JSValue ns = m_engine->createObject();
    m_engine->registFunction(ns, "fileExists", jsbind::createSelfFunction(this, &JZJSCoreModule::fileExists));
    m_engine->registFunction(ns, "fileRemove", jsbind::createSelfFunction(this, &JZJSCoreModule::fileRemove));
    m_engine->registFunction(ns, "fileCopy", jsbind::createSelfFunction(this, &JZJSCoreModule::fileCopy));
    m_engine->registFunction(ns, "fileRename", jsbind::createSelfFunction(this, &JZJSCoreModule::fileRename));
    m_engine->registFunction(ns, "dirCopy", jsbind::createSelfFunction(this, &JZJSCoreModule::dirCopy));
    m_engine->registFunction(ns, "readFile", jsbind::createSelfFunction(this, &JZJSCoreModule::readFile));
    m_engine->registFunction(ns, "writeFile", jsbind::createSelfFunction(this, &JZJSCoreModule::writeFile));
    m_engine->registFunction(ns, "stat", jsbind::createSelfFunction(this, &JZJSCoreModule::stat));
    m_engine->registFunction(ns, "dirEntryList", jsbind::createSelfFunction(this, &JZJSCoreModule::dirEntryList));
    m_engine->registFunction(ns, "dirMkdir", jsbind::createSelfFunction(this, &JZJSCoreModule::dirMkdir));
    m_engine->registFunction(ns, "dirRmdir", jsbind::createSelfFunction(this, &JZJSCoreModule::dirRmdir));
    m_engine->registFunction(ns, "dirRemove", jsbind::createSelfFunction(this, &JZJSCoreModule::dirRemove));
    m_engine->registFunction(ns, "fdOpen", jsbind::createSelfFunction(this, &JZJSCoreModule::fdOpen));
    m_engine->registFunction(ns, "fdClose", jsbind::createSelfFunction(this, &JZJSCoreModule::fdClose));
    m_engine->registFunction(ns, "fdRead", jsbind::createSelfFunction(this, &JZJSCoreModule::fdRead));
    m_engine->registFunction(ns, "fdWrite", jsbind::createSelfFunction(this, &JZJSCoreModule::fdWrite));
    m_engine->registFunction(ns, "fdSeek", jsbind::createSelfFunction(this, &JZJSCoreModule::fdSeek));
    m_engine->registFunction(ns, "fdTell", jsbind::createSelfFunction(this, &JZJSCoreModule::fdTell));
    m_engine->registFunction(ns, "fdSize", jsbind::createSelfFunction(this, &JZJSCoreModule::fdSize));
    m_engine->registFunction(ns, "fdAtEnd", jsbind::createSelfFunction(this, &JZJSCoreModule::fdAtEnd));
    m_engine->registFunction(ns, "fileName", jsbind::createSelfFunction(this, &JZJSCoreModule::fileName));
    m_engine->registFunction(ns, "dirName", jsbind::createSelfFunction(this, &JZJSCoreModule::dirName));
    m_engine->registFunction(ns, "extName", jsbind::createSelfFunction(this, &JZJSCoreModule::extName));
    m_engine->registFunction(ns, "isAbsolute", jsbind::createSelfFunction(this, &JZJSCoreModule::isAbsolute));
    m_engine->registFunction(ns, "platform", jsbind::createSelfFunction(this, &JZJSCoreModule::platform));
    m_engine->registFunction(ns, "tmpdir", jsbind::createSelfFunction(this, &JZJSCoreModule::tmpdir));
    m_engine->registFunction(ns, "cwd", jsbind::createSelfFunction(this, &JZJSCoreModule::cwd));
    m_engine->registFunction(ns, "workDir", jsbind::createSelfFunction(this, &JZJSCoreModule::workDir));
    m_engine->registFunction(ns, "appFile", jsbind::createSelfFunction(this, &JZJSCoreModule::appFile));
    m_engine->registFunction(ns, "execPath", jsbind::createSelfFunction(this, &JZJSCoreModule::execPath));
    m_engine->registFunction(ns, "uuid", jsbind::createSelfFunction(this, &JZJSCoreModule::uuid));
    m_engine->registFunction(ns, "randomBytes", jsbind::createSelfFunction(this, &JZJSCoreModule::randomBytes));
    m_engine->registFunction(ns, "randomInt", jsbind::createSelfFunction(this, &JZJSCoreModule::randomInt));
    m_engine->registFunction(ns, "md5", jsbind::createSelfFunction(this, &JZJSCoreModule::md5));
    m_engine->setProperty(jz, "core", ns);

    if (jzFromGet)
        JS_FreeValue(m_engine->context(), jz);   // 释放 getProperty 多 dup 的引用
}

void JZJSCoreModule::deinitEngine()
{
    // 关闭所有仍打开的 fd 级文件句柄(JS 侧忘了 closeSync 也不泄漏)
    for (auto& kv : m_files)
        kv.second->close();
    m_files.clear();
    m_nextFd = 3;

    m_engine = nullptr;
}
