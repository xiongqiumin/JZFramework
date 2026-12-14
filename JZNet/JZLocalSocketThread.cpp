#include "JZLocalSocketThread.h"
#include "JZLocalSocketServer.h"
#include "JZLocalSocketClient.h"
#include "JZApplication.h"
#include "JZStd.h"

#include <cstring>

#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
#  if (JZ_OS == JZ_OS_WINDOWS)
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    pragma comment(lib, "ws2_32.lib")
     // 句柄统一用 int 承载(见 JZLocalSocketClient.cpp 里的同名说明)
#    define JZ_LOCAL_INVALID_SOCKET (-1)
#    define JZ_LOCAL_SOCKET_ERROR (-1)
#    define jz_local_close closesocket
#  else
#    include <sys/types.h>
#    include <sys/socket.h>
#    include <sys/select.h>
#    include <unistd.h>
#    include <errno.h>
#    define JZ_LOCAL_INVALID_SOCKET (-1)
#    define JZ_LOCAL_SOCKET_ERROR (-1)
#    define jz_local_close ::close
     // 对端已关闭时 write 会触发 SIGPIPE(默认动作=杀进程), 发的时候直接禁掉;
     // Windows 没有这个信号, 也没有 MSG_NOSIGNAL
#    define JZ_LOCAL_SEND_FLAGS MSG_NOSIGNAL
#  endif
#endif
#ifndef JZ_LOCAL_SEND_FLAGS
#  define JZ_LOCAL_SEND_FLAGS 0
#endif

namespace
{
// 只在"投递事件"这一步持 JZObjectPointerGuard: Guard 拿 jzApp->globalLock(),
// 析构侧的 clearGuardPointer() 也拿这把锁, 所以它能挡住 check→postEvent 窗口里的
// delete。⚠ 不能把 Guard 横跨 accept/recv/closeFd/发信号等操作 —— 那些路径里
// 也会拿 globalLock(如 JZSignal::emit), 持锁重入会直接死锁(实测)。
void postEventToAlive(const JZObjectPointer& target, JZEvent* event)
{
    JZObjectPointer p = target;   // Guard 需要非 const 指针
    JZObjectPointerGuard guard(&p);
    JZObject* obj = guard.object();
    if (!obj)
    {
        delete event;
        return;
    }
    JZApplication::instance()->postEvent(obj, event);
}
} // namespace

// ---------------------------------------------------------------------------
static JZLocalSocketThread* g_localSocketThread = nullptr;

JZLocalSocketThread* JZLocalSocketThread::instance()
{
    // jzApp 已析构(进程退出阶段)就不再创建: 晚于它创建的线程会落在 jzApp 之后,
    // 既没人回收, 也会让 ~JZApplication 的 "线程表必须为空" 断言失败
    if (!g_localSocketThread && jzApp)
        g_localSocketThread = new JZLocalSocketThread(jzApp);
    return g_localSocketThread;
}

JZLocalSocketThread::JZLocalSocketThread(JZObject* parent)
    : JZThread(parent)
{
    JZThreadConfig cfg;
    cfg.stackSize = 8 * 1024;
    cfg.priority = 5;

    moveToThread(this);
    setObjectName("JZLocalSocketThread");
    setConfig(cfg);
}

JZLocalSocketThread::~JZLocalSocketThread()
{
    quit();
    wait();
    g_localSocketThread = nullptr;
}

void JZLocalSocketThread::addObject(JZLocalSocketServer* server)
{
    bool needStart = false;
    {
        JZMutexLocker locker(&m_mutex);
        if (!vec_contains(m_servers, server))
            m_servers.push_back(server);
        // 这里必须"先占位再判断": start() 拉起的新线程要跑进 run() 才会置位,
        // 若只读标志, 主线程紧接着的 addObject 会误判成"线程没在跑" → wait() join
        // 一个正在跑的线程 → 死锁(实测 5 次里 1 次)
        needStart = !m_ioActive.exchange(true);
    }
    // ⚠ wait() 必须在锁外: 线程收尾时 hasObjects()/poll 也要拿 m_mutex, 持锁 join 会死锁。
    // 走到这里说明上一轮 run() 已经退出循环(它退出前才把标志置回 false), 所以 join 一定
    // 能返回; 回收句柄也是必须的, 否则 start() 里给 joinable 句柄赋值会直接 terminate。
    if (needStart)
    {
        wait();
        start();
    }
}

void JZLocalSocketThread::addObject(JZLocalSocketClient* client)
{
    bool needStart = false;
    {
        JZMutexLocker locker(&m_mutex);
        if (!vec_contains(m_clients, client))
            m_clients.push_back(client);
        needStart = !m_ioActive.exchange(true);
    }
    if (needStart)
    {
        wait();
        start();
    }
}

void JZLocalSocketThread::removeObject(JZLocalSocketServer* server)
{
    JZMutexLocker locker(&m_mutex);
    for (auto it = m_fdMap.begin(); it != m_fdMap.end(); )
    {
        if (it->second.server == server)
            it = m_fdMap.erase(it);
        else
            ++it;
    }
    vec_removeAll(m_servers, server);
}

void JZLocalSocketThread::removeObject(JZLocalSocketClient* client)
{
    {
        JZMutexLocker locker(&m_mutex);
        for (auto it = m_fdMap.begin(); it != m_fdMap.end(); )
        {
            if (it->second.client == client || it->second.owner.object() == client)
                it = m_fdMap.erase(it);
            else
                ++it;
        }
        vec_removeAll(m_clients, client);
    }
    wakeUp();   // 让 run 循环尽快发现"没对象了", 好收尾退出
}

bool JZLocalSocketThread::hasObjects()
{
    JZMutexLocker locker(&m_mutex);
    if (!m_servers.empty() || !m_clients.empty())
        return true;
    if (!m_fdMap.empty() || !m_writes.empty() || !m_outQueues.empty())
        return true;
    return false;
}

void JZLocalSocketThread::registerServerListenFd(JZLocalSocketServer* server)
{
    JZMutexLocker locker(&m_mutex);
    int fd = server->listenSocketFd();
    if (fd < 0)
        return;
    Conn c;
    c.owner = server->guardPointer();
    c.isListen = true;
    c.server = server;
    m_fdMap[fd] = c;
}

void JZLocalSocketThread::registerAcceptedFd(JZLocalSocketServer* server,
                                            JZLocalSocketClient* client, int fd)
{
    JZMutexLocker locker(&m_mutex);
    Conn c;
    c.owner = client->guardPointer();   // 数据直接投递给 client 对象(对齐 JZTcpSocket)
    c.isListen = false;
    c.server = server;
    c.client = client;
    m_fdMap[fd] = c;
}

void JZLocalSocketThread::closeFd(int fd)
{
    JZMutexLocker locker(&m_mutex);
    auto it = m_fdMap.find(fd);
    if (it != m_fdMap.end())
        m_fdMap.erase(it);
    m_outQueues.erase(fd);      // 挂在该 fd 上没发完的数据一并丢弃
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    if (fd >= 0)
        jz_local_close(fd);
#endif
}

void JZLocalSocketThread::postWrite(JZLocalSocketClient* client, const JZByteArray& data)
{
    if (!client)
        return;
    {
        JZMutexLocker locker(&m_mutex);
        PendingWrite w;
        w.client = client->guardPointer();
        w.data = data;
        m_writes.push_back(std::move(w));
    }
    wakeUp();   // 唤醒 run 循环立即发送
}

void JZLocalSocketThread::pollSockets()
{
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    fd_set read_fds;
    FD_ZERO(&read_fds);
    int maxfd = -1;

    {
        JZMutexLocker locker(&m_mutex);
        // 监听套接字
        for (auto* s : m_servers)
        {
            int fd = s->listenSocketFd();
            if (fd >= 0 && m_fdMap.find(fd) == m_fdMap.end())
            {
                // 确保已登记(防止 listen 后未显式 register)
                Conn c; c.owner = s->guardPointer(); c.isListen = true; c.server = s;
                m_fdMap[fd] = c;
            }
        }
        // 主动连接的客户端
        for (auto* c : m_clients)
        {
            int fd = c->socketFd();
            if (fd >= 0 && m_fdMap.find(fd) == m_fdMap.end())
            {
                Conn cc; cc.owner = c->guardPointer();
                m_fdMap[fd] = cc;
            }
        }
        // ⚠ 读集合必须取 m_fdMap 的全部 fd —— 含 accept 出来的连接:
        // 它们只登记在 m_fdMap 里, 不在 m_servers / m_clients 里。
        for (auto& kv : m_fdMap)
        {
            int fd = kv.first;
            FD_SET(fd, &read_fds);
            if (fd > maxfd)
                maxfd = fd;
        }
    }

    if (maxfd < 0)
    {
        // 没有任何 fd 可等: 空转会让本线程吃满一个核, 睡一个轮询周期再回来
        JZThread::msleep(20);
        return;
    }

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 20000;   // 20ms 轮询
    int ret = ::select(maxfd + 1, &read_fds, nullptr, nullptr, &tv);
    if (ret <= 0)
        return;

    // 收集可读 fd 列表, 释放锁后再处理
    std::vector<int> ready;
    {
        JZMutexLocker locker(&m_mutex);
        for (auto& kv : m_fdMap)
        {
            int fd = kv.first;
            if (FD_ISSET(fd, &read_fds))
                ready.push_back(fd);
        }
    }

    for (int fd : ready)
    {
        Conn conn;
        {
            JZMutexLocker locker(&m_mutex);
            auto it = m_fdMap.find(fd);
            if (it == m_fdMap.end())
                continue;
            conn = it->second;
        }

        // ⚠ JZObjectPointer::object() 取到的裸指针不能跨线程使用: 主线程随时可能
        // delete 该对象, 之前 check→postEvent 的窗口实测偶发 0xC0000005。
        // 所有投递统一走 postEventToAlive() —— 在投递的瞬间持 Guard 保活对象,
        // 且不在持锁期间做 accept/recv/closeFd/发信号, 避免 globalLock 重入死锁。
        if (!conn.owner.object())
            continue;

        if (conn.isListen)
        {
            // 接受新连接。⚠ 这里不能持 JZObjectPointerGuard 跨 createAcceptedClient:
            // 它会 new JZLocalSocketClient, 而 JZObject 构造里 jzApp->currentThread()
            // 也要拿 globalLock —— 同一线程重入非递归锁会抛 system_error → terminate。
            // 事件投递仍走 postEventToAlive (Guard 只覆盖投递那一小段)。
            int newfd = conn.server->acceptNewClient();
            if (newfd >= 0)
            {
                JZLocalSocketClient* client = conn.server->createAcceptedClient(newfd);
                registerAcceptedFd(conn.server, client, newfd);
                client->markConnected();
                postEventToAlive(conn.owner, new JZLocalSocketNotifyEvent(true));
            }
            continue;
        }

        // 读取数据; 投递时由 postEventToAlive 保活 target
        char buf[4096];
        int n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0)
        {
            std::string data(buf, n);
            postEventToAlive(conn.owner, new JZLocalSocketDataEvent(data, false));
        }
        else
        {
#if (JZ_OS == JZ_OS_LINUX)
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
#else
            if (n < 0 && ::WSAGetLastError() == WSAEWOULDBLOCK)
                continue;
#endif
            // 对端关闭 / 真错误: 统一收尾。不再经 conn.server 裸指针回写 client
            // 状态(server 可能已在别的线程析构), 直接清被短 Guard 保活的 client。
            closeFd(fd);
            if (conn.client)
            {
                JZObjectPointerGuard guard(&conn.owner);
                if (guard.object())
                {
                    conn.client->m_sock = JZ_LOCAL_INVALID_SOCKET;
                    conn.client->m_connected = false;
                }
            }
            postEventToAlive(conn.owner, new JZLocalSocketNotifyEvent(false));
        }
    }
#else
    // 嵌入式平台: 没有操作系统级套接字, 不进行 select 轮询
    JZThread::msleep(20);
#endif
}

void JZLocalSocketThread::processWrites()
{
    std::vector<PendingWrite> batch;
    {
        JZMutexLocker locker(&m_mutex);
        if (m_writes.empty())
            return;
        batch.swap(m_writes);
    }

    for (auto& w : batch)
    {
        // 与 pollSockets 同理: 取到裸指针后到 doWrite 之间必须有 Guard 保活,
        // 否则主线程 delete client 后 doWrite 会读到已释放的对象。
        JZObjectPointerGuard guard(&w.client);
        JZLocalSocketClient* client = static_cast<JZLocalSocketClient*>(guard.object());
        if (!client)
            continue;
        doWrite(client, w.data);   // 在线程上下文执行真正的发送
    }
}

// 在 JZLocalSocketThread 线程上下文执行, 完成真正的套接字发送
void JZLocalSocketThread::doWrite(JZLocalSocketClient* client, const JZByteArray& data)
{
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    int sock = client->socketFd();
    if (sock == JZ_LOCAL_INVALID_SOCKET || data.isEmpty())
        return;
    {
        JZMutexLocker locker(&m_mutex);
        OutQueue& q = m_outQueues[sock];
        q.data.append(data);
    }
    flushFd(sock);
#else
    if (client->isConnected())
    {
        JZLocalSocketServer* server = JZLocalSocketServer::findServer(client->name());
        if (server)
            server->deliverToClient(client, data.constData(), data.size(), true);
    }
#endif
}

// 把一个 fd 上挂着的剩余数据尽量发完; 发不动(WOULDBLOCK)就留着下一轮
void JZLocalSocketThread::flushFd(int fd)
{
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    JZMutexLocker locker(&m_mutex);
    auto it = m_outQueues.find(fd);
    if (it == m_outQueues.end())
        return;

    OutQueue& q = it->second;
    int len = q.data.size();
    while (q.offset < len)
    {
        int n = (int)::send(fd, q.data.constData() + q.offset, len - q.offset, JZ_LOCAL_SEND_FLAGS);
        if (n == 0)
            break;
        if (n == JZ_LOCAL_SOCKET_ERROR)
        {
#  if (JZ_OS == JZ_OS_LINUX)
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
#  else
            if (::WSAGetLastError() == WSAEWOULDBLOCK)
                return;
#  endif
            // 真错误: 剩余数据丢弃, 断开由读侧(recv 返回 0/错误)统一收尾
            m_outQueues.erase(it);
            return;
        }
        q.offset += n;
    }
    m_outQueues.erase(it);
#else
    (void)fd;
#endif
}

void JZLocalSocketThread::flushWrites()
{
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    std::vector<int> fds;
    {
        JZMutexLocker locker(&m_mutex);
        for (auto& kv : m_outQueues)
            fds.push_back(kv.first);
    }
    for (int fd : fds)
        flushFd(fd);
#endif
}

void JZLocalSocketThread::run()
{
    m_ioActive.store(true);

    while (m_running)
    {
        // 没对象可服务就收尾: 常驻的 JZThread 会一直留在 jzApp 的线程表里,
        // 而 ~JZApplication 断言"线程表必须为空"(失败即 FATAL→abort)
        if (!hasObjects())
            break;

        processWrites();
        flushWrites();
        pollSockets();
        processEvents();
    }

    // 结束前把本对象挪回主线程: 否则主线程 delete 它时,
    // JZThread::cancelObjectTimers 的 JZ_ASSERT(currentThread()==this) 会失败。
    // (重启后本对象就一直在主线程名下, 这里不会再挪)
    if (jzApp && jzApp->thread() && thread() == jzApp->currentThread())
        moveToThread(jzApp->thread());

    m_ioActive.store(false);
}
