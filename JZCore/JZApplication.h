#ifndef JZ_APPLICATION_H_
#define JZ_APPLICATION_H_
#include <vector>
#include <atomic>
#include "JZObject.h"
#include "JZEventLoop.h"
#include "JZThread.h"
#include "JZMutex.h"

class JZWindow;     // 前视声明: 定义在 JZWidget, 这里只用指针, 不引入模块依赖
class JZStyleSheetParser;   // 前视声明: 定义在 JZWidget (全局样式表, 仅 HAS_JZWidget 时持有)

class JZFRAMEWORK_API JZApplication : public JZObject
{
public:
    static JZApplication* instance();
    
    JZApplication();
    ~JZApplication();    

    std::string applicationFilePath();
    std::string applicationDirPath();

    // 进程当前工作目录（getcwd）。命名对齐 applicationDirPath()/applicationFilePath()。
    // 语义等同 Qt 的 QDir::currentPath()——注意 Qt 把它放在 QDir 上
    // （QCoreApplication 只有 applicationDirPath()，即 exe 所在目录）；
    // 这里只是 jzApp 上的便捷入口，实现转调 JZDir::currentPath()。
    // 别与 applicationDirPath() 混淆：双击 exe 时两者常常相同，但从别的目录敲命令行
    // 启动就不同了。设置工作目录用 JZDir::setCurrent()（对应 QDir::setCurrent）。
    std::string workingDirPath() const;

    JZThread *mainThread();
    JZThread *currentThread();

    void addThread(JZThread *thread);
    void removeThread(JZThread *thread);

    void globalLock();
    void globalUnlock();
    
    int exec();        
    void quit();
    void exit(int code);
    void processEvents();

    // ---- 系统休眠/唤醒 (平台生命周期) ----
    // 平台层统一调这两个入口 **emit 信号**; 重复通知会被去重(只在状态翻转时发)。
    // Windows: WM_POWERBROADCAST(PBT_APMSUSPEND / PBT_APMRESUME*)
    // wasm: document.visibilitychange(hidden)
    // Android: Activity.onPause/onResume
    void notifySuspended();
    void notifyResumed();
    bool isSuspended() const { return m_suspended; }

jz_signals:
    JZSigVoid sigSuspended;   // 进入休眠/退到后台
    JZSigVoid sigResumed;     // 从休眠/后台恢复

#ifdef HAS_JZWidget
    // ---- 顶层窗口 (JZWindow) ----
    // 列表由 JZWindow 构造/析构自动登记, 按创建顺序排列。
    std::vector<JZWindow*> topLevelWindows() const;

    // 当前活动窗口: 优先返回持有键盘焦点的那个; 应用整体失焦 (用户切到别的程序)
    // 时退回"最近激活过、且仍然可见"的窗口 (语义同 Qt)。都没有则返回 nullptr。
    JZWindow* activeWindow();

    // 记录"最近激活的窗口", 由 JZWindow 获得焦点时调用; 外部一般不需要直接调。
    void setActiveWindow(JZWindow* w);

    // 最后一个可见顶层窗口关闭时自动退出事件循环 (默认开, 等价 Qt 的
    // quitOnLastWindowClosed)。关掉后必须自行调 quit() 退出。
    void setQuitOnLastWindowClosed(bool on) { m_quitOnLastWindowClosed = on; }
    bool quitOnLastWindowClosed() const { return m_quitOnLastWindowClosed; }

    // 由 JZWindow 调用: 构造登记 / 析构注销 / 原生窗口被销毁时通知 (可能触发 quit)
    void addTopLevelWindow(JZWindow* w);
    void removeTopLevelWindow(JZWindow* w);
    void notifyWindowClosed(JZWindow* w);

    // ---- 全局样式表 (author 层, CSS 子集, 见 docs/jzstylesheet-design.md) ----
    // 作用于所有控件; 控件级 setStyleSheet 优先级更高 (等价 HTML 的 <style> vs style="")。
    // 返回 false 表示 CSS 有语法错误, 原因见 styleSheetError()。
    // 本阶段只做解析留档 (规则匹配/生效在后续里程碑接入)。
    bool setStyleSheet(const std::string& css);
    std::string styleSheet() const;
    std::string styleSheetError() const;
    // 解析结果 (未设置过则返回 nullptr); 供 JZWidget 侧做规则匹配
    const JZStyleSheetParser* styleSheetParser() const;
#endif

    // 同步派发: 同线程经目标线程 notify (先过对象事件过滤器链, 拦截则不派发);
    // 跨线程投递到目标线程并阻塞等待处理完。
    void sendEvent(JZObject *object, JZEvent *event);
    // 异步投递: 立即返回, 目标线程事件循环取出后同样经 notify/过滤器。
    void postEvent(JZObject *object, JZEvent *event);    

protected:    
    virtual void timerEvent(JZTimerEvent *event) override;
    void postEventAndWait(JZObject *object, JZEvent *event);
    
    JZThread *m_mainThread;

    std::vector<JZThread*> m_threads;
    JZMutex m_mutex;
    int m_returnCode;
    std::atomic<bool> m_suspended{ false };

#ifdef HAS_JZWidget
    // 顶层窗口 (由 JZWindow 构造/析构维护)
    std::vector<JZWindow*> m_topLevelWindows;
    JZWindow* m_activeWindow = nullptr;     // 最近激活过的窗口 (activeWindow 的回退值)
    bool m_quitOnLastWindowClosed = true;

    // 全局样式表 (懒创建: 首次 setStyleSheet 时 new)
    std::string m_styleSheetText;
    JZStyleSheetParser* m_styleSheet = nullptr;
#endif
};
// ⚠ 全局**变量**(不是函数): 动态库模式下同样要显式导出, 否则 exe 侧引用 jzApp
//   会报 LNK2001 "无法解析的外部符号 class JZApplication * jzApp"
//   (函数能靠类级导出属性, 变量只能自己带)。
extern JZFRAMEWORK_API JZApplication *jzApp;

#endif

