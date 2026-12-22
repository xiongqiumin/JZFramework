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

#include "JZLog.h"

using namespace std;

namespace {

string getStackTrace()
{
    const int MAX_STACK = 30;
    void* buffer[MAX_STACK];
    int n = backtrace(buffer, MAX_STACK);
    char** syms = backtrace_symbols(buffer, n);
    if (!syms)
        return string();

    string stack;
    for (int i = 0; i < n; ++i) {
        stack += syms[i];
        stack += "\n";
    }
    free(syms);
    return stack;
}

// 信号处理器里只用 open/write/close(async-signal-safe), 目录在 init() 时缓存。
void writeCrashLog(const char* dir, const char* text, int len)
{
    mkdir(dir, 0755);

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

} // namespace

// 信号处理函数
void JZCrashReportSignalHandler(int sig)
{
    auto* impl = JZCrashReportManager::instance()->d;

    char buf[64];
    snprintf(buf, sizeof(buf), "程序崩溃，信号：%d", sig);

    JZCrashReport report;
    report.platform = "linux";
    report.assert = JZLogManager::instance()->fatalError();
    report.signal = sig;
    report.msg = buf;
    report.stack = getStackTrace();

    // 文本报告(与 Windows/Android 版同格式), 落盘到 <exe目录>/crash。
    string text = string("=== crash ===\n") + report.msg + "\n" + report.stack + "=============\n";
    if (impl)
        writeCrashLog(impl->crashDir.c_str(), text.data(), (int)text.size());

    if (impl && impl->callback)
        impl->callback(report);

    // 恢复信号的默认处理方式
    struct sigaction default_action;
    memset(&default_action, 0, sizeof(default_action));
    sigemptyset(&default_action.sa_mask);
    default_action.sa_handler = SIG_DFL;  // 恢复默认处理
    sigaction(sig, &default_action, nullptr);

    // 重新发送该信号, 让系统执行默认行为(如终止进程)
    kill(getpid(), sig);
}

void JZCrashReportManager::init(JZCrashCallback callback) {
    d->callback = callback;

    // 缓存落盘目录: <exe目录>/crash, 信号处理器里不解析 /proc/self/exe。
    char exePath[512];
    ssize_t n = readlink("/proc/self/exe", exePath, sizeof(exePath) - 1);
    if (n > 0) {
        exePath[n] = '\0';
        char* slash = strrchr(exePath, '/');
        if (slash) {
            *slash = '\0';
            d->crashDir = string(exePath) + "/crash";
            mkdir(d->crashDir.c_str(), 0755);
        }
    }

    // sigaction 比 signal 稳定, 不用 SA_SIGINFO: 用 sa_handler 形态。
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = JZCrashReportSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    sigaction(SIGSEGV, &sa, nullptr);  // 段错误
    sigaction(SIGABRT, &sa, nullptr);  // 断言/abort
    sigaction(SIGFPE,  &sa, nullptr);  // 除零
    sigaction(SIGILL,  &sa, nullptr);  // 非法指令
    sigaction(SIGBUS,  &sa, nullptr);  // 总线错误
}

JZOptional<JZCrashReport> JZCrashReportManager::takePendingReport()
{
    return JZOptional<JZCrashReport>();  // Linux 平台无复位持久化崩溃记录
}
