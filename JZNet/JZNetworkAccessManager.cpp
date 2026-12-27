#include "mongoose.h"
#include "JZNetworkAccessManager.h"
#include "JZStd.h"
#include "JZTx.h"
#include "JZDebug.h"
#include "JZStd.h"
#include "JZByteArray.h"
#ifdef HAS_JZCompress
#include "JZCompress.h"
#endif

#include <cctype>
#include <cstdio>
#include <ctime>

//from mongoose
static bool is_hex_digit(int c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
        (c >= 'A' && c <= 'F');
}

static int skip_chunk(const char* buf, int len, int* pl, int* dl) {
    int i = 0, n = 0;
    if (len < 3) return 0;
    while (i < len && is_hex_digit(buf[i])) i++;
    if (i == 0) return -1;                     // Error, no length specified
    if (i > (int)sizeof(int) * 2) return -1;  // Chunk length is too big
    if (len < i + 1 || buf[i] != '\r' || buf[i + 1] != '\n') return -1;  // Error
    if (mg_str_to_num(mg_str_n(buf, (size_t)i), 16, &n, sizeof(int)) == false)
        return -1;                    // Decode chunk length, overflow
    if (n < 0) return -1;           // Error. TODO(): some checks now redundant
    if (n > len - i - 4) return 0;  // Chunk not yet fully buffered
    if (buf[i + n + 2] != '\r' || buf[i + n + 3] != '\n') return -1;  // Error
    *pl = i + 2, * dl = n;
    return i + 2 + n + 2;
}

// 在缓冲中查找头结束符 \r\n\r\n，返回其后的偏移（即 body 起点）；未找到返回 0
static size_t jzFindHeaderEnd(const char *buf, int len)
{
    for (int i = 0; i + 3 < len; i++)
    {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n')
            return (size_t)(i + 4);
    }
    return 0;
}

// 安全解析十进制整数（Content-Length 等）
static long long jzParseInt(const std::string &s)
{
    try { return std::stoll(s); } catch (...) { return 0; }
}

// 从响应首行提取状态码文本（如 "OK"），mg_http_message 未单独保存该字段
static std::string jzHttpStatusText(const struct mg_http_message& hm)
{
    std::string head(hm.head.buf, hm.head.len);
    size_t eol = head.find("\r\n");
    std::string line = (eol == std::string::npos) ? head : head.substr(0, eol);
    size_t sp = line.find(' ');
    if (sp == std::string::npos) return "";
    size_t sp2 = line.find(' ', sp + 1);
    return (sp2 == std::string::npos) ? "" : line.substr(sp2 + 1);
}

// 解析响应头到 reply（m_head / m_headers / Location）
#ifdef HAS_JZCompress
// 按 Content-Encoding 解压 body（原地替换）。
// 返回 false 表示遇到无法解码的 Content-Encoding（br/zstd/compress 等）：调用方应报错终止，
// 不能把压缩字节当明文投递；其余情况（无编码 / identity / 已成功解压）返回 true。
bool JZNetworkConnect::jzApplyContentEncoding(JZNetworkReply *reply, JZByteArray& body)
{
    auto it = reply->m_headers.find("content-encoding");
    if (it == reply->m_headers.end())
        return true;
    std::string ce = str_toLower(str_trimmed(it->second));
    JZCompressAlgorithm algo = JZCompressAlgorithm::GZip;
    if (ce == "gzip" || ce == "x-gzip")
        algo = JZCompressAlgorithm::GZip;
    else if (ce == "deflate")
        algo = JZCompressAlgorithm::Zlib;   // HTTP deflate 实为 zlib 封装(rfc1950)
    else if (ce == "identity")
        return true;                        // identity = 无编码
    else
        return false;                       // br/zstd/compress 等不支持，调用方报错
    auto r = jzDecompressBlock(body, algo);
    if (r.isOk())
        body = r.value();
    return true;
}
#endif

//JZNetworkConnect
JZNetworkConnect::JZNetworkConnect(JZNetworkAccessManager *manager)
    :JZNetObject(manager), sigDisconnected(this)
{  
    m_conn = INVALID_NET_HANDLE;
    m_reply = nullptr;
    m_recvTime = 0;
    m_timeId = INVALID_TIMER_ID;
    m_chunkMode = false;
    m_compressed = false;
    m_closing = false;
    m_keepAlive = KeepAliveAuto;
    m_respClose = false;
    m_manager = manager;
}

JZNetworkConnect::~JZNetworkConnect()
{
    close();
}

std::string JZNetworkConnect::url()
{
    return m_url;
}


// 解析请求 Connection 头(大小写不敏感), 得到连接复用意图:
//   Connection: close  -> KeepAliveOff  (强制关闭不复用)
//   无 / keep-alive / 其它 -> KeepAliveAuto (跟随服务器: 由响应 Connection 头决定)
void JZNetworkConnect::updateRequestKeepAlive(const JZNetworkRequest &request)
{
    for (const auto &h : request.rawHeaders())
    {
        if (str_toLower(h.first) == "connection")
        {
            std::string v = str_toLower(str_trimmed(h.second));
            if (v == "close")
            {
                m_keepAlive = KeepAliveOff;
                return;
            }
            break;   // keep-alive 或未知值: 视为 Auto, 跟随服务器响应
        }
    }
    m_keepAlive = KeepAliveAuto;
}

// 构造发给 HTTP 代理的 CONNECT 请求：明文建立到真实目标的 TCP 隧道（代理只搬字节，不解密）
std::string JZProxyTunnel::buildConnectRequest() const
{
    std::string hostport = targetHost + ":" + std::to_string(targetPort);
    std::string req = "CONNECT " + hostport + " HTTP/1.1\r\n";
    req += "Host: " + hostport + "\r\n";
    if (!httpAuth.empty())
        req += "Proxy-Authorization: " + httpAuth + "\r\n";
    req += "\r\n";
    return req;
}

// SOCKS5 greeting (RFC1928 §3): 05 <NMETHODS> <METHODS...>
// 无用户名时只提议 0x00(无认证)，否则提议 0x02(用户名/密码, RFC1929)
std::string JZProxyTunnel::buildSocks5Greeting() const
{
    std::string req;
    if (user.empty())
    {
        req.push_back((char)0x05);
        req.push_back((char)0x01);
        req.push_back((char)0x00);
    }
    else
    {
        req.push_back((char)0x05);
        req.push_back((char)0x02);
        req.push_back((char)0x00);
        req.push_back((char)0x02);
    }
    return req;
}

// RFC1929 用户名/密码子协商: 01 <ULEN> <UNAME> <PLEN> <PASSWD>
std::string JZProxyTunnel::buildSocks5Auth() const
{
    std::string req;
    req.push_back((char)0x01);
    req.push_back((char)(user.size() & 0xFF));
    req += user;
    req.push_back((char)(password.size() & 0xFF));
    req += password;
    return req;
}

// 从 IPv4 字面量解析出 4 字节；不是字面量返回 false
static bool jzParseIpv4(const std::string &host, unsigned char out[4])
{
    unsigned int a = 0, b = 0, c = 0, d = 0;
    if (std::sscanf(host.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4)
        return false;
    if (a > 255 || b > 255 || c > 255 || d > 255)
        return false;
    // 拒绝 "1.2.3.4garbage" 之类的尾随字符
    if (host.find_first_not_of("0123456789.") != std::string::npos)
        return false;
    out[0] = (unsigned char)a; out[1] = (unsigned char)b;
    out[2] = (unsigned char)c; out[3] = (unsigned char)d;
    return true;
}

// SOCKS5 CONNECT 请求 (RFC1928 §4): 05 01 00 <ATYP> <DST.ADDR> <DST.PORT(2字节大端)>
//  - socks5h(remoteDns=true) 或目标是域名：ATYP=3，把域名交给代理端解析
//  - socks5(remoteDns=false) 且目标是 IPv4 字面量：ATYP=1，本地解析
std::string JZProxyTunnel::buildSocks5Connect() const
{
    std::string req;
    req.push_back((char)0x05);
    req.push_back((char)0x01);   // CONNECT
    req.push_back((char)0x00);   // RSV

    unsigned char ip4[4];
    if (!remoteDns && jzParseIpv4(targetHost, ip4))
    {
        req.push_back((char)0x01);
        req.append((const char*)ip4, 4);
    }
    else
    {
        req.push_back((char)0x03);
        req.push_back((char)(targetHost.size() & 0xFF));
        req += targetHost;
    }
    req.push_back((char)((targetPort >> 8) & 0xFF));
    req.push_back((char)(targetPort & 0xFF));
    return req;
}

void JZNetworkConnect::open(const std::string& url)
{
    JZSocketInfo info;
    if (m_proxy.type != JZProxyTunnel::None)
    {
        // 两种隧道代理都只做裸 TCP 连代理，TLS 握手在隧道建好后由上层按需 postReqEvent 触发
        JZUrl url_info(url);
        info.type = JZSocketInfo::HttpClientHttpsProxy;
        info.url = url_info.host() + ":" + std::to_string(url_info.port());
    }
    else
    {
        info.type = JZSocketInfo::HttpClient;
        info.url = url;
    }

    m_url = url;
    openConn(info);
    m_timeId = startTimer(200);
    m_recvTime = JZPlatform::getTickCountMs();
}

void JZNetworkConnect::reopen()
{
    resetConnection();
    
    if(m_timeId != INVALID_TIMER_ID)
        m_timeId = startTimer(200);

    m_recvTime = JZPlatform::getTickCountMs();
    writeConn(WriteBin, m_reply->m_send.data(), m_reply->m_send.size());
}

void JZNetworkConnect::resetConnection()
{
    // keep-alive：清空上一次请求/响应遗留的状态，使连接可复用
    m_chunkMode = false;
    m_compressed = false;
    m_chunkBuffer.clear();
    m_buffer.clear();
    m_responseActive = false;
    m_closing = false;
    m_keepAlive = KeepAliveAuto;   // 断开/复用前重置为默认(由响应决定), 下一次 open 会按请求意图覆盖
    m_respClose = false;           // 断开/复用前重置, 下一次响应头解析会覆盖
    // 断开/复用前重置下行限速, 避免限速残留到连接复用
    setReadLimit(0);
}

void JZNetworkConnect::closeConnection()
{
    m_closing = true;
    if (m_conn != INVALID_NET_HANDLE)
    {
        closeConn(false);
        m_conn = INVALID_NET_HANDLE;
        sigDisconnected.emit();
    }
}

void JZNetworkConnect::close()
{
    if (m_reply)
        emitFinish(JZNetworkReply::ConnectError);
    
    closeConnection();
}

// 综合请求意图与响应头, 判定响应结束后是否应关闭连接(不入库复用):
//   - 请求显式 Connection: close(KeepAliveOff) -> 强制关闭不复用
//   - 其它(KeepAliveAuto, 含请求显式 keep-alive) -> 跟随服务器: 由响应 Connection 头决定(m_respClose)
bool JZNetworkConnect::shouldCloseConnection() const
{
    if (m_keepAlive == KeepAliveOff)
        return true;
    return m_respClose;
}

JZByteArray JZNetworkConnect::getHttpBody(const JZByteArray& data)
{
    JZTX_FUNC_TRACE
    // HTTP 头和 Body 的分隔符：\r\n\r\n
    const char separator[] = "\r\n\r\n";
    const size_t sep_len = sizeof(separator) - 1;  // 固定 4 字节

    // 查找分隔符位置
    auto sep_pos = std::search(data.begin(), data.end(), separator, separator + sep_len);

    // 没找到分隔符 → 返回空
    if (sep_pos == data.end())
    {
        return JZByteArray();
    }

    // 分隔符之后的所有内容 = Body
    sep_pos += sep_len;
    size_t body_len = data.end() - sep_pos;
    return JZByteArray(sep_pos, body_len);
}

void JZNetworkConnect::emitFinish(JZNetworkReply::NetworkError error)
{
    // 响应结束（成功/失败/中止）统一在此释放流式解压器，避免各路径重复清理
#ifdef HAS_JZCompress
    if (m_decompress) { delete m_decompress; m_decompress = nullptr; }
#endif

    if (shouldCloseConnection())
        m_closing = true;

    if (m_reply)
    {
        m_recvTime = JZPlatform::getTickCountMs();
        m_reply->m_conn = nullptr;
        auto reply = m_reply;
        m_reply = nullptr;
        reply->emitFinish(error);
    }

    if (m_timeId != INVALID_TIMER_ID)
    {
        killTimer(m_timeId);
        m_timeId = INVALID_TIMER_ID;
    }

    if (shouldCloseConnection())
    {
        closeConnection();   // 请求/响应要求关闭连接(如 Connection: close), 主动关闭, 不入池复用
        return;
    }

    resetConnection();

    m_timeId = startTimer((int)m_manager->m_connectionIdleTimeoutMs);
    m_recvTime = JZPlatform::getTickCountMs();
}

void JZNetworkConnect::timerEvent(JZTimerEvent* event)
{
    if (!m_reply)
    {
        // keep-alive 空闲连接：超过空闲超时则回收
        if (JZPlatform::getTickCountMs() - m_recvTime >= m_manager->m_connectionIdleTimeoutMs)
            close();
        return;
    }

    if (m_reply->m_timeOut != -1 && JZPlatform::getTickCountMs() - m_recvTime > m_reply->m_timeOut)
    {
        emitFinish(JZNetworkReply::TimeOutError);
    }
}

void JZNetworkConnect::appendChunk(const JZByteArray& data)
{
    m_chunkBuffer.append(data);

    const char* s = m_chunkBuffer.data();
    int buf_len = m_chunkBuffer.size();

    // chunked + Content-Encoding：用 JZDecompressStream 逐块增量解压。
    // 每收到一块就把去帧后的压缩字节喂入 write()，立即产出明文追加到 m_reply->m_body，
    // 不再等全部 chunk 收齐再一次性解压（原 jzApplyContentEncoding 收尾逻辑）。
    bool compressed = m_compressed;
    const bool httpError = (m_reply->m_statusCode < 200 || m_reply->m_statusCode >= 300);

    int ofs = 0;
    int cl = 0;
    do
    {
        int o = 0, pl, dl;
        bool body_grew = false;

        // 逐块取出纯数据
        // 注：skip_chunk 以 s+o 为基准，pl 为块头长度，故数据起点为 s+o+pl；
        //     ofs 在内循环期间恒为 0（循环后才更新），无需叠加。
        while ((cl = skip_chunk(s + o, buf_len - o, &pl, &dl)) > 0 && dl)
        {
            const char* data_ptr = s + o + pl;
#ifdef HAS_JZCompress
            if (compressed)
            {
                // 惰性创建流式解压器（算法在解析响应头时确定）
                if (!m_decompress)
                    m_decompress = new JZDecompressStream(m_compressAlgo);
                JZByteArray plain = m_decompress->write(JZByteArray(data_ptr, dl));
                if (!plain.isEmpty())
                {
                    m_reply->m_body.append(plain);
                    body_grew = true;
                }
            }
            else
#endif
            {
                m_reply->m_body.append(data_ptr, dl);
                body_grew = true;
            }
            o += cl;
        }
        ofs += o;
        if (body_grew && !httpError)
            m_reply->sigReadyRead.emit();

        if (cl == 0)
            break;                       // 数据尚未完整，等待更多数据
        if (cl < 0)
        {
            m_chunkBuffer.remove(0, ofs);
            emitFinish(JZNetworkReply::ConnectError);
            closeConn(true);
            return;
        }

        // 命中 0 长度结束块：裁剪已消费字节，结束响应
        ofs += cl;
        m_chunkBuffer.remove(0, ofs);

#ifdef HAS_JZCompress
        if (compressed)
        {
            // 收尾：触发 gzip/zlib 帧尾 CRC/Adler 校验并取出尾部明文
            JZByteArray plain;
            if (m_decompress)
                plain = m_decompress->finish();   // 收尾取尾部明文 + 帧尾校验；释放交给 emitFinish
            if (!plain.isEmpty())
                m_reply->m_body.append(plain);
            if (!httpError)
                m_reply->sigReadyRead.emit();
        }
#endif
        emitFinish(httpError ? JZNetworkReply::HttpError : JZNetworkReply::NoError);
        return;
    } while (0);

    m_chunkBuffer.remove(0, ofs);
}

// 解析 buffer 中已追加的 SOCKS5 握手响应，按阶段推进状态机（消费字节从 buffer 移除）。
// 由 JZNetworkConnect 按返回的 Action 执行实际网络 I/O。
JZProxyTunnel::Action JZProxyTunnel::stepSocks5(JZByteArray &buffer, std::string &outData)
{
    const char* p = buffer.data();
    int len = buffer.size();

    if (phase == PhaseSocks5GreetingSent)
    {
        if (len < 2) return ActionWait;
        unsigned char ver = (unsigned char)p[0];
        unsigned char method = (unsigned char)p[1];
        if (ver != 0x05 || method == 0xFF)
            return ActionFail;
        buffer.remove(0, 2);
        if (method == 0x02)
        {
            outData = buildSocks5Auth();
            phase = PhaseSocks5AuthSent;
            return ActionWrite;
        }
        if (method == 0x00)
        {
            outData = buildSocks5Connect();
            phase = PhaseSocks5RequestSent;
            return ActionWrite;
        }
        return ActionFail;
    }

    if (phase == PhaseSocks5AuthSent)
    {
        if (len < 2) return ActionWait;
        unsigned char ver = (unsigned char)p[0];
        unsigned char status = (unsigned char)p[1];
        if (ver != 0x01 || status != 0x00)
            return ActionFail;
        buffer.remove(0, 2);
        outData = buildSocks5Connect();
        phase = PhaseSocks5RequestSent;
        return ActionWrite;
    }

    if (phase == PhaseSocks5RequestSent)
    {
        // Reply (RFC1928 §6): VER REP RSV ATYP BND.ADDR BND.PORT(2字节大端)
        if (len < 4) return ActionWait;
        unsigned char ver = (unsigned char)p[0];
        unsigned char rep = (unsigned char)p[1];
        unsigned char atyp = (unsigned char)p[3];
        int addrLen = 0;
        if (atyp == 0x01) addrLen = 4 + 2;
        else if (atyp == 0x04) addrLen = 16 + 2;
        else if (atyp == 0x03)
        {
            if (len < 5) return ActionWait;
            addrLen = 1 + (unsigned char)p[4] + 2;
        }
        else
            return ActionFail;
        int total = 4 + addrLen;
        if (len < total) return ActionWait;
        buffer.remove(0, total);
        if (ver != 0x05 || rep != 0x00)
            return ActionFail;
        phase = PhaseTunnelUp;
        return targetIsHttps ? ActionTlsInit : ActionSendRequest;
    }
    return ActionFail;
}

void JZNetworkConnect::onNetEvent(JZNetResEvent* event)
{
    JZTX_FUNC_TRACE

    int ev = event->event;
    if (ev == JZ_NET_EV_CLOSE)
    {
        m_closing = true;
        if (m_conn != INVALID_NET_HANDLE)
        {
            m_conn = INVALID_NET_HANDLE;
            if (m_reply)
            {
                if (m_chunkMode)
                {
                    // chunked 未收到结束块(0\r\n\r\n)连接就断了：响应被截断。
                    // 不能把不完整的 body 当正常完成，也不能静默挂死直到超时，按错误收尾。
                    emitFinish(JZNetworkReply::ConnectError);
                }
                else if (m_responseActive)
                {
                    // 无 Content-Length 且非 chunk 的分段响应：依赖连接关闭收尾
                    //（HTTP/1.0 / Connection: close 风格，如 llama.cpp 的流式应答）。
                    size_t headerEnd = jzFindHeaderEnd(m_buffer.data(), (int)m_buffer.size());
                    if (headerEnd > 0)
                    {
                        JZByteArray body = m_buffer.mid((int)headerEnd);
#ifdef HAS_JZCompress
                        if (m_compressed && !jzApplyContentEncoding(m_reply, body))   // 仅在有压缩编码时才解压
                        {
                            emitFinish(JZNetworkReply::ContentEncodingError);
                        }
                        else
#endif
                        {
                            if (body.isEmpty())
                            {
                                // 头收全但 body 一个字节都没收到就关了：连接异常中断，
                                // 不当成成功收尾（否则上游会把“半路断开”误判为正常完成）。
                                emitFinish(JZNetworkReply::ConnectError);
                            }
                            else
                            {
                                m_reply->m_body = body;
                                m_reply->sigReadyRead.emit();
                                emitFinish(JZNetworkReply::NoError);
                            }
                        }
                    }
                    else
                    {
                        // 连响应头都没收全就断了：连接异常中断
                        emitFinish(JZNetworkReply::ConnectError);
                    }
                }
                else
                {
                    // 其余（Content-Length 等定长场景）：在未收齐时连接提前关闭，属异常中断，按错误收尾
                    // （正常收齐时 emitFinish 已调用、m_reply 已置空，不会走到这里）。
                    emitFinish(JZNetworkReply::ConnectError);
                }
            }
            sigDisconnected.emit();
        }
        return;
    }
    if (!m_reply)
        return;

    if (ev == JZ_NET_EV_HTTP_MSG)
    {
        // 不再使用：HTTP 响应解析已统一到 JZ_NET_EV_READ 中自行完成（复用 mg 解析 + 自行解压）。
        // 注：HttpClient 为 mg_connect 原始连接，mg 不会发出 MG_EV_HTTP_MSG / MG_EV_HTTP_HDRS。
        return;
    }
    else if (ev == JZ_NET_EV_CONNECT)
    {
        if (m_proxy.type == JZProxyTunnel::Socks5)
        {
            // 连上 SOCKS5 代理后，先发版本/方法协商，暂不发真实请求
            std::string greeting = m_proxy.buildSocks5Greeting();
            writeConn(WriteBin, greeting.data(), (int)greeting.size());
            m_proxy.phase = JZProxyTunnel::PhaseSocks5GreetingSent;
        }
        else if (m_proxy.type == JZProxyTunnel::HttpConnect)
        {
            // 连上代理后，先发送 CONNECT 建立隧道，暂不发真实 https 请求
            std::string connectReq = m_proxy.buildConnectRequest();
            writeConn(WriteBin, connectReq.data(), (int)connectReq.size());
        }
        else
        {
            writeConn(WriteBin, m_reply->m_send.data(), m_reply->m_send.size());
        }
    }
    else if (ev == JZ_NET_EV_TLS_HS)
    {
        // 隧道 TLS 握手完成：此时才在加密隧道上发送真正的 https 请求
        // http 代理 CONNECT 隧道与 SOCKS5 隧道的 https 目标都走这条
        if (m_proxy.type != JZProxyTunnel::None)
        {
            m_proxy.phase = JZProxyTunnel::PhaseTunnelUp;
            writeConn(WriteBin, m_reply->m_send.data(), m_reply->m_send.size());
        }
    }
    else if (ev == JZ_NET_EV_ERROR)
    {
        emitFinish(JZNetworkReply::ConnectError);
    }
    else if (ev == JZ_NET_EV_READ)
    {
        m_recvTime = JZPlatform::getTickCountMs();
        if (m_proxy.type == JZProxyTunnel::Socks5 && m_proxy.phase != JZProxyTunnel::PhaseTunnelUp)
        {
            // SOCKS5 握手阶段：数据进 m_buffer，按返回 Action 推进
            m_buffer.append(event->binData);
            std::string out;
            JZProxyTunnel::Action act = m_proxy.stepSocks5(m_buffer, out);
            if (act == JZProxyTunnel::ActionFail)
            {
                emitFinish(JZNetworkReply::ConnectError);
                closeConn(true);
                return;
            }
            if (act == JZProxyTunnel::ActionWrite)
            {
                writeConn(WriteBin, out.data(), (int)out.size());
                return;   // 等下一阶段响应
            }
            // 隧道就绪
            if (act == JZProxyTunnel::ActionTlsInit)
            {
                JZNetReqEvent* tls_event = new JZNetReqEvent();
                tls_event->netCmd = JZNetReqEvent::Net_HttpClientProxyTlsInit;
                tls_event->tlsHost = m_proxy.targetHost;
                tls_event->conn = m_conn;
                postReqEvent(tls_event);
                return;
            }
            if (act == JZProxyTunnel::ActionSendRequest)
                writeConn(WriteBin, m_reply->m_send.data(), m_reply->m_send.size());
            // http 目标若同一包捎带了响应则 m_buffer 非空，继续往下解析；否则等下一次 READ
            if (m_buffer.isEmpty())
                return;
        }
        if (m_proxy.type == JZProxyTunnel::HttpConnect
            && m_proxy.phase == JZProxyTunnel::PhaseConnectSent)
        {
            m_buffer.append(event->binData);

            mg_http_message msg;
            int n = mg_http_parse(m_buffer.data(), m_buffer.size(), &msg);
            if (n < 0)
            {
                emitFinish(JZNetworkReply::ConnectError);
                closeConn(true);
            }
            else if(n > 0)
            {
                int httpCode = mg_http_status(&msg);
                if (httpCode == 200)
                {
                    m_buffer.remove(0, n);   // 丢弃代理 200 响应头，避免污染隧道内后续真实响应
                    JZNetReqEvent* tls_event = new JZNetReqEvent();
                    tls_event->netCmd = JZNetReqEvent::Net_HttpClientProxyTlsInit;
                    tls_event->tlsHost = m_proxy.targetHost;
                    tls_event->conn = m_conn;
                    postReqEvent(tls_event);
                }
                else
                {
                    emitFinish(JZNetworkReply::ConnectError);
                    closeConn(true);
                }
            }
        }
        else if (m_chunkMode && event->binData.size() > 0)
            appendChunk(event->binData);
        else
        {
            // 普通 HTTP 响应：累积到 m_buffer，用 mg 解析头，按 Content-Length / chunked 自行收齐 body，
            // 再按 Content-Encoding 解压。HTTP_MSG / HTTP_HDRS 事件不再使用（HttpClient 为 mg_connect 原始连接）。
            // 注：mg_http_parse 只识别到 \r\n\r\n 即返回（头长度），不会等 body，故需自行判断 body 完整性。
            m_buffer.append(event->binData);

            // 1) 等请求头完整（\r\n\r\n）
            size_t headerEnd = jzFindHeaderEnd(m_buffer.data(), (int)m_buffer.size());
            if (headerEnd == 0)
                return;                     // 头未完整，继续等

            // 2) 仅解析头部分（限定长度，body 可能尚未到齐）
            struct mg_http_message hm;
            if (mg_http_parse(m_buffer.data(), headerEnd, &hm) <= 0)
            {
                emitFinish(JZNetworkReply::ConnectError);
                closeConn(true);
                return;
            }

            int code = mg_http_status(&hm);
            // 通用：解析响应头（status / 头表 / Location），三种收尾方式（chunked / Content-Length / 关闭收尾）共用，只做一次
            m_reply->m_statusCode = code;
            m_reply->m_statusText = jzHttpStatusText(hm);

            // 参考 mongoose http_cb：
            // 1) HTTP/1.0 不使用 Transfer-Encoding: chunked，故仅 HTTP/1.1+ 才按 chunked 处理；
            // 2) 非 chunked 的 Transfer-Encoding（如 gzip/deflate 等传输编码）无法可靠解码，按错误终止
            //    —— 这是传输编码；Content-Encoding 的 gzip/deflate 压缩在下面按头解析后解压，两者不同。
            // 3) chunked 对 4xx/5xx 同样要解帧并解压：错误响应体里常带上游具体原因
            //    （如 422 的 {"error":{"message":...}}），不能因状态码非 2xx 就直接结束丢弃 body。
            bool isChunked = false;
            bool is_http_1_0 = (hm.proto.len == 8 &&
                                mg_strcasecmp(hm.proto, mg_str("HTTP/1.0")) == 0);
            struct mg_str *te = mg_http_get_header(&hm, "Transfer-Encoding");
            if (te != nullptr)
            {
                if (!is_http_1_0 && mg_strcasecmp(*te, mg_str("chunked")) == 0)
                {
                    isChunked = true;
                }
                else
                {
                    // 不支持的 Transfer-Encoding：客户端无法可靠解码，报错终止
                    emitFinish(JZNetworkReply::ContentEncodingError);
                    closeConn(true);
                    return;
                }
            }
            
            std::string location;
            // 解析响应头：status / 头表 / Location（三种收尾方式共用，只做一次）
            m_reply->m_head.assign(hm.head.buf, hm.head.len);
            m_reply->m_headers.clear();
            m_reply->m_setCookies.clear();
            for (int i = 0; i < MG_MAX_HTTP_HEADERS; i++)
            {
                struct mg_str *name = &hm.headers[i].name;
                if (name->len == 0) break;   // 头数组以空 name 结尾
                std::string key = str_toLower(std::string(name->buf, name->len));
                std::string val = str_trimmed(std::string(hm.headers[i].value.buf, hm.headers[i].value.len));
                m_reply->m_headers[key] = val;
                // 同名头在 map 里会被覆盖, 但 Set-Cookie 允许多条, 单独收集全量
                if (key == "set-cookie")
                    m_reply->m_setCookies.push_back(val);
            }

            // 自动存档 cookie(浏览器语义): 本响应的 Set-Cookie 之后同域同路径请求会自动带上
            if (m_manager && m_manager->cookieJarEnabled())
                m_manager->saveCookies(m_reply->m_request.url(), m_reply->m_setCookies);

            // 解析服务器响应 Connection 头: 得到响应侧是否要求关闭(m_respClose)。
            // 最终是否复用由 shouldCloseConnection() 综合请求意图(m_keepAlive)与响应头决定。
            // HTTP/1.1 默认持久, 仅 Connection: close 才关闭;
            // HTTP/1.0 默认关闭, 仅 Connection: keep-alive 才保持。
            std::string connHdr = m_reply->m_headers["connection"];
            if (is_http_1_0)
                m_respClose = (connHdr != "keep-alive");
            else
                m_respClose = (connHdr == "close");

            struct mg_str *loc = mg_http_get_header(&hm, "Location");
            if (loc) location.assign(loc->buf, loc->len);

#ifdef HAS_JZCompress
            // 通用 Content-Encoding 判定（只在解析头时做一次，chunked / 非 chunked 复用）：
            // gzip/x-gzip→GZip，deflate→Zlib(zlib 封装)；不支持（br/zstd/compress 等）且非 identity → 报错终止，
            // 不能把压缩字节当明文投递（identity 表示无编码，正常放行）
            m_compressed = false;
            m_compressAlgo = JZCompressAlgorithm::GZip;
            {
                auto ce_it = m_reply->m_headers.find("content-encoding");
                if (ce_it != m_reply->m_headers.end())
                {
                    std::string ce = str_toLower(str_trimmed(ce_it->second));
                    if (ce == "gzip" || ce == "x-gzip")
                    {
                        m_compressed = true;
                        m_compressAlgo = JZCompressAlgorithm::GZip;
                    }
                    else if (ce == "deflate")
                    {
                        // HTTP deflate 实为 zlib 封装(rfc1950)
                        m_compressed = true;
                        m_compressAlgo = JZCompressAlgorithm::Zlib;
                    }
                    else if (ce != "identity")
                    {
                        emitFinish(JZNetworkReply::ContentEncodingError);
                        closeConn(true);
                        return;
                    }
                }
            }
#endif

            if (isChunked)
            {
                // chunked：转入增量分块解析（appendChunk 自行 dechunk + 解压），避免整段缓冲在内存
                m_chunkMode = true;
                JZByteArray initBody = m_buffer.mid((int)headerEnd);
                m_buffer.clear();
                if (initBody.size() > 0)
                    appendChunk(initBody);
                return;
            }

            // 非 chunked：按 Content-Length 等待 body 完整
            struct mg_str *clh = mg_http_get_header(&hm, "Content-Length");
            long long bodyLen = 0;
            if (clh != nullptr)
                bodyLen = jzParseInt(std::string(clh->buf, clh->len));
            if (bodyLen < 0) bodyLen = 0;

            if (clh == nullptr)
            {
                // 无 Content-Length 且非 chunk：按响应状态决定收尾方式（参考 mongoose http_cb）
                if (code >= 100 && code < 200)
                {
                    // 1xx interim：消费头部后继续等待真实响应，不结束 reply
                    m_buffer.remove(0, (int)headerEnd);
                    return;
                }
                if (code == 204 || code == 304)
                {
                    // 204/304 不应带 body；keep-alive 下服务器不会关闭连接，
                    // 若等关闭会挂死，故直接以空 body 结束（对齐 http_cb 对 require_content_len 的处理）
                    m_reply->m_body.clear();
                    m_buffer.remove(0, (int)headerEnd);
                    emitFinish(JZNetworkReply::NoError);
                    return;
                }
                // 其余（HTTP/1.0 或依赖连接关闭收尾的响应）：连接关闭即结束，等 JZ_NET_EV_CLOSE
                m_responseActive = true;
                return;
            }

            if ((long long)m_buffer.size() < (long long)headerEnd + bodyLen)
                return;                     // body 未完整，继续等

            JZByteArray body(m_buffer.data() + headerEnd, (int)bodyLen);
#ifdef HAS_JZCompress
            if (m_compressed && !jzApplyContentEncoding(m_reply, body))   // 仅在有压缩编码时才解压
            {
                emitFinish(JZNetworkReply::ContentEncodingError);
                closeConn(true);
                return;
            }
#endif
            m_reply->m_body = body;

            m_buffer.remove(0, (int)(headerEnd + bodyLen));

            bool isRedirect = (code == 301 || code == 302 || code == 303 ||
                               code == 307 || code == 308);
            if (isRedirect && !location.empty())
            {
                if (m_manager->followRedirect(m_reply, location))
                    return;             // 已发起重定向请求，不结束 reply
            }

            if (code >= 200 && code < 300)
            {
                m_reply->sigReadyRead.emit();
                emitFinish(JZNetworkReply::NoError);
            }
            else
            {
                emitFinish(JZNetworkReply::HttpError);
            }
        }
    }
    else if (ev == JZ_NET_EV_WRITE)
    {
    }
}

//JZNetworkAccessManager
JZNetworkAccessManager::JZNetworkAccessManager(JZObject *parent)
    :JZObject(parent)
{
    m_maxConnectionsPerHost = 6;
    m_connectionIdleTimeoutMs = 30 * 1000;
}

JZNetworkAccessManager::~JZNetworkAccessManager()
{
    // 显式关闭所有池中连接，避免依赖子对象析构顺序
    // 先快照并清空原容器：close() 可能经 sigDisconnected → onDisconnected
    // 修改 m_netConnects，清空后其查找不会再命中，避免遍历中误改
    std::vector<JZNetworkConnect*> connects = m_netConnects;
    m_netConnects.clear();
    for (JZNetworkConnect* conn : connects)
        conn->close();
}

void JZNetworkAccessManager::setMaxConnectionsPerHost(int n)
{
    m_maxConnectionsPerHost = n;
}

int JZNetworkAccessManager::maxConnectionsPerHost() const
{
    return m_maxConnectionsPerHost;
}

void JZNetworkAccessManager::setConnectionIdleTimeout(int64_t ms)
{
    m_connectionIdleTimeoutMs = ms;
}

int64_t JZNetworkAccessManager::connectionIdleTimeout() const
{
    return m_connectionIdleTimeoutMs;
}

void JZNetworkAccessManager::setSsl(const JZSSLConfig &ssl)
{
    m_ssl = ssl;
}

void JZNetworkAccessManager::setProxy(const JZProxyConfig &proxy)
{
    m_proxyConfig = proxy;
}

const JZOptional<JZProxyConfig> &JZNetworkAccessManager::proxy() const
{
    return m_proxyConfig;
}

// 从代理 URL 解析: http[s]:// / socks5:// / socks5h://[user:pass@]host:port
JZProxyConfig JZProxyConfig::fromUrl(std::string url)
{
    JZProxyConfig cfg;
    std::string rest = url;
    size_t p = rest.find("://");
    if (p != std::string::npos)
    {
        std::string scheme = str_toLower(rest.substr(0, p));
        if (scheme == "socks5" || scheme == "socks5h")
        {
            cfg.type = JZProxyConfig::Socks5;
            cfg.remoteDns = (scheme == "socks5h");
        }
        rest = rest.substr(p + 3);
    }

    std::string auth, hostport;
    size_t at = rest.find('@');
    if (at != std::string::npos)
    {
        auth = rest.substr(0, at);
        hostport = rest.substr(at + 1);
    }
    else
    {
        hostport = rest;
    }

    size_t colon = hostport.rfind(':');
    if (colon != std::string::npos && colon + 1 < hostport.size())
    {
        cfg.host = hostport.substr(0, colon);
        try
        {
            cfg.port = std::stoi(hostport.substr(colon + 1));
        }
        catch (...)
        {
            cfg.host.clear();
            cfg.port = 0;
        }
    }

    if (!auth.empty())
    {
        size_t ac = auth.find(':');
        if (ac != std::string::npos)
        {
            cfg.user = auth.substr(0, ac);
            cfg.password = auth.substr(ac + 1);
        }
        else
        {
            cfg.user = auth;
        }
    }
    return cfg;
}

// 生成代理认证头值: "Basic <base64(user:password)>"，无用户名则返回空
static std::string makeProxyAuthHeader(const JZProxyConfig &p)
{
    if (p.user.empty())
        return std::string();
    JZByteArray cred = str_toUtf8(p.user + ":" + p.password);
    return "Basic " + str_fromUtf8(cred.toBase64());
}

// 是否经由 HTTP 代理转发：仅 Http 类型代理 + http 目标时生效（绝对 URI 转发）
static bool useHttpProxy(const JZOptional<JZProxyConfig> &p, const JZNetworkRequest &request)
{
    return p.isSome() && !p->host.empty() && p->type == JZProxyConfig::Http
        && request.url().scheme() == "http";
}

// 是否经由 HTTP 代理 CONNECT 隧道：仅 Http 类型代理 + https 目标时生效
static bool useHttpsProxy(const JZOptional<JZProxyConfig> &p, const JZNetworkRequest &request)
{
    return p.isSome() && !p->host.empty() && p->type == JZProxyConfig::Http
        && request.url().scheme() == "https";
}

// 是否经由 SOCKS5 隧道：Socks5 类型代理对 http / https 目标均生效
static bool useSocks5Proxy(const JZOptional<JZProxyConfig> &p)
{
    return p.isSome() && !p->host.empty() && p->type == JZProxyConfig::Socks5;
}

void JZNetworkAccessManager::onDisconnected()
{
    auto conn = jzobject_cast<JZNetworkConnect*>(sender());
    for (int i = 0; i < (int)m_netConnects.size(); i++)
    {
        if (m_netConnects[i] == conn)
        {
            m_netConnects[i]->deleteLater();
            vec_removeAt(m_netConnects, i);
            break;
        }
    }
}

JZNetworkConnect* JZNetworkAccessManager::findIdleConnection(const std::string &hostKey)
{
    for (size_t i = 0; i < m_netConnects.size(); i++)
    {
        auto conn = m_netConnects[i];
        if (conn->m_hostKey == hostKey && conn->m_reply == nullptr && !conn->m_closing)
            return conn;
    }
    return nullptr;
}

int JZNetworkAccessManager::connectionCount(const std::string &hostKey)
{
    int count = 0;
    for (size_t i = 0; i < m_netConnects.size(); i++)
    {
        if (m_netConnects[i]->m_hostKey == hostKey)
            count++;
    }
    return count;
}

// 超过每主机上限时，回收最久未使用的空闲连接（LRU）
void JZNetworkAccessManager::evictIdleConnection(const std::string &hostKey)
{
    JZNetworkConnect* oldest = nullptr;
    int64_t oldestTime = 0;
    for (size_t i = 0; i < m_netConnects.size(); i++)
    {
        auto conn = m_netConnects[i];
        if (conn->m_hostKey == hostKey && conn->m_reply == nullptr && !conn->m_closing)
        {
            if (!oldest || conn->m_recvTime < oldestTime)
            {
                oldest = conn;
                oldestTime = conn->m_recvTime;
            }
        }
    }
    if (oldest)
        oldest->close();
}

std::string JZNetworkAccessManager::hostKey(const JZNetworkRequest& request) const
{
    bool httpProxy  = useHttpProxy(m_proxyConfig, request);
    bool httpsProxy = useHttpsProxy(m_proxyConfig, request);
    bool socksProxy = useSocks5Proxy(m_proxyConfig);

    if (socksProxy)
    {
        // SOCKS5 CONNECT 隧道绑定到具体目标（http / https 皆然，不可跨目标复用），
        // key 含代理地址 + 真实目标，含 socks5/socks5h 以区分远端 DNS 模式。
        auto& url = request.url();
        return "proxy-" + std::string(m_proxyConfig->remoteDns ? "socks5h" : "socks5")
             + "://" + m_proxyConfig->host + ":" + std::to_string(m_proxyConfig->port)
             + "/" + url.host() + ":" + std::to_string(url.port());
    }
    if (httpsProxy)
    {
        // 物理连到代理，CONNECT 隧道绑定到具体 https 目标：key 含代理地址 + 目标主机，
        // 既区分不同代理，又避免把隧道复用到其它 https 目标（隧道不可跨目标复用）。
        auto& url = request.url();
        return "proxy-https://" + m_proxyConfig->host + ":" + std::to_string(m_proxyConfig->port)
             + "/" + url.host() + ":" + std::to_string(url.port());
    }
    if (httpProxy)
    {
        // 物理连到代理；请求行带绝对 URL，同一代理连接可服务任意 http 目标，
        // 故 key 仅含代理地址（与目标主机无关），从而最大化代理连接复用。
        return "proxy-http://" + m_proxyConfig->host + ":" + std::to_string(m_proxyConfig->port);
    }

    // 直连：物理端点即目标主机，按 scheme + host + port 生成 key。
    auto& url = request.url();
    std::string scheme = url.scheme();
    std::string key = scheme + "://" + url.host();
    if ((scheme == "https" && url.port() != 443) || (scheme == "http" && url.port() != 80))
        key += ":" + std::to_string(url.port());
    return key;
}

// ---- Cookie(客户端自动存取) ----
// cookie 的过期时间用**墙钟**(不能用单调 tick), 秒精度够用
static int64_t cookieNowMs()
{
    return (int64_t)std::time(nullptr) * 1000;
}

void JZNetworkAccessManager::setCookieJarEnabled(bool on)
{
    std::lock_guard<std::mutex> lock(m_cookieMutex);
    m_cookieJarEnabled = on;
}

bool JZNetworkAccessManager::cookieJarEnabled() const
{
    std::lock_guard<std::mutex> lock(m_cookieMutex);
    return m_cookieJarEnabled;
}

void JZNetworkAccessManager::clearCookies()
{
    std::lock_guard<std::mutex> lock(m_cookieMutex);
    m_cookieJar.clear();
}

int JZNetworkAccessManager::cookieCount() const
{
    std::lock_guard<std::mutex> lock(m_cookieMutex);
    return m_cookieJar.count();
}

std::vector<JZNetworkCookie> JZNetworkAccessManager::cookies() const
{
    std::lock_guard<std::mutex> lock(m_cookieMutex);
    return m_cookieJar.cookies();
}

void JZNetworkAccessManager::saveCookies(const JZUrl& url, const std::vector<std::string>& setCookieHeaders)
{
    if (setCookieHeaders.empty())
        return;

    std::lock_guard<std::mutex> lock(m_cookieMutex);
    if (!m_cookieJarEnabled)
        return;
    m_cookieJar.saveFromResponse(url, setCookieHeaders, cookieNowMs());
}

bool JZNetworkAccessManager::applyCookies(JZNetworkRequest& request)
{
    // 业务自己设了 Cookie 头(如要模拟别的会话) -> 以业务的为准, 不注入
    for (auto& h : request.rawHeaders())
    {
        if (str_toLower(h.first) == "cookie")
            return false;
    }

    std::string header;
    {
        std::lock_guard<std::mutex> lock(m_cookieMutex);
        if (!m_cookieJarEnabled)
            return false;
        header = m_cookieJar.headerFor(request.url(), cookieNowMs());
    }
    if (header.empty())
        return false;

    request.setRawHeader("Cookie", header);
    return true;
}

void JZNetworkAccessManager::open(JZNetworkReply *reply, const JZNetworkRequest &request)
{
    std::string hostKey = this->hostKey(request);

    // 代理：http 代理的 http 目标用绝对 URI 转发、https 目标经 CONNECT 隧道；
    // SOCKS5 代理无论 http/https 目标都先经 SOCKS5 CONNECT 建隧道。
    // 三者都连接到代理地址，真实响应经隧道/转发返回。
    bool httpsProxy = useHttpsProxy(m_proxyConfig, request);
    bool socksProxy = useSocks5Proxy(m_proxyConfig);
    std::string connectUrl = request.url().url();
    if (useHttpProxy(m_proxyConfig, request) || httpsProxy || socksProxy)
        connectUrl = "http://" + m_proxyConfig->host + ":" + std::to_string(m_proxyConfig->port);

    // 1) 复用空闲连接：hostKey 已区分直连 / 代理转发 / https 代理隧道，
    //    故复用到的连接其物理模式（含 http、https）必然与本次请求一致。
    JZNetworkConnect* conn = findIdleConnection(hostKey);
    if (conn)
    {
        conn->m_reply = reply;
        reply->m_conn = conn;
        conn->reopen();
        conn->updateRequestKeepAlive(request);   // 复用连接也按本次请求意图覆盖(reopen 会重置为默认)
        return;
    }

    // 2) 超过每主机连接上限时，先回收一个空闲连接再新建
    if (connectionCount(hostKey) >= m_maxConnectionsPerHost)
        evictIdleConnection(hostKey);

    // 3) 新建连接
    conn = new JZNetworkConnect(this);
    conn->setSslConfig(m_ssl);
    conn->m_reply = reply;
    reply->m_conn = conn;
    conn->m_hostKey = hostKey;
    conn->updateRequestKeepAlive(request);   // 按本次请求意图设置连接复用策略
    JZProxyTunnel &proxy = conn->m_proxy;
    proxy.targetHost = request.url().host();
    proxy.targetPort = request.url().port();
    proxy.targetIsHttps = (request.url().scheme() == "https");
    if (socksProxy)
    {
        proxy.type = JZProxyTunnel::Socks5;
        proxy.remoteDns = m_proxyConfig->remoteDns;
        proxy.user = m_proxyConfig->user;
        proxy.password = m_proxyConfig->password;
    }
    else if (httpsProxy)
    {
        // https 经 http 代理 CONNECT 隧道，记录代理认证（用于 CONNECT）
        proxy.type = JZProxyTunnel::HttpConnect;
        proxy.phase = JZProxyTunnel::PhaseConnectSent;
        proxy.httpAuth = makeProxyAuthHeader(m_proxyConfig.value());
    }
    conn->open(connectUrl);
    connect(&conn->sigDisconnected, this, &JZNetworkAccessManager::onDisconnected);
    m_netConnects.push_back(conn);
}

JZNetworkReply *JZNetworkAccessManager::get(const JZNetworkRequest &request)
{
    bool proxy = useHttpProxy(m_proxyConfig, request);
    JZNetworkRequest req = request;
    if (proxy)
    {
        // http 代理：认证头放内层请求（代理据此转发），请求行用绝对 URI
        std::string auth = makeProxyAuthHeader(m_proxyConfig.value());
        if (!auth.empty())
            req.setRawHeader("Proxy-Authorization", auth);
    }
    // https 代理：认证头放 CONNECT 请求上（见 buildConnectRequest），内层请求保持加密

    // 默认声明可接受压缩响应：内容协商由服务器决定，客户端仅按 Content-Encoding 自动解压；
    // 不主动压缩请求体（只加 Accept-Encoding 头，不改动 body）。用户已显式设置则保留其取值。
    // 仅在编译期启用压缩（HAS_JZCompress）时才声明，否则客户端无法解压，不应撒谎声称支持。
#ifdef HAS_JZCompress
    if (req.rawHeaders().find("Accept-Encoding") == req.rawHeaders().end())
        req.setHeader(JZNetworkRequest::AcceptEncodingHeader, "gzip, deflate");
#endif

    JZNetworkReply* reply = new JZNetworkReply(this);
    reply->m_request = req;
    reply->m_method = JZNetworkRequest::Get;

    // 自动补 Cookie 头(业务自己设了 Cookie 则以业务的为准)
    reply->m_cookieAutoInjected = applyCookies(reply->m_request);
    reply->m_send = str_toUtf8(reply->m_request.buildHttpHeader(JZNetworkRequest::Get, proxy));
    open(reply, reply->m_request);
    return reply;
}

JZNetworkReply *JZNetworkAccessManager::post(const JZNetworkRequest &request, const JZByteArray &body)
{
    JZTX_FUNC_TRACE

    bool proxy = useHttpProxy(m_proxyConfig, request);
    JZNetworkRequest mutableRequest = request;
    int actualBodyLen = body.size();
    mutableRequest.setHeader(JZNetworkRequest::ContentLengthHeader, std::to_string(actualBodyLen));
    if (proxy)
    {
        // http 代理：认证头放内层请求，请求行用绝对 URI
        std::string auth = makeProxyAuthHeader(m_proxyConfig.value());
        if (!auth.empty())
            mutableRequest.setRawHeader("Proxy-Authorization", auth);
    }
    // https 代理：认证头放 CONNECT 请求上，内层请求保持加密

    // 默认声明可接受压缩响应（同 get）：服务器按需压缩响应，客户端按 Content-Encoding 解压；
    // 不主动压缩请求体。用户已显式设置则保留其取值。
    // 仅在编译期启用压缩（HAS_JZCompress）时才声明，否则客户端无法解压，不应撒谎声称支持。
#ifdef HAS_JZCompress
    if (mutableRequest.rawHeaders().find("Accept-Encoding") == mutableRequest.rawHeaders().end())
        mutableRequest.setHeader(JZNetworkRequest::AcceptEncodingHeader, "gzip, deflate");
#endif

    JZNetworkReply *reply = new JZNetworkReply(this);
    reply->m_request = mutableRequest;
    reply->m_method = JZNetworkRequest::Post;
    reply->m_postBody = body;

    // 自动补 Cookie 头(业务自己设了 Cookie 则以业务的为准)
    reply->m_cookieAutoInjected = applyCookies(reply->m_request);
    reply->m_send = str_toUtf8(reply->m_request.buildHttpHeader(JZNetworkRequest::Post, proxy));
    reply->m_send.append(body);
    open(reply, reply->m_request);

    return reply;
}

// 根据 base URL 解析重定向 Location（支持绝对/协议相对/根相对/相对路径）
static std::string resolveRedirectUrl(const JZUrl &base, const std::string &location)
{
    if (str_startsWith(location, "http://") || str_startsWith(location, "https://"))
        return location;

    std::string authority = base.scheme() + "://" + base.host();
    if (base.port() != 0)
        authority += ":" + std::to_string(base.port());

    if (str_startsWith(location, "//"))
        return base.scheme() + ":" + location;

    if (!location.empty() && location[0] == '/')
        return authority + location;

    // 相对路径：基于当前 path 所在目录
    std::string path = base.url();
    size_t q = path.find('?');
    if (q != std::string::npos)
        path = path.substr(0, q);
    size_t lastSlash = path.rfind('/');
    std::string dir = (lastSlash != std::string::npos) ? path.substr(0, lastSlash + 1) : (authority + "/");
    return dir + location;
}

bool JZNetworkAccessManager::followRedirect(JZNetworkReply *reply, const std::string &location)
{
    if (reply->m_redirectPolicy == JZNetworkReply::NoRedirect)
        return false;
    if (reply->m_redirectCount >= reply->m_maxRedirects)
        return false;

    std::string newUrl = resolveRedirectUrl(reply->m_request.url(), location);
    if (newUrl.empty())
        return false;

    // 重定向策略校验（AllAllowed 跳过）
    if (reply->m_redirectPolicy != JZNetworkReply::AllAllowed)
    {
        const JZUrl &base = reply->m_request.url();
        JZUrl target(newUrl);
        if (reply->m_redirectPolicy == JZNetworkReply::SameOrigin)
        {
            if (target.scheme() != base.scheme() ||
                target.host() != base.host() ||
                target.port() != base.port())
                return false;
        }
        else if (reply->m_redirectPolicy == JZNetworkReply::SameHost)
        {
            if (target.host() != base.host())
                return false;
        }
    }

    int code = reply->m_statusCode;

    // 决定重定向后的方法与 body：
    // 307/308 保持原方法；303 一律转 GET；301/302 的 POST 传统上转 GET
    JZNetworkRequest::HttpMethod method = reply->m_method;
    JZByteArray body = reply->m_postBody;
    if (code == 303 || (code != 307 && code != 308 && method == JZNetworkRequest::Post)) {
        method = JZNetworkRequest::Get;
        body.clear();
    }

    // 重置 reply 状态，准备发送新请求
    reply->m_redirectCount++;
    reply->m_request.setUrl(JZUrl(newUrl));
    reply->m_method = method;
    reply->m_postBody = body;
    reply->m_body.clear();
    reply->m_error = JZNetworkReply::None;
    reply->m_statusCode = 0;
    reply->m_statusText.clear();
    reply->m_head.clear();
    reply->m_headers.clear();
    reply->m_setCookies.clear();

    // 重定向换了目标：上一次自动注入的 Cookie 必须按新域重算，
    // 否则同源策略之外的重定向会把旧站点的 cookie 带过去（业务自己设的 Cookie 头保留）。
    if (reply->m_cookieAutoInjected)
    {
        reply->m_request.removeRawHeader("Cookie");
        reply->m_cookieAutoInjected = false;
    }
    reply->m_cookieAutoInjected = applyCookies(reply->m_request);

    // 重建发送缓冲（重定向目标若仍走 http 代理，则请求行继续用绝对 URI）
    bool proxy = useHttpProxy(m_proxyConfig, reply->m_request);
    if (method == JZNetworkRequest::Post) {
        int len = body.size();
        reply->m_request.setHeader(JZNetworkRequest::ContentLengthHeader, std::to_string(len));
        reply->m_send = str_toUtf8(reply->m_request.buildHttpHeader(JZNetworkRequest::Post, proxy));
        reply->m_send.append(body);
    }
    else {
        reply->m_send = str_toUtf8(reply->m_request.buildHttpHeader(JZNetworkRequest::Get, proxy));
    }

    // 从当前连接摘除 reply，交给 open 重新分配连接（同主机可复用 keep-alive 连接）
    JZNetworkConnect* oldConn = reply->m_conn;
    if (oldConn) {
        oldConn->m_reply = nullptr;
        oldConn->resetConnection();
    }
    reply->m_conn = nullptr;

    open(reply, reply->m_request);
    return true;
}