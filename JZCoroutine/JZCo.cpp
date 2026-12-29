#include "JZCo.h"
#include "JZCoWatch.h"
#include "JZPlatform.h"
#include "JZTimer.h"
#include "JZApplication.h"
#include "JZDebug.h"

void jzco_init()
{
    auto co = new JZCoScheduler(jzApp);
    co->init();
}

void jzco_yield()
{
    auto co = g_scheduler->currentCoroutine();
    g_scheduler->yield(co);
}

void jzco_resume(JZCoCoroutine* co)
{
    g_scheduler->resume(co);
}

void jzco_sleep(int ms)
{
    JZ_ASSERT(ms >= 0);
    JZ_ASSERT_X(g_scheduler->currentCoroutine(), "jzco_sleep must use in coroutine");

    JZCoCoroutine* task = g_scheduler->currentCoroutine();
    JZTimer t;
    t.setSingleShot(true);
    connect(&t.sigTimeout, [task] { g_scheduler->resume(task); });
    
    t.start(ms);
    g_scheduler->yield(task);
    t.stop();
}

void jzco_waitCoroutine(const std::vector<JZCoCoroutinePtr>& co_list)
{
    
    while (true)
    {
        bool all_finish = true;
        for (int i = 0; i < co_list.size(); i++)
        {
            if (!co_list[i]->isFinish())
            {
                all_finish = false;
                break;
            }
        }
        if (all_finish)
            return;

        if(g_scheduler->isInCoroutine())
            jzco_sleep(20);
        else
        {
            jzApp->processEvents();
            JZThread::msleep(20);
        }
    }
}

JZCoCoroutinePtr jzco_after(int ms)
{
    JZCoCoroutinePtr ptr = jzco_spawn([ms]{
        jzco_sleep(ms);
    });
    return ptr;
}

void jzco_submitAndWait(const std::function<void()> & func)
{
    JZCoCondition cond;
    JZCoThreadPool::instance()->addTask(&cond, func);
    cond.wait();    
}

JZCoCoroutinePtr jzco_waitAny(const std::vector<JZCoCoroutinePtr> &co_list, int ms)
{
    if (co_list.empty())
    {
        jzWarning() << "jzco_waitAll co_list is empty";
        return JZCoCoroutinePtr();
    }

    // 上下文相关的等待由 JZCoWatch 内部处理:
    //   协程内 -> JZCoCondition 让出(调度出去); 主线程 -> JZEventLoop 等待
    JZCoWatch watch;
    if(ms == -1)
    {
        return watch.waitAny(co_list);
    }
    else
    {
        auto after = jzco_after(ms);
        std::vector<JZCoCoroutinePtr> tmp_list = co_list;
        tmp_list.push_back(after);
        JZCoCoroutinePtr ptr = watch.waitAny(tmp_list);
        if(ptr == after)
            return JZCoCoroutinePtr();
        else
            return ptr;
    }
}

namespace
{
// jzco_waitAll(co_list, ms) 超时路径专用: 可被外部取消的 JZCoWatch。
// cancel() 只唤醒并结束内部等待协程, co_list 里仍在执行的任务继续跑。
class JZCoWaitAllWatch : public JZCoWatch
{
public:
    void cancel()
    {
        m_cancelled = true;
        if (m_mode == Mode::All)
        {
            m_mode = Mode::None;
            m_cond.wakeAll();
        }
    }

    void waitAllOrCancel(const std::vector<JZCoCoroutinePtr> &co_list)
    {
        if (m_cancelled)
            return;
        waitAll(co_list);
    }

protected:
    bool m_cancelled = false;
};
}

bool jzco_waitAll(const std::vector<JZCoCoroutinePtr> &co_list,int ms)
{
    if (co_list.empty())
    {
        jzWarning() << "jzco_waitAny co_list is empty";
        return true;
    }

    JZCoWatch watch;
    if(ms == -1)
    {
        watch.waitAll(co_list);
        return true;
    }
    else
    {
        JZCoCoroutinePtr after = jzco_after(ms);
        auto wait_all_watch = std::make_shared<JZCoWaitAllWatch>();
        JZCoCoroutinePtr wait_all = jzco_spawn([co_list, wait_all_watch]{
            wait_all_watch->waitAllOrCancel(co_list);
        });

        JZCoCoroutinePtr ret = watch.waitAny({wait_all, after});
        if (ret == wait_all)
            return true;

        // 超时: 取消内部等待协程并等它结束(释放 co_list 引用), 不取消 co_list 里的任务
        wait_all_watch->cancel();
        watch.waitAll({wait_all});
        return false;
    }
}

void jzco_waitAllCoroutines()
{
    // 协程可能在其内部再启动协程, 不能用某一时刻的快照一次等待
    // JZCoWatch 绑定 g_scheduler, 每收到 sigFinished 就判断调度器里是否已全部结束
    JZCoWatch watch;
    watch.waitAllCoroutines();
}

JZCoCoroutinePtr jzco_spawn(const std::function<void()> &func, int stack_size)
{
    JZCoCoroutinePtr ptr = JZCoCoroutinePtr(new JZCoCoroutine(stack_size));    
    ptr->setTask(func);
    g_scheduler->startTask(ptr);
    return ptr;
}

void jzco_start(JZCoCoroutinePtr co_ptr)
{
    g_scheduler->startTask(co_ptr);
}