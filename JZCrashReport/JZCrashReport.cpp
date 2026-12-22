#include <cstdio>
#include "JZCrashReport.h"

std::string JZCrashReportManager::makeReport(const JZCrashReport &report)
{
    char sigBuf[64];
    snprintf(sigBuf, sizeof(sigBuf), "Signal: %d", report.signal);

    std::string reportStr;
    reportStr += "==================== Crash Report ====================\n";
    if (!report.platform.empty())
    {
        reportStr += "Platform: " + report.platform + "\n";
    }
    reportStr += sigBuf;
    reportStr += "\n";
    if (!report.assert.empty())
    {
        reportStr += "Assert: " + report.assert + "\n";
    }
    reportStr += "Error: " + report.msg + "\n\n";

    // 栈内容为原始回溯, 符号化由 tools/crash_parser.py 离线完成, 不在崩溃路径上启动外部进程。
    reportStr += "Backtrace:\n";
    reportStr += report.stack;
    reportStr += "==================================================\n";

    return reportStr;
}

JZCrashReportManager::JZCrashReportManager()
{
    d = new JZCrashReportImpl();
}

JZCrashReportManager::~JZCrashReportManager()
{
    delete d;
}

JZCrashReportManager *JZCrashReportManager::instance()
{
    static JZCrashReportManager inst;
    return &inst;
}
