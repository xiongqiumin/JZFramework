#ifndef JZ_LOCAL_SOCKET_UNIX_H
#define JZ_LOCAL_SOCKET_UNIX_H

#include "JZGlobal.h"

// ===========================================================================
// 本地套接字名字 → sockaddr_un (Linux)
//
// 两端(server 的 listen / client 的 connect)必须同一口径, 否则连不上:
//   名字以 '/' 开头 → 文件系统路径 socket  (/tmp/x.sock)
//   其它名字        → 抽象套接字          (sun_path 首字节 '\0' + 名字)
// ===========================================================================
#if (JZ_OS == JZ_OS_LINUX)

#include <sys/socket.h>
#include <sys/un.h>
#include <cstring>
#include <cstddef>
#include <string>

// 返回 false = 名字放不进 sun_path(抽象/路径都最多 sizeof(sun_path)-1 字节)
inline bool jzLocalUnixAddr(const std::string& name, sockaddr_un& addr, socklen_t& addrLen)
{
    if (name.empty() || name.size() > sizeof(addr.sun_path) - 1)
        return false;

    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;

    if (name[0] == '/')
    {
        // 路径 socket: 以 '\0' 结尾, 长度算上结尾符(部分实现按这个算)
        std::memcpy(addr.sun_path, name.c_str(), name.size());
        addrLen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + name.size() + 1);
    }
    else
    {
        // 抽象 socket: 首字节 '\0' 表示"抽象命名空间", 不算结尾符
        std::memcpy(addr.sun_path + 1, name.c_str(), name.size());
        addrLen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + name.size());
    }
    return true;
}

#endif // JZ_OS_LINUX

#endif // JZ_LOCAL_SOCKET_UNIX_H
