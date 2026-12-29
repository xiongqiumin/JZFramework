#ifndef JZCO_SEMAPHORE_H_
#define JZCO_SEMAPHORE_H_
#include <memory>
#include <queue>
#include "JZGlobal.h"

class JZCoCoroutine;
class JZFRAMEWORK_API JZCoSemaphore
{
public:    
    explicit JZCoSemaphore(int n = 0);
    ~JZCoSemaphore();

    void acquire(int n = 1);
    int available() const;
    void release(int n = 1);
    bool tryAcquire(int n = 1);
    bool tryAcquire(int n, int timeout);

private:    
    struct WaitNode {
        JZCoCoroutine* co;
        int needCount;
        std::shared_ptr<bool> pending;   // 超时与 release 共享, 保证只 resume 一次

        WaitNode(JZCoCoroutine* c, int need, std::shared_ptr<bool> p)
            : co(c), needCount(need), pending(std::move(p)) {}
    };

    int m_count;
    std::queue<WaitNode> m_waitList;     // 仅主线程访问

    bool doAcquire(int n, int timeout);
    void wakeupWaiting();
    void removeFromWaitList(JZCoCoroutine* co, const std::shared_ptr<bool>& pending);
};

#endif