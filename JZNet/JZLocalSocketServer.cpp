#include "JZLocalSocketServer.h"
#include "JZLocalSocketClient.h"
#include "JZLocalSocketThread.h"
#include "JZApplication.h"
#include "JZUrl.h"

#include <cstring>
#include <string>
#include <unordered_map>
#include <cstddef>
#include <mutex>
#include <queue>
#include <vector>

#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
#  if (JZ_OS == JZ_OS_WINDOWS)
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    pragma comment(lib, "ws2_32.lib")
     // 句柄统一用 int 承载(见 JZLocalSocketClient.cpp 里的同名说明)
#    define JZ_LOCAL_INVALID_SOCKET (-1)
#    define JZ_LOCAL_SOCKET_ERROR (-1)
#  else
#    include <sys/socket.h>
#    include <sys/un.h>
#    include <netinet/in.h>
#    include <arpa/inet.h>
#    include <unistd.h>
#    include <fcntl.h>
#    define JZ_LOCAL_INVALID_SOCKET (-1)
#    define JZ_LOCAL_SOCKET_ERROR (-1)
#  endif
#else
// 嵌入式: 无操作系统级套接字, 通过全局 g_serverMap 被同进程客户端访问
#endif

// ===========================================================================
// 全局服务注册表(嵌入式平台客户端通过此访问同进程服务端; 正常OS下为空)
// ===========================================================================
std::unordered_map<std::string, JZLocalSocketServer*> JZLocalSocketServer::g_serverMap;

JZLocalSocketServer* JZLocalSocketServer::findServer(const std::string& name)
{
    auto it = g_serverMap.find(name);
    if (it == g_serverMap.end())
        return nullptr;
    return it->second;
}

void JZLocalSocketServer::registerServer(const std::string& name, JZLocalSocketServer* server)
{
    g_serverMap[name] = server;
}

void JZLocalSocketServer::unregisterServer(const std::string& name)
{
    auto it = g_serverMap.find(name);
    if (it == g_serverMap.end())
        return;
    g_serverMap.erase(it);
}

// ===========================================================================
// JZLocalSocketServer
// ===========================================================================
JZ_OBJECT_IMPL(JZLocalSocketServer, JZObject)

JZLocalSocketServer::JZLocalSocketServer(JZObject* parent)
    : JZObject(parent)
    , sigAccept(this)
    , sigError(this)
{
    JZLocalSocketThread* ioThread = JZLocalSocketThread::instance();
    if (ioThread)
        ioThread->addObject(this);
}

JZLocalSocketServer::~JZLocalSocketServer()
{
    close();
    JZLocalSocketThread* ioThread = JZLocalSocketThread::instance();
    if (ioThread)
        ioThread->removeObject(this);
    unregisterServer(m_name);
}

void JZLocalSocketServer::listen(const std::string& name)
{
    close();
    m_name = name;

#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    m_listenSock = JZ_LOCAL_INVALID_SOCKET;

#  if (JZ_OS == JZ_OS_LINUX)
    if (!name.empty() && name[0] == '/')
    {
        // 路径套接字: 先清理上次残留
        ::unlink(name.c_str());
        m_listenSock = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (m_listenSock == JZ_LOCAL_INVALID_SOCKET)
        {
            sigError.emit();
            return;
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, name.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(m_listenSock, (struct sockaddr*)&addr, sizeof(addr)) == JZ_LOCAL_SOCKET_ERROR)
        {
            close();
            sigError.emit();
            return;
        }
    }
    else
#  endif
    {
        // Linux 抽象套接字(以 '\0' 开头) 或 Windows 本地 TCP
        int port = 0;
#  if (JZ_OS == JZ_OS_WINDOWS)
        // 形如 "127.0.0.1:12345": 必须是 "host:port" —— 端口不能省, 否则客户端无从得知
        auto pos = name.find(':');
        if (pos == std::string::npos || pos + 1 >= name.size())
        {
            sigError.emit();
            return;
        }
        port = std::stoi(name.substr(pos + 1));
        if (port <= 0 || port > 65535)
        {
            sigError.emit();
            return;
        }
#  else
        // 抽象套接字名(去掉前导 '/'), 使用本地回环端口
        port = 0;
#  endif

#  if (JZ_OS == JZ_OS_LINUX)
        m_listenSock = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (m_listenSock == JZ_LOCAL_INVALID_SOCKET)
        {
            sigError.emit();
            return;
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        std::string abs = std::string("\0") + name;
        memcpy(addr.sun_path, abs.c_str(), abs.size());
        if (::bind(m_listenSock, (struct sockaddr*)&addr,
                   offsetof(struct sockaddr_un, sun_path) + abs.size()) == JZ_LOCAL_SOCKET_ERROR)
        {
            close();
            sigError.emit();
            return;
        }
#  else
        m_listenSock = (int)::socket(AF_INET, SOCK_STREAM, 0);
        if (m_listenSock == JZ_LOCAL_INVALID_SOCKET)
        {
            sigError.emit();
            return;
        }
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons((uint16_t)port);
        if (::bind(m_listenSock, (struct sockaddr*)&addr, sizeof(addr)) == JZ_LOCAL_SOCKET_ERROR)
        {
            close();
            sigError.emit();
            return;
        }
#  endif
    }

    if (::listen(m_listenSock, 8) == JZ_LOCAL_SOCKET_ERROR)
    {
        close();
        sigError.emit();
        return;
    }

#  if (JZ_OS == JZ_OS_LINUX)
    int flags = ::fcntl(m_listenSock, F_GETFL, 0);
    ::fcntl(m_listenSock, F_SETFL, flags | O_NONBLOCK);
#  else
    u_long mode = 1;
    ::ioctlsocket(m_listenSock, FIONBIO, &mode);
#  endif

    // 把监听 fd 注册进 JZLocalSocketThread 的 select 集合
    // (sigAccept 只在真有连接进来时发, 对齐 JZTcpServer)
    JZLocalSocketThread::instance()->registerServerListenFd(this);
#else
    // 嵌入式: 注册到全局变量, 等待同进程客户端连接
    registerServer(m_name, this);
#endif
}

void JZLocalSocketServer::close()
{
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    int listenFd = m_listenSock;
    m_listenSock = JZ_LOCAL_INVALID_SOCKET;

    std::vector<int> fds;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        for (auto& kv : m_conns)
        {
            // 连接对象可能由使用者延迟释放: 这里先把句柄与连接态清掉,
            // 避免它析构时再去 close 一个可能已被复用的 fd 号;
            // 同时摘掉回指(服务端析构后成员容器已不在, 不能再被回调)
            kv.second->m_sock = JZ_LOCAL_INVALID_SOCKET;
            kv.second->m_connected = false;
            kv.second->m_ownerServer = nullptr;
            fds.push_back(kv.first);
        }
        m_conns.clear();
        m_pending.clear();
    }

    JZLocalSocketThread* ioThread = JZLocalSocketThread::instance();
    if (!ioThread)   // 进程退出阶段: 线程已回收, fd 随进程关闭, 不用再逐个关
        return;
    if (listenFd != JZ_LOCAL_INVALID_SOCKET)
        ioThread->closeFd(listenFd);
    for (int fd : fds)
        ioThread->closeFd(fd);
#else
    for (auto& kv : m_clients)
        detachClient(kv.second);
    m_clients.clear();
    m_incoming.clear();
#endif
}

JZLocalSocketClient* JZLocalSocketServer::nextPendingConnection()
{
    // 本函数在服务端所属线程执行, 而 accept 侧在 JZLocalSocketThread 里 push ⇒ 加锁
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_pending.empty())
        return nullptr;
    JZLocalSocketClient* client = m_pending.front();
    m_pending.pop_front();
    return client;
}

void JZLocalSocketServer::customEvent(JZEvent* event)
{
    // 新连接到达(JZLocalSocketThread accept 后投递) → sigAccept, 对齐 JZTcpServer 语义
    if (event->type() == JZEvent_user + 2)
    {
        auto* e = static_cast<JZLocalSocketNotifyEvent*>(event);
        if (e->m_connected)
            sigAccept.emit();
        return;
    }
    // 其余事件(数据/断开)已按连接投递给各自的 client 对象, 交回基类
    JZObject::customEvent(event);
}

// ---------------------------------------------------------------------------
// 供 JZLocalSocketThread 调用(在线程上下文)
// ---------------------------------------------------------------------------
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
int JZLocalSocketServer::acceptNewClient()
{
    int newfd = (int)::accept(m_listenSock, nullptr, nullptr);
    if (newfd == JZ_LOCAL_INVALID_SOCKET)
        return JZ_LOCAL_INVALID_SOCKET;
#  if (JZ_OS == JZ_OS_LINUX)
    int flags = ::fcntl(newfd, F_GETFL, 0);
    ::fcntl(newfd, F_SETFL, flags | O_NONBLOCK);
#  else
    u_long mode = 1;
    ::ioctlsocket(newfd, FIONBIO, &mode);
#  endif
    return newfd;
}

JZLocalSocketClient* JZLocalSocketServer::createAcceptedClient(int fd)
{
    auto* client = new JZLocalSocketClient(this);
    // 本函数在线程上下文执行 ⇒ 新对象归属 JZLocalSocketThread。挪到服务端所属线程,
    // 让 sigReadyRead/readAll 回到使用者线程(与 JZTcpServer 在 accept 后 moveToThread 一致)
    client->moveToThread(thread());
    client->m_ownerServer = this;
    client->setSocketFd(fd);
    client->m_connected = true;

    std::lock_guard<std::mutex> lk(m_mtx);
    m_conns[fd] = client;
    m_pending.push_back(client);   // 等待 nextPendingConnection() 取回
    return client;
}

void JZLocalSocketServer::removeAcceptedClient(JZLocalSocketClient* client)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    for (auto it = m_conns.begin(); it != m_conns.end(); )
    {
        if (it->second == client)
            it = m_conns.erase(it);
        else
            ++it;
    }
    for (auto it = m_pending.begin(); it != m_pending.end(); )
    {
        if (*it == client)
            it = m_pending.erase(it);
        else
            ++it;
    }
    // fd 已被线程关闭: 清掉句柄, 防止使用者随后 delete 时 close 一个可能被复用的 fd 号
    client->m_sock = JZ_LOCAL_INVALID_SOCKET;
    client->m_connected = false;
    // 连接断开后由持有方(取回者)负责释放, 这里不 delete
}
#endif

// ---------------------------------------------------------------------------
// 嵌入式: 客户端内存队列通路(始终编译; 正常OS下 m_clients/m_incoming 为空, 无副作用)
// ---------------------------------------------------------------------------
void JZLocalSocketServer::attachClient(JZLocalSocketClient* client)
{
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_clients[client->m_name] = client;
        m_incoming[client];  // 初始化空队列
    }
    // 与正常 OS 的 accept 一致: 新连接到达时投递 sigAccept
    JZApplication::instance()->postEvent(this, new JZLocalSocketNotifyEvent(true));
}

void JZLocalSocketServer::detachClient(JZLocalSocketClient* client)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    for (auto it = m_clients.begin(); it != m_clients.end(); )
    {
        if (it->second == client)
            it = m_clients.erase(it);
        else
            ++it;
    }
    m_incoming.erase(client);
}

void JZLocalSocketServer::deliverToClient(JZLocalSocketClient* client,
                                          const char* data, int len, bool binary)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    m_incoming[client].push(std::string(data, len));
    // 投递事件到客户端所属线程
    JZApplication::instance()->postEvent(
        client, new JZLocalSocketDataEvent(std::string(data, len), binary));
}
