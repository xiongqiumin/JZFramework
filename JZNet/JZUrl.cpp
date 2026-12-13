#include <algorithm>
#include <climits>
#include <sstream>
#include <iomanip>

#include "JZUrl.h"
#include "JZStd.h"

// %XX -> 字节（不解 +，避免把字面加号当空格：搜索 "c++" 这类查询不能变形）
static std::string urlDecode(const std::string& str)
{
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };

    std::string out;
    out.reserve(str.size());
    for (size_t i = 0; i < str.size(); i++) {
        if (str[i] == '%' && i + 2 < str.size()) {
            int h = hexVal(str[i + 1]);
            int l = hexVal(str[i + 2]);
            if (h >= 0 && l >= 0) {
                out.push_back((char)((h << 4) | l));
                i += 2;
                continue;
            }
        }
        out.push_back(str[i]);
    }
    return out;
}

// 按 UTF-8 **字节**逐个编码: 保留 unreserved (RFC 3986: 字母/数字/- _ . ~),
// 空格 -> %20, 其余 (含中文多字节的每个字节) -> %XX。直接在字节上做, 不需要
// 先解码成码点 —— 编码结果与"逐码点再逐字节"完全一致。
static std::string urlEncode(const std::string& str)
{
    static const char kHex[] = "0123456789ABCDEF";

    std::string out;
    out.reserve(str.size());

    for (size_t i = 0; i < str.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(str[i]);

        if ((ch >= '0' && ch <= '9') ||
            (ch >= 'a' && ch <= 'z') ||
            (ch >= 'A' && ch <= 'Z') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out.push_back(static_cast<char>(ch));
        }
        else if (ch == ' ') {
            out += "%20";                       // 空格 → %20 (不用 '+')
        }
        else {
            out.push_back('%');
            out.push_back(kHex[ch >> 4]);
            out.push_back(kHex[ch & 0x0F]);
        }
    }

    return out;
}

//JZUrlQuery
void JZUrlQuery::addQueryItem(const std::string& key, const std::string& value)
{
    m_queryItems[key] = value;
}

void JZUrlQuery::removeQueryItem(const std::string& key)
{
    map_remove(m_queryItems,key);
}

std::string JZUrlQuery::toString() const
{
    if (m_queryItems.empty())
        return "";

    std::stringstream ss;
    ss << "?";

    bool first = true;
    for (const auto& pair : m_queryItems) {
        if (!first)
            ss << "&";
        ss << pair.first << "=" << urlEncode(pair.second);
        first = false;
    }
    return ss.str();
}

void JZUrlQuery::clear()
{
    m_queryItems.clear();
}

void JZUrlQuery::fromString(const std::string& queryStr)
{
    clear();
    if (queryStr.empty())
        return;

    size_t start = 0;
    while (start < queryStr.size()) {
        size_t end = queryStr.find('&', start);
        std::string param = queryStr.substr(start, end - start);

        size_t eqPos = param.find('=');
        if (eqPos != std::string::npos) {
            std::string key = param.substr(0, eqPos);
            // 值在这里**解码**，toString() 时再编码 —— 两个方向必须对称。
            // 以前只编码不解码：URL 走一遍 parse/重建就把 %XX 变成 %25XX（二次编码）。
            // 典型后果：跟随 302 跳转后查询词变成字面 "%E6%B7%B1..."，搜索引擎完全搜不到
            // （2026-11-12 实测：必应返回一批随机热点结果，被误判成"源降级"）。
            std::string value = urlDecode(param.substr(eqPos + 1));
            addQueryItem(key, value);
        }

        if (end == std::string::npos)
            break;
        start = end + 1;
    }
}

//JZUrl
JZUrl::JZUrl()
{ 
    m_port = 0; 
}

JZUrl::JZUrl(std::string original_url) 
{
    m_port = 0;
    if (!parse_url(original_url))
        clear();
}

bool JZUrl::isValid() const
{
    return !m_host.empty();
}

void JZUrl::clear() { 
    m_scheme.clear();
    m_host.clear();
    m_port = 0;
}

std::string JZUrl::url() const
{
    std::stringstream ss;

    // 1. 协议
    if (!m_scheme.empty()) {
        ss << m_scheme << "://";
    }

    // 2. 主机
    ss << m_host;

    // 3. 端口（只显示非默认端口）
    if (m_port != 0) {
        bool is_default = (m_scheme == "http"  && m_port == 80) ||
                          (m_scheme == "https" && m_port == 443);
        if (!is_default) {
            ss << ":" << m_port;
        }
    }

    // 4. 路径（必须加！你之前缺的就是这个）
    // 空路径默认给 /，符合 URL 标准
    ss << (m_path.empty() ? "/" : m_path);

    // 5. 查询参数（已自动编码：空格→%20，中文→UTF8%XX，&→%26）
    ss << m_query.toString();

    return ss.str();
}

void JZUrl::setUrl(const std::string &url)
{
    m_port = 0;
    if (!parse_url(url))
        clear();
}

const std::string& JZUrl::scheme() const { return m_scheme; }

const std::string& JZUrl::host() const { return m_host; }

uint16_t JZUrl::port() const { return m_port; }

const std::string& JZUrl::path() const { return m_path; }

bool JZUrl::parse_url(std::string url) 
{
    // 清空所有成员
    m_scheme.clear();
    m_host.clear();
    m_port = 0;
    m_path = "/";
    m_query.clear();

    // 1. 解析 scheme
    size_t scheme_end = url.find("://");
    if (scheme_end != std::string::npos) {
        m_scheme = url.substr(0, scheme_end);
        url = url.substr(scheme_end + 3);
    }

    // 2. 拆分 query
    size_t q_pos = url.find('?');
    std::string query_str;
    if (q_pos != std::string::npos) {
        query_str = url.substr(q_pos + 1);
        url = url.substr(0, q_pos);
    }

    // ==============================
    // 核心：先把 host:port 切出来
    // ==============================
    size_t first_slash = url.find('/');
    std::string host_port;

    if (first_slash == std::string::npos) {
        host_port = url;
        m_path = "/";
    } else {
        host_port = url.substr(0, first_slash);
        m_path = url.substr(first_slash);
    }

    // ==============================
    // 解析端口：从后往前找最后一个冒号
    // ==============================
    size_t colon = host_port.find_last_of(':');  // 👈 关键！
    if (colon != std::string::npos) {
        // 提取端口
        std::string port_str = host_port.substr(colon + 1);

        bool ok;
        m_port = str_toInt(port_str, &ok);
        if (!ok)
            return false;

        // 提取主机
        m_host = host_port.substr(0, colon);
    } else {
        m_host = host_port;
    }

    // 设置默认端口
    set_default_port();

    // 解析参数
    m_query.fromString(query_str);
    return true;
}

bool JZUrl::isDefaultPort() const {
    if (m_scheme == "http"  && m_port == 80)  return true;
    if (m_scheme == "https" && m_port == 443) return true;
    if (m_scheme == "ftp"   && m_port == 21)  return true;
    return false;
}

void JZUrl::set_default_port() 
{
    if (m_port != 0)
        return;

    if (m_scheme == "https") {
        m_port = 443;
    } else if (m_scheme == "http") {
        m_port = 80;
    } else if (m_scheme == "wss") {
        m_port = 443;
    } else if (m_scheme == "ws") {
        m_port = 80;
    } else if (m_scheme == "ftp") {
        m_port = 21;
    } else if (m_scheme == "local") {
        // 本地套接字(local:///path 或 local://name)没有端口概念: 保留 scheme/host/path,
        // 否则会被下面 clear() 掉 —— 客户端就拿不到 socket 名了
    } else {
        clear();
    }
}

const JZUrlQuery &JZUrl::query() const
{
    return m_query;
}

void JZUrl::setQuery(const JZUrlQuery& query)
{
    m_query = query;
}