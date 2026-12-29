#include "JZCoTcpSocket.h"
#include "JZElapsedTimer.h"

JZCoTcpSocket::JZCoTcpSocket(JZObject *parent)
    : JZObject(parent)
    , m_waitType(WaitNone)
{
    m_socket = new JZTcpSocket(this);
    connectSignals();
}

JZCoTcpSocket::~JZCoTcpSocket()
{
    disconnectFromHost();
}

void JZCoTcpSocket::connectSignals()
{
    connect(&m_socket->sigConnected, this, &JZCoTcpSocket::onConnected);
    connect(&m_socket->sigDisconnected, this, &JZCoTcpSocket::onDisconnected);
    connect(&m_socket->sigReadyRead, this, &JZCoTcpSocket::onReadyRead);
}

void JZCoTcpSocket::yield(WaitType type, int timeout)
{
    m_waitType = type;
    m_coCtrl.wait(timeout);
    m_waitType = WaitNone;
}

bool JZCoTcpSocket::connectToHost(std::string ip, int port, int timeout)
{
    if (isConnected())
        return true;

    m_socket->connectToHost(ip, port);
    yield(WaitConnect, timeout);
    return isConnected();
}

void JZCoTcpSocket::disconnectFromHost()
{
    m_socket->disconnectFromHost();
}

SocketState JZCoTcpSocket::state() const
{
    return m_socket->state();
}

bool JZCoTcpSocket::isConnected() const
{
    return state() == SocketState::ConnectedState;
}

//=======================================================================
// 信号处理
//=======================================================================
void JZCoTcpSocket::onConnected()
{
    if (m_waitType == WaitConnect)
        m_coCtrl.wakeAll();
}

void JZCoTcpSocket::onDisconnected()
{
    if (m_waitType != WaitNone)
        m_coCtrl.wakeAll();
}

void JZCoTcpSocket::onReadyRead()
{
    JZByteArray data = m_socket->readAll();
    if (data.isEmpty())
        return;   // 重复的 readyRead 信号: 数据已被前一次消费, 不能空唤醒读协程
    m_recvBuffer.append(data);
    if (m_waitType == WaitRead)
        m_coCtrl.wakeAll();
}

bool JZCoTcpSocket::waitForReadyRead(int timeout)
{
    JZElapsedTimer t;
    if (timeout >= 0)
        t.start();

    // 谓词等待: 只有缓冲区非空才算就绪, 对空唤醒/重复信号/断线唤醒幂等
    while (m_recvBuffer.isEmpty())
    {
        if (!isConnected())
            return false;

        int remain = timeout;
        if (timeout >= 0)
        {
            remain = (int)((int64_t)timeout - t.elapsed());
            if (remain <= 0)
                return false;
        }

        yield(WaitRead, remain);
    }
    return true;
}

//=======================================================================
//  readAll → JZResult
//=======================================================================
JZResult<JZByteArray> JZCoTcpSocket::readAll(int ms)
{
    if (!m_recvBuffer.isEmpty()) {
        JZByteArray buf = m_recvBuffer;
        m_recvBuffer.clear();
        return JZResult<JZByteArray>::Ok(buf);
    }

    if (!waitForReadyRead(ms))
        return JZResult<JZByteArray>::Error(isConnected() ? "timeout" : "disconnected");

    JZByteArray buf = m_recvBuffer;
    m_recvBuffer.clear();
    return JZResult<JZByteArray>::Ok(buf);
}

//=======================================================================
//  read → JZResult
//=======================================================================
JZResult<JZByteArray> JZCoTcpSocket::read(int len, int ms)
{
    if (len <= 0)
        return JZResult<JZByteArray>::Error("invalid length");

    JZElapsedTimer t;
    if (ms >= 0)
        t.start();
    JZByteArray res;

    while (res.size() < len) {
        if (!m_recvBuffer.isEmpty()) {
            int need = len - res.size();
            int take = std::min(need, (int)m_recvBuffer.size());
            res.append(m_recvBuffer.data(), take);
            m_recvBuffer = m_recvBuffer.mid(take);
            continue;
        }

        int waitMs = ms;
        if (ms >= 0)
        {
            waitMs = (int)((int64_t)ms - t.elapsed());
            if (waitMs <= 0)
                return JZResult<JZByteArray>::Error("timeout");
        }

        if (!waitForReadyRead(waitMs))
            return JZResult<JZByteArray>::Error(isConnected() ? "timeout" : "disconnected");
    }

    return JZResult<JZByteArray>::Ok(res);
}

void JZCoTcpSocket::write(const JZByteArray &buffer)
{
    m_socket->write(buffer);
}

void JZCoTcpSocket::write(const char *buffer, int len)
{
    m_socket->write(buffer, len);
}