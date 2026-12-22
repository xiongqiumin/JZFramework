#ifndef JZ_CRASH_REPORT_H
#define JZ_CRASH_REPORT_H
#include <string>
#include "JZOptional.h"

struct JZFRAMEWORK_API JZCrashReport
{
    std::string assert; 
    std::string stack;   // 堆栈字符串
    int         signal;  // 崩溃信号
    std::string msg;     // 错误信息
    std::string platform;// 平台标识: "esp32" / "linux" / "windows"
};

typedef void (*JZCrashCallback)(const JZCrashReport &result);

class JZCrashReportImpl
{
public:
    JZCrashCallback callback = nullptr;
    std::string crashDir;   // 落盘目录, init() 时缓存, 信号处理器里只读
};

class JZFRAMEWORK_API JZCrashReportManager
{
public:
    static JZCrashReportManager* instance();

    void init(JZCrashCallback callback);

    // 取回"上次复位前的崩溃报告"(若有)。ESP32 上崩溃信息在 panic 上下文写入
    // RTC_NOINIT 内存, 复位后由本函数在正常上下文中读取并清零, 供业务层上报。
    // 非 ESP32 平台(Windows/Linux/Android)无持久化, 恒返回空。
    JZOptional<JZCrashReport> takePendingReport();

    // 生成文本报告; 栈内容为原始回溯, 符号化交给 tools/crash_parser.py 离线完成。
    std::string makeReport(const JZCrashReport &report);

private:
    friend void JZCrashReportSignalHandler(int sig);

    JZCrashReportManager();
    ~JZCrashReportManager();

    JZCrashReportImpl* d;
};

#endif