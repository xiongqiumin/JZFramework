#include "JZLocalSocketClient.h"
#include "JZLocalSocketServer.h"
#include "JZLocalSocketThread.h"
#include "JZLocalSocketUnix.h"
#include "JZApplication.h"
#include "JZUrl.h"

#include <cstring>
#include <string>
#include <thread>

#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
#  if (JZ_OS == JZ_OS_WINDOWS)
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    pragma comment(lib, "ws2_32.lib")
     // 句柄统一用 int 承载(socketFd() 返回 int): Windows 的 SOCKET 是 UINT_PTR,
     // 错误值 INVALID_SOCKET(~0) 截到 int 就是 -1, 与 Linux 口径一致
#    define JZ_LOCAL_INVALID_SOCKET (-1)
#    define JZ_LOCAL_SOCKET_ERROR (-1)
#  else
#    include <sys/socket.h>
#    include <sys/un.h>
#    include <netinet/in.h>
#    include <arpa/inet.h>
#    include <unistd.h>
#    include <fcntl.h>
#    include <errno.h>
#    define JZ_LOCAL_INVALID_SOCKET (-1)
#    define JZ_LOCAL_SOCKET_ERROR (-1)
#  endif
#else
// 嵌入式: 无操作系统级套接字, 通过全局变量访问同进程内的服务端
#endif

// ---------------------------------------------------------------------------
// 底层错误码 -> 能直接看懂的文本(sigError 里带出去, 免得只看到一个"connect error")
// ---------------------------------------------------------------------------
static std::string jzLocalErrorText(const std::string& what)
{
#if (JZ_OS == JZ_OS_LINUX)
    return what + ": " + strerror(errno) + " (errno=" + std::to_string(errno) + ")";
#elif (JZ_OS == JZ_OS_WINDOWS)
    return what + " (WSA=" + std::to_string((int)::WSAGetLastError()) + ")";
#else
    return what;
#endif
}

// ---------------------------------------------------------------------------
// 跨线程把接收到的数据/状态投递回对象所属线程
// ---------------------------------------------------------------------------
JZLocalSocketDataEvent::JZLocalSocketDataEvent(std::string data, bool binary)
    : JZEvent(JZEvent_user + 1)
    , m_data(std::move(data))
    , m_binary(binary)
{
}

JZLocalSocketNotifyEvent::JZLocalSocketNotifyEvent(bool connected)
    : JZEvent(JZEvent_user + 2)
    , m_connected(connected)
{
}

// ===========================================================================
// JZLocalSocketClient
// ===========================================================================
JZ_OBJECT_IMPL(JZLocalSocketClient, JZObject)

JZLocalSocketClient::JZLocalSocketClient(JZObject* parent)
    : JZObject(parent)
    , sigConnected(this)
    , sigDisconnected(this)
    , sigReadyRead(this)
    , sigError(this)
{
}

JZLocalSocketClient::~JZLocalSocketClient()
{
    disconnectFromHost();
    JZLocalSocketThread* ioThread = JZLocalSocketThread::instance();
    if (ioThread)   // 进程退出阶段 jzApp 可能已经没了, 此时不再创建 IO 线程
        ioThread->removeObject(this);
    if (m_ownerServer)
        m_ownerServer->removeAcceptedClient(this);   // 仅摘表, 不 delete
    m_ownerServer = nullptr;
}

void JZLocalSocketClient::connectToHost(const JZNetworkRequest& req)
{
    disconnectFromHost();
    const JZUrl& url = req.url();
    m_name = url.host();

#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    m_sock = JZ_LOCAL_INVALID_SOCKET;

#  if (JZ_OS == JZ_OS_LINUX)
    if (url.scheme() == "local")
    {
        // local:///tmp/x.sock → "/tmp/x.sock"(路径 socket)
        // local://jzapp       → "jzapp"(抽象 socket); JZUrl 在无路径时 path 给的是 "/"
        std::string sockName = (url.path().size() > 1) ? url.path() : url.host();
        m_name = sockName;

        struct sockaddr_un addr;
        socklen_t addrLen = 0;
        if (!jzLocalUnixAddr(sockName, addr, addrLen))
        {
            sigError.emit("invalid local socket name");
            return;
        }

        m_sock = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (m_sock == JZ_LOCAL_INVALID_SOCKET)
        {
            sigError.emit(jzLocalErrorText("socket error"));
            return;
        }
        if (::connect(m_sock, (struct sockaddr*)&addr, addrLen) == JZ_LOCAL_SOCKET_ERROR)
        {
            sigError.emit(jzLocalErrorText("connect " + sockName));
            m_sock = JZ_LOCAL_INVALID_SOCKET;
            return;
        }
    }
    else
#  endif
    {
        int port = url.port();
        std::string host = url.host();
        m_sock = (int)::socket(AF_INET, SOCK_STREAM, 0);
        if (m_sock == JZ_LOCAL_INVALID_SOCKET)
        {
            sigError.emit(jzLocalErrorText("socket error"));
            return;
        }
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
        {
            m_sock = JZ_LOCAL_INVALID_SOCKET;
            sigError.emit("invalid host: " + host);
            return;
        }
        if (::connect(m_sock, (struct sockaddr*)&addr, sizeof(addr))
            == JZ_LOCAL_SOCKET_ERROR)
        {
            sigError.emit(jzLocalErrorText("connect " + host + ":" + std::to_string(port)));
            m_sock = JZ_LOCAL_INVALID_SOCKET;
            return;
        }
    }

    // 设为非阻塞, 由 JZLocalSocketThread 统一 select 读取
#  if (JZ_OS == JZ_OS_LINUX)
    int flags = ::fcntl(m_sock, F_GETFL, 0);
    ::fcntl(m_sock, F_SETFL, flags | O_NONBLOCK);
#  else
    u_long mode = 1;
    ::ioctlsocket(m_sock, FIONBIO, &mode);
#  endif
    m_connected = true;
    JZLocalSocketThread::instance()->addObject(this);
    sigConnected.emit();
#else
    // 嵌入式: 通过全局变量访问同进程内的服务端
    JZLocalSocketServer* server = JZLocalSocketServer::findServer(m_name);
    if (!server)
    {
        sigError.emit("server not found");
        return;
    }
    m_sock = 0;   // 占位: 表示已连接(无真实 socket 句柄)
    m_connected = true;
    server->attachClient(this);
    JZLocalSocketThread::instance()->addObject(this);
    sigConnected.emit();
#endif
}

void JZLocalSocketClient::disconnectFromHost()
{
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
    if (m_sock != JZ_LOCAL_INVALID_SOCKET)
    {
        JZLocalSocketThread::instance()->closeFd(m_sock);
        m_sock = JZ_LOCAL_INVALID_SOCKET;
    }
#else
    if (m_connected)
    {
        JZLocalSocketServer* server = JZLocalSocketServer::findServer(m_name);
        if (server)
            server->detachClient(this);
    }
    m_sock = -1;
#endif
    if (m_connected)
    {
        m_connected = false;
        sigDisconnected.emit();
    }
}

bool JZLocalSocketClient::isConnected() const
{
    return m_connected;
}

bool JZLocalSocketClient::waitForConnected(int ms)
{
    int waited = 0;
    while (waited < ms)
    {
        if (isConnected())
            return true;
        JZApplication::instance()->processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        waited += 10;
    }
    return isConnected();
}

bool JZLocalSocketClient::waitForReadyRead(int ms)
{
    int waited = 0;
    while (waited < ms)
    {
        if (m_buffer.size() > 0)
            return true;
        else if (!m_connected)
            return false;
        JZApplication::instance()->processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        waited += 10;
    }
    return m_buffer.size() > 0;
}

int JZLocalSocketClient::read(char* buffer, int len)
{
    if (len <= 0)
        return 0;
    int available = (int)m_buffer.size();
    int read_size = (len < available) ? len : available;
    if (read_size > 0)
    {
        memcpy(buffer, m_buffer.data(), read_size);
        m_buffer = m_buffer.mid(read_size);
    }
    return read_size;
}

JZByteArray JZLocalSocketClient::readAll()
{
    JZByteArray buffer;
    buffer.swap(m_buffer);
    return buffer;
}

void JZLocalSocketClient::write(const JZByteArray& buffer)
{
    // 写请求统一投递到 JZLocalSocketThread, 由其 run 循环执行真正的发送
    JZLocalSocketThread::instance()->postWrite(this, buffer);
}

void JZLocalSocketClient::write(const char* buffer, int len)
{
    if (len <= 0)
        return;
    // 写请求统一投递到 JZLocalSocketThread, 由其 run 循环执行真正的发送
    JZLocalSocketThread::instance()->postWrite(this, JZByteArray(buffer, len));
}

void JZLocalSocketClient::customEvent(JZEvent* event)
{
    if (event->type() == JZEvent_user + 1)
    {
        auto* e = static_cast<JZLocalSocketDataEvent*>(event);
        m_buffer.append(e->m_data.data(), (int)e->m_data.size());
        sigReadyRead.emit();
    }
    else if (event->type() == JZEvent_user + 2)
    {
        auto* e = static_cast<JZLocalSocketNotifyEvent*>(event);
        if (e->m_connected)
        {
            sigConnected.emit();
        }
        else
        {
            // 对端关闭(fd 已由 JZLocalSocketThread 关掉): 连接态必须同步复位,
            // 否则 isConnected() 还报 true, 析构时还会去 close 一个可能被复用的 fd 号
            m_connected = false;
            m_sock = -1;
            sigDisconnected.emit();
        }
    }
    else
    {
        JZObject::customEvent(event);
    }
}
