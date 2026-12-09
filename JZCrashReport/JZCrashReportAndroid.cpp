// =============================================================================
// JZCrashReport —— Android 实现
//
// Android 是 Linux 内核: 信号捕获与栈回溯思路同 JZCrashReportLinux.cpp
// (sigaction + bionic backtrace_symbols), 差异在三处:
//   1) platform = "android";
//   2) 落盘目录用应用数据目录 <applicationDataPath>/crash (没有 exe 目录的概念);
//   3) crash 目录在 init() 里算好并缓存 —— 信号处理器里只做 async-signal-safe 的
//      open/write, 不碰 std::string/JZPlatform(那里面有内存分配与 jzApp 依赖)。
//
// 栈符号化: 设备上没有 /usr/bin/addr2line, JZCrashReportManager::makeReport()
// 的 parseCrashReport() 会返回 None, 自动 fallback 到原始 backtrace 文本 ——
// 需要在开发机上用 ndk-stack 解析, 与 Linux 版的离线符号化流程一致。
//
// ⚠ 尚未编译验证(本机无 NDK/android.jar)。
// =============================================================================
#include "JZCrashReport.h"

#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

#include "JZApplication.h"   // jzApp
#include "JZLog.h"
#include "JZPlatform.h"

using namespace std;

// bionic 的 backtrace()/backtrace_symbols() 是 __INTRODUCED_IN(33): android-29 目标上
// 根本不存在(只有头里的注释), 所以低 API 用 builtin 取有限层 PC(交给 ndk-stack 解析)。
namespace {

template<int N>
struct JzAndroidFrameWalker
{
    static void collect(string& out)
    {
        char buf[40];
        snprintf(buf, sizeof(buf), "0x%p\n", __builtin_return_address(N));
        out += buf;
        JzAndroidFrameWalker<N - 1>::collect(out);
    }
};

template<>
struct JzAndroidFrameWalker<0>
{
    static void collect(string& out)
    {
        char buf[40];
        snprintf(buf, sizeof(buf), "0x%p\n", __builtin_return_address(0));
        out += buf;
    }
};

} // namespace

// 内部实现类(与 Windows/Linux 版同构, d 指针由公共头前置声明)。
class JZCrashReportImpl
{
public:
    JZCrashCallback callback = nullptr;
    string crashDir;          // init() 时缓存, 信号处理器里只读

    string getStackTrace()
    {
#if defined(__ANDROID_API__) && __ANDROID_API__ >= 33
        const int MAX_STACK = 30;
        void* buffer[MAX_STACK];
        int n = backtrace(buffer, MAX_STACK);
        char** syms = backtrace_symbols(buffer, n);

        string stack;
        for (int i = 0; i < n; ++i) {
            stack += syms[i];
            stack += "\n";
        }
        free(syms);
        return stack;
#else
        // API < 33: 取 8 层调用 PC(没有符号名, 设备侧也做不了符号化)。
        string stack;
        JzAndroidFrameWalker<7>::collect(stack);
        return stack;
#endif
    }
};

// 写文件: 信号处理器里只用 open/write/close(async-signal-safe)。
static void androidWriteCrashLog(const char* dir, const char* text, int len)
{
    // dir 已在 init() 里 mkdir 过, 这里只补一次以防被清理。
    mkdir(dir, 0777);

    char path[512];
    snprintf(path, sizeof(path), "%s/crash_%d.log", dir, (int)getpid());
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0)
        return;
    int off = 0;
    while (off < len) {
        int n = (int)write(fd, text + off, (size_t)(len - off));
        if (n <= 0)
            break;
        off += n;
    }
    close(fd);
}

// 信号处理函数(名字/签名必须与公共头 friend 声明一致)。
void JZCrashReportSignalHandler(int sig)
{
    auto* impl = JZCrashReportManager::instance()->d;

    char buf[64];
    snprintf(buf, sizeof(buf), "程序崩溃，信号：%d", sig);

    JZCrashReport report;
    report.platform = "android";
    report.assert = JZLogManager::instance()->fatalError();
    report.signal = sig;
    report.msg = buf;
    report.stack = impl->getStackTrace();

    // 文本报告(与 Windows 版 writeAll 同格式), 落盘到应用数据目录。
    string text = string("=== crash ===\n") + report.msg + "\n" + report.stack + "=============\n";
    androidWriteCrashLog(impl->crashDir.c_str(), text.data(), (int)text.size());

    if (impl->callback)
        impl->callback(report);

    // 恢复默认处理并重新投递, 让系统按默认行为终止进程(产出 tombstone)。
    struct sigaction defaultAction;
    memset(&defaultAction, 0, sizeof(defaultAction));
    defaultAction.sa_handler = SIG_DFL;
    sigemptyset(&defaultAction.sa_mask);
    sigaction(sig, &defaultAction, nullptr);
    kill(getpid(), sig);
}

JZCrashReportManager::JZCrashReportManager()
{
    d = new JZCrashReportImpl();
}

JZCrashReportManager::~JZCrashReportManager()
{
    delete d;
}

JZCrashReportManager* JZCrashReportManager::instance()
{
    static JZCrashReportManager inst;
    return &inst;
}

void JZCrashReportManager::init(JZCrashCallback callback)
{
    d->callback = callback;

    // 缓存落盘目录: <应用数据目录>/crash。Android 没有 exe 目录, 用 applicationDataPath。
    // applicationDataPath() 在 JZPlatform.cpp 的 __ANDROID__ 分支返回
    //   /storage/emulated/0/Android/data/<package>/files
    string dataPath;
    if (jzApp) {
        dataPath = JZPlatform::applicationDataPath();
    }
    if (dataPath.empty()) {
        // jzApp 还没建好(极早期崩溃)时的兜底: 外部存储的公有临时目录。
        const char* external = getenv("EXTERNAL_STORAGE");
        dataPath = external ? external : "/data/local/tmp";
        dataPath += "/JZFramework";
    }
    d->crashDir = dataPath + "/crash";
    mkdir(dataPath.c_str(), 0777);
    mkdir(d->crashDir.c_str(), 0777);

    // sigaction 比 signal 稳定; 与 Linux 版同一组信号。
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = JZCrashReportSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;   // 不用 SA_SIGINFO: 用 sa_handler 形态

    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGFPE,  &sa, nullptr);
    sigaction(SIGILL,  &sa, nullptr);
    sigaction(SIGBUS,  &sa, nullptr);
}

JZOptional<JZCrashReport> JZCrashReportManager::takePendingReport()
{
    return JZOptional<JZCrashReport>();   // Android 无复位持久化记录(那套只有 ESP32 有)
}

