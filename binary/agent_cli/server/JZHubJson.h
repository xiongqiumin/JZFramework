#ifndef JZ_HUB_JSON_H_
#define JZ_HUB_JSON_H_

#include <vector>

#include "JZJson.h"
#include "JZJsonStream.h"
#include "jz_hub_protocol_pb.h"

// ---------------------------------------------------------------------------
// 控制面强类型结构 -> 网页/脚本要的 JSON。
//
// ⚠ 只允许在 **HTTP 出口**(/api/* 回包、SSE 帧、任务记录落库)调用:
//   - cli <-> server 的线缆与控制面载荷一律是 jz_hub 结构(JZDataStream 二进制);
//   - cli 内部不再有 Json::Value;
//   - server 侧的 JSON 只服务对外契约(前端 app.js/chat.js、A2A、脚本)。
// 这一层是唯一的"结构 -> JSON"边界, 别把它用回链路或 cli。
// ---------------------------------------------------------------------------
template <class T>
inline Json::Value hubJsonOf(const T &v)
{
    Json::Value out(Json::objectValue);
    JZJsonStream s(&out);
    s << v;
    return out;
}

// 节点清单(hello/心跳回报的是此处结构, 网页要数组)
inline Json::Value hubNodesJson(const std::vector<jz_hub::NodeInfo> &nodes)
{
    Json::Value arr(Json::arrayValue);
    for (const auto &n : nodes)
        arr.append(hubJsonOf(n));
    return arr;
}

#endif // !JZ_HUB_JSON_H_
