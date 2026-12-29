#include "JZTimer.h"
#include "JZCoCoroutine.h"
#include "JZApplication.h"
#include "JZDebug.h"
#include "JZThread.h"

class JZCoEvent : public JZEvent
{
public:
    JZCoEvent() 
        :JZEvent(JZEvent_co)
    {
    }

    JZCoCoroutinePtr task;
};

//JZCoCoroutine
JZCoCoroutine::JZCoCoroutine(int stack_size)
{
    m_ctx = createContext(this, stack_size);
    m_interrupt = false;
    m_finish = false;
}

JZCoCoroutine::~JZCoCoroutine()
{
    JZ_ASSERT(!m_ctx); //在调度器中释放
}

std::string JZCoCoroutine::name()
{
    return m_name;
}

void JZCoCoroutine::setName(std::string name)
{
    m_name = name;
}

void JZCoCoroutine::setTask(const std::function<void()>& func)
{
    m_func = func;
}

void JZCoCoroutine::run()
{
    m_func();
}

void JZCoCoroutine::quit()
{
    m_interrupt = true;
}

bool JZCoCoroutine::isInterrupt() const
{
    return m_interrupt;
}

bool JZCoCoroutine::isFinish() const
{
    return m_finish;
}

void JZCoCoroutine::beforeYield()
{
}

void JZCoCoroutine::beforeResume()
{
}

void JZCoCoroutine::endTask()
{
}

//JZCoScheduler
JZCoScheduler* g_scheduler = nullptr;
JZCoScheduler::JZCoScheduler(JZObject* parent)
    :JZObject(parent)
    ,sigFinished(this)
{
    JZ_ASSERT(!g_scheduler);

    m_mainCtx = nullptr;
    m_co = nullptr;
    g_scheduler = this;
}

JZCoScheduler::~JZCoScheduler()
{
    onClearContext();
    if(m_mainCtx)
        destoryMainContext(m_mainCtx);

    g_scheduler = nullptr;
}

void JZCoScheduler::init()
{
    m_mainCtx = createMainContext();
}

bool JZCoScheduler::isInCoroutine()
{
    return (m_co != nullptr);
}

void JZCoScheduler::yield(JZCoCoroutine* co)
{
    JZ_ASSERT(co && co == m_co);
    co->beforeYield();

    CO_CONTEXT_HANDLE cur = getCoContextHandle(co->m_ctx);
    CO_CONTEXT_HANDLE next = getMainContextHandle(g_scheduler->mainContext());

    m_co = nullptr;
    switchCoroutine(cur, next);
}

void JZCoScheduler::resume(JZCoCoroutine* co)
{
    JZ_ASSERT(co && !m_co);
    if (!co || co->m_finish || !co->m_ctx)
        return;   // 过期/重复 resume: 协程已结束, 不能再切进其栈

    co->beforeResume();

    CO_CONTEXT_HANDLE cur;
    if (m_co)
        cur = getCoContextHandle(m_co->m_ctx);
    else
        cur = getMainContextHandle(g_scheduler->mainContext());

    CO_CONTEXT_HANDLE next = getCoContextHandle(co->m_ctx);
    
    m_co = co;
    switchCoroutine(cur, next);
}

void JZCoScheduler::startTask(JZCoCoroutinePtr task)
{
    task->m_finish = false;
    m_coList.push_back(task);

    JZTimer::singleShot(0, this, [this, task] {
        JZ_ASSERT(!task->m_finish);
        resume(task.get());
    });
}

void JZCoScheduler::endTask(JZCoCoroutine *task)
{
    JZ_ASSERT(task == m_co);
    m_co = nullptr;

    auto ctx = task->m_ctx;
    m_finished.push_back(ctx);

    CO_CONTEXT_HANDLE cur = getCoContextHandle(task->m_ctx);
    CO_CONTEXT_HANDLE next = getMainContextHandle(g_scheduler->mainContext());

    task->m_finish = true;
    task->m_ctx = nullptr;

    JZCoCoroutinePtr task_ptr;
    for (int i = 0; i < m_coList.size(); i++)
    {
        if (m_coList[i].get() == task)
        {
            task_ptr = m_coList[i];
            task->endTask();
            vec_removeAt(m_coList,i);
            break;
        }
    }

    auto event = new JZCoEvent();
    event->task = task_ptr;
    jzApp->postEvent(this, event);
    // 切回主上下文后本纤程不会再恢复, 栈上局部变量不会析构:
    // 必须在这里释放 task_ptr, 否则协程对象(及其闭包捕获)会永久多一份引用
    task_ptr.reset();
    switchCoroutine(cur,next);
}

JZCoMainContext* JZCoScheduler::mainContext()
{
    return m_mainCtx;
}

JZCoCoroutine* JZCoScheduler::currentCoroutine()
{
    return m_co;
}

std::vector<JZCoCoroutinePtr> JZCoScheduler::coroutineList()
{
    return m_coList;
}

void JZCoScheduler::onClearContext()
{
    for (int i = 0; i < m_finished.size(); i++)
        destoryContext(m_finished[i]);
    m_finished.clear();
}

bool JZCoScheduler::event(JZEvent* event)
{
    if (event->type() == JZEvent_co)
    {   
        onClearContext();
        
        JZCoEvent *co_event = (JZCoEvent *)event;
        // 通知协程监视器(如 JZCoWatch) 该协程已结束
        sigFinished.emit(co_event->task.get());
        return true;
    }

    return JZObject::event(event);
}

//JZCoCondition
JZCoCondition::JZCoCondition()
{
}

void JZCoCondition::wait(int timeout)
{
    JZCoCoroutine* co = g_scheduler->currentCoroutine();
    if (!co)
    {
        JZ_ASSERT_X(co, "JZCoCondition::wait 必须在协程中调用");
        return;
    }

    auto pending = std::make_shared<bool>(true);
    m_coList.push_back(WaitNode{ co, pending });

    JZTimer t;
    t.setSingleShot(true);
    if (timeout != -1)
    {
        connect(&t.sigTimeout, [co, pending] {
            if (*pending)
            {
                *pending = false;
                g_scheduler->resume(co);
            }
        });
        t.start(timeout);
    }
    g_scheduler->yield(co);
    t.stop();

    for (auto it = m_coList.begin(); it != m_coList.end(); ++it)
    {
        if (it->co == co && it->pending == pending)
        {
            m_coList.erase(it);
            break;
        }
    }
}

void JZCoCondition::wakeOne()
{
    while (!m_coList.empty())
    {
        WaitNode node = m_coList.front();
        m_coList.erase(m_coList.begin());
        if (!*node.pending)
            continue;   // 超时已经触发, 不再重复 resume

        *node.pending = false;
        JZCoCoroutine* co = node.co;
        JZTimer::singleShot(0, [co] { g_scheduler->resume(co); });
        return;
    }
}

void JZCoCondition::wakeAll()
{
    std::vector<JZCoCoroutine*> co_list;
    for (auto &node : m_coList)
    {
        if (!*node.pending)
            continue;
        *node.pending = false;
        co_list.push_back(node.co);
    }
    m_coList.clear();

    if (!co_list.empty())
    {
        JZTimer::singleShot(0, [co_list]
            {
                for (int i = 0; i < (int)co_list.size(); i++)
                    g_scheduler->resume(co_list[i]);
            });
    }
}

//JZCoThread
class JZCoThread : public JZThread
{
public:
    void run()
    {
        while(!isRequestInterruption())
        {
            JZCoThreadPool::JZCoJob job;
            {
                JZMutexLocker locker(&pool->m_mutex);
                if(pool->m_jobs.size() > 0)
                {
                    job = pool->m_jobs.front();
                    pool->m_jobs.pop_front();
                }
            }            

            if(job.task)
            {
                job.task();
                JZCoCondition* cond = job.cond;
                runOnThread(jzApp->mainThread(), [cond]{ cond->wakeAll(); });
            }
            else
            {
                JZMutexLocker locker(&pool->m_mutex);
                pool->m_cond.wait(locker);
            }
        }
    }

    JZCoThreadPool *pool;
};

//JZCoThreadPool
JZCoThreadPool *JZCoThreadPool::instance()
{
    static JZCoThreadPool *inst = new JZCoThreadPool(jzApp);
    return inst;
}

JZCoThreadPool::JZCoThreadPool(JZObject *parent)
    :JZObject(parent)
{
    for(int i = 0; i < 1; i++)
    {
        JZCoThread *t = new JZCoThread();
        t->setParent(this);
        t->pool = this;
        t->start();
        m_threads.push_back(t);
    }
}

JZCoThreadPool::~JZCoThreadPool()
{
    for (auto t : m_threads) {
        t->quit();
    }

    m_cond.notify_all();

    for (auto t : m_threads) {
        t->wait();
    }
}

void JZCoThreadPool::addTask(JZCoCondition *cond, const std::function<void()> &task)
{
    JZCoJob job;
    job.cond = cond;
    job.task = task;
    {
        JZMutexLocker locker(&m_mutex);
        m_jobs.push_back(job);
    }
    m_cond.notify_one();
}