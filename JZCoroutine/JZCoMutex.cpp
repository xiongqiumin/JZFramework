#include "JZCoMutex.h"
#include "JZCo.h"

//JZCoMutex
JZCoMutex::JZCoMutex() 
    :m_locked(false)
{
}

JZCoMutex::~JZCoMutex()
{
    JZ_ASSERT(!m_locked);
}

bool JZCoMutex::tryLock()
{
    if (m_locked)
        return false;

    m_locked = true;
    return true;
}

void JZCoMutex::lock()
{
    // 谓词等待: 唤醒后必须重新竞争并置位, 否则释放者与等待者之间所有权没有移交
    while (m_locked)
        m_cond.wait();
    m_locked = true;
}

void JZCoMutex::unlock()
{
    if (m_locked)
    {
        m_locked = false;
        m_cond.wakeOne();
    }
}

//JZCoMutexLocker
JZCoMutexLocker::JZCoMutexLocker(JZCoMutex *mutex)
{
    m_mutex = mutex;
    m_mutex->lock();
}

JZCoMutexLocker::~JZCoMutexLocker()
{
    m_mutex->unlock();
}