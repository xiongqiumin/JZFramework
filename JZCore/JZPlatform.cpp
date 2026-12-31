#include "JZPlatform.h"
#include "JZApplication.h"
#include "JZStd.h"
#include "JZDebug.h"
#include <cstdlib>
#include <stdio.h>      // fflush: JZPlatformWrapper::fflush 的默认实现
#include <stdlib.h>     // _dupenv_s / _putenv_s / getenv / setenv / unsetenv

#if defined(JZ_OS_NORMAL) || JZ_OS == JZ_OS_WASM
// wasm 没有 JZ_OS_NORMAL(它不是 Windows/Linux), 但计时靠 libc++ 的 steady_clock
// (底层是 emscripten_get_now), 定时器/超时全依赖它 —— 见下面 getTickCountMs/Ns。
#include <chrono>
#elif JZ_OS == JZ_OS_FREE_RTOS
#include "JZCore/private/JZFreeRTOS.h"
#elif JZ_OS == JZ_OS_RT_THREAD
#include <rtthread.h>
#endif

// 关掉模态错误框(disableErrorDialogs)需要:
//   windows.h (SetErrorMode) + crtdbg.h (_CrtSetReportMode) + crt 的 _set_error_mode。
// ⚠ NOMINMAX 必须早于第一处 <windows.h>: 否则 min/max 宏会把 std::min/std::max 顶掉,
//   本文件后面用 std::string/std::vector 的地方会编译失败。
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <crtdbg.h>
#endif

static JZPlatformWrapper *g_inst = nullptr;
JZPlatformWrapper::~JZPlatformWrapper()
{

}

void* JZPlatformWrapper::malloc(size_t size)
{
    return ::malloc(size);
}

void JZPlatformWrapper::free(void *ptr)
{
    ::free(ptr);
}

int JZPlatformWrapper::fflush(void *fp)
{
    return ::fflush((FILE *)fp);
}

// === 环境变量的平台原始实现 ===
// 桌面/Android 走 OS; 裸机(FreeRTOS / RT-Thread)没有这个机制, 返回空/失败。
static std::string platformGetEnv(const std::string &name)
{
#ifdef JZ_OS_NORMAL
#  ifdef _MSC_VER
    // MSVC 下 getenv 属"不安全 CRT"(C4996), 用 _dupenv_s 更省事
    char *buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, name.c_str()) != 0 || !buf)
        return std::string();

    std::string v(buf);
    ::free(buf);
    return v;
#  else
    const char *buf = ::getenv(name.c_str());
    return buf ? std::string(buf) : std::string();
#  endif
#else
    (void)name;
    return std::string();
#endif
}

static bool platformSetEnv(const std::string &name, const std::string &value)
{
    if (name.empty())
        return false;

#ifdef JZ_OS_NORMAL
#  ifdef _MSC_VER
    // Windows 下空 value 就是删除(_putenv_s 语义, 与 SetEnvironmentVariable 一致);
    // POSIX 的 setenv 把空串当有效值, 所以那边也显式 unsetenv 对齐。
    return _putenv_s(name.c_str(), value.c_str()) == 0;
#  else
    if (value.empty())
        return ::unsetenv(name.c_str()) == 0;
    return ::setenv(name.c_str(), value.c_str(), 1) == 0;
#  endif
#else
    (void)value;
    return false;
#endif
}

std::string JZPlatformWrapper::getEnv(const std::string &name)
{
    return platformGetEnv(name);
}

bool JZPlatformWrapper::setEnv(const std::string &name, const std::string &value)
{
    return platformSetEnv(name, value);
}

//JZPlatform
void JZPlatform::setInstance(JZPlatformWrapper *inst)
{
    if (g_inst && g_inst != inst)
    {
        if (inst)
        {
            jzWarning("JZPlatformWrapper instance already set, replacing old driver");
        }
        delete g_inst;
    }
    g_inst = inst;
}

JZPlatformWrapper *JZPlatform::instance()
{
    return g_inst;
}

void* JZPlatform::malloc(size_t size)
{
    if (g_inst)
        return g_inst->malloc(size);
        
    return ::malloc(size);
}

void JZPlatform::free(void *ptr)
{
    if (g_inst)
        g_inst->free(ptr);
    else
        ::free(ptr);
}

std::string JZPlatform::getEnv(const std::string &name)
{
    if (g_inst)
        return g_inst->getEnv(name);
    return platformGetEnv(name);
}

bool JZPlatform::setEnv(const std::string &name, const std::string &value)
{
    if (g_inst)
        return g_inst->setEnv(name, value);
    return platformSetEnv(name, value);
}

// ==================== 平台信息 ====================

// 关掉模态错误框(见头文件里的说明)。Windows 专用, 其它平台空操作。
//
// 做三件事:
//   1) SetErrorMode: 系统级错误框(非法指令/访问违例的 GPF 框、找不到文件框)不弹,
//      SEM_FAILCRITICALERRORS 让这类错误直接返回失败码;
//   2) CRT 断言(_CRT_ASSERT)与运行时错误(_CRT_ERROR)的报告模式改成
//      "写文件 + 走 debug", 文件指向 stderr;
//   3) _set_error_mode(_OUT_TO_STDERR): ASSERT 的"Abort/Retry/Ignore"对话框改成写 stderr。
// ⚠ 2)/3) 只对 Debug CRT 有意义: Release CRT 下 _CrtSetReportMode/_CrtSetReportFile 是
//   直接展开成 0 的空宏, 调了也无害(所以不做 _DEBUG 分支, 和原来测试里那段保持一致)。
// ⚠ 环境变量 JZ_ASSERT_MODE=window|dialog(不区分大小写): 保留 CRT 默认(弹窗), 给本地调试用。
void JZPlatform::disableErrorDialogs()
{
#ifdef _WIN32
    const std::string mode = str_toLower(JZPlatform::getEnv("JZ_ASSERT_MODE"));
    if (mode == "window" || mode == "dialog")
        return;   // 显式要求弹窗: 保持系统/CRT 默认

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    _set_error_mode(_OUT_TO_STDERR);

    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    // 其它平台: 没有"模态错误框"这回事, 空操作。
}

std::string JZPlatform::platform()
{
#if defined(_WIN32) || defined(_WIN64)
    return "windows";
#elif defined(__APPLE__) && defined(__MACH__)
    return "darwin";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

int64_t JZPlatform::getTickCountMs()
{
    if(g_inst)
        return (g_inst->getTickCountNs() / 1000000);

#ifdef JZ_OS_NORMAL
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
#elif JZ_OS == JZ_OS_FREE_RTOS
    constexpr double tick_ms = 1000.0 / configTICK_RATE_HZ;
    #if configSUPPORT_64_BIT_TICKS
        return (int64_t)(xTaskGetTickCount64() * tick_ms);
    #else
        return (int64_t)(xTaskGetTickCount() * tick_ms);
    #endif
#elif JZ_OS == JZ_OS_RT_THREAD
    constexpr double tick_ms = 1000.0 / RT_TICK_PER_SECOND;
    return (int64_t)(rt_tick_get() * tick_ms);
#elif JZ_OS == JZ_OS_WASM
    // 浏览器: 单调时钟(libc++ 的 steady_clock 走 emscripten_get_now)。
    // ⚠ 这一支必须是"真时间": 定时器/网络 pump/超时都靠它, 返回常量的后果是
    //   所有 startTimer 永不到期(之前 wasm 下就是掉进下面 return 0 的那一支)。
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
#else
    // 未覆盖的平台: 编译期直接报错。
    // 为什么不能静默 return 0: 定时器/超时/网络 pump 都靠 this 判到期, 返回常量会让
    // 每个 startTimer 永远不到期 —— wasm 之前就掉进这里, 表现是 JZNetThread 的 8ms pump
    // 一直不触发、请求发出去也收不到回调, 而且完全没有报错, 极难定位。
    static_assert(false, "JZPlatform::getTickCountMs 未在此平台实现: 请在 JZPlatform.cpp 补分支");
    return 0;
#endif
}

int64_t JZPlatform::getTickCountNs()
{
    if(g_inst)
        return g_inst->getTickCountNs();

#ifdef JZ_OS_NORMAL
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
#elif JZ_OS == JZ_OS_FREE_RTOS
    constexpr uint32_t tick_ns = 1000000000 / configTICK_RATE_HZ;
    #if configSUPPORT_64_BIT_TICKS
        return (int64_t)xTaskGetTickCount64() * tick_ns;
    #else
        return (int64_t)xTaskGetTickCount() * tick_ns;
    #endif
#elif JZ_OS == JZ_OS_RT_THREAD
    constexpr uint32_t tick_ns = 1000000000 / RT_TICK_PER_SECOND;
    return (int64_t)rt_tick_get() * tick_ns;
#elif JZ_OS == JZ_OS_WASM
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
#else
    // 同 getTickCountMs: 宁可编译不过, 也不要静默返回 0
    static_assert(false, "JZPlatform::getTickCountNs 未在此平台实现: 请在 JZPlatform.cpp 补分支");
    return 0;
#endif
}

#ifdef __ANDROID__

#include <limits.h>
#include <unistd.h>

// 进程名 = 应用包名: Android 起进程时 /proc/self/cmdline 的第一段就是包名
// (activity 主进程形如 "com.foo.bar", 子进程形如 "com.foo.bar:push")。
// ⚠ 这只是"拿得到包名"的通用做法; 更准确的是由 Java 侧把 Context.getFilesDir()
//   传进来(applicationDataPath 的最终形态), 等 JNI 桥接补上后再替换这里。
static std::string androidPackageName()
{
    FILE* f = fopen("/proc/self/cmdline", "rb");
    if (!f)
        return std::string();
    char buf[512] = { 0 };
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0)
        return std::string();
    std::string name(buf);
    // 子进程带 ":xxx" 后缀时取主包名(数据目录挂在主进程名下)
    const std::string::size_type colon = name.find(':');
    if (colon != std::string::npos)
        name.resize(colon);
    return name;
}

std::string JZPlatform::applicationFilePath()
{
    // Android 没有"应用 exe": 进程是 /system/bin/app_process(64), 这里返回它,
    // 只为让依赖"某个可执行文件路径"的调用方有个确定值(崩溃报告等不用它)。
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0)
        return std::string();
    buf[n] = '\0';
    return std::string(buf);
}

std::string JZPlatform::applicationDirPath()
{
    const std::string pkg = androidPackageName();
    return pkg.empty() ? std::string("/data/local/tmp") 
                       : ("/storage/emulated/0/Android/data/" + pkg);
}

std::string JZPlatform::applicationDataPath()
{
    const std::string pkg = androidPackageName();
    return pkg.empty() ? std::string("/data/local/tmp")
                       : ("/storage/emulated/0/Android/data/" + pkg + "/files");
}

std::string JZPlatform::applicationTmpPath()
{
    const std::string pkg = androidPackageName();
    return pkg.empty() ? std::string("/data/local/tmp")
                       : ("/storage/emulated/0/Android/data/" + pkg + "/cache");
}

#elif defined(__linux__)

#include <unistd.h>
#include <limits.h>

std::string JZPlatform::applicationFilePath()
{
    char buffer[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (len == -1 || len == 0 || len >= sizeof(buffer) - 1)
        return "";
    buffer[len] = '\0';
    return buffer;
}

std::string JZPlatform::applicationDirPath() {
    char buffer[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (len == -1 || len == 0 || len >= sizeof(buffer)-1)
        return "";
    buffer[len] = '\0';
    char* lastSlash = strrchr(buffer, '/');
    if (lastSlash != nullptr)
        *lastSlash = '\0';
    return std::string(buffer);
}

std::string JZPlatform::applicationTmpPath()
{
    JZ_ASSERT(0);
    return std::string();
}

#elif defined(_WIN32)

std::string win32_applicationFilePath();
std::string win32_applicationDirPath();
std::string win32_applicationTmpPath();

std::string JZPlatform::applicationFilePath()
{
    return win32_applicationFilePath();
}

std::string JZPlatform::applicationDirPath()
{
    return win32_applicationDirPath();
}

std::string JZPlatform::applicationTmpPath()
{
    return win32_applicationTmpPath();
}

#else

std::string JZPlatform::applicationFilePath()  { return std::string(); }
std::string JZPlatform::applicationDirPath()   { return std::string(); }
std::string JZPlatform::applicationTmpPath()   { return std::string(); }

#endif
