#ifndef JZ_CONTEXT_CACHE_H_
#define JZ_CONTEXT_CACHE_H_

// cli 侧会话上下文缓存(增量提交优化)。
// server 续会话先只发 contextId + contextHash, cli 按 contextId 读本地缓存、重算
// 上下文指纹命中就直接用缓存续跑; 未命中回 contextMiss, server 再全量推一次。
//
// 缓存文件与 server 的 data/ctx/<contextId>.bin 同格式(追加式二进制记录流):
//   [4B magic "JZCT"][u32 version], 每条 [u8 type][u32 size][payload]
//   type: 1=ContextMessage, 2=ContextUsage, 4=contextHash(string), 5=hashClear
// 写入时机与 server 同源: cli 每产生一条 history(onLLMHistory)就追加一条消息 +
// 当时的 contextHash, 因此本地缓存的指纹与 server ctx bin 的指纹逐字节一致。
#include <cstdint>
#include <string>

#include "jz_hub_protocol_pb.h"

class JZContextCache
{
public:
    // 缓存目录(如 <exeDir>/data/context_cache); 空 = 禁用缓存
    void setDir(const std::string &dir) { m_dir = dir; }
    const std::string &dir() const { return m_dir; }

    // 追加一条历史消息及其之后的上下文指纹。hash 为空则不写 hash 记录(goal_* 消息)。
    void appendMessage(const std::string &contextId,
                       const jz_hub::ContextMessage &msg,
                       const std::string &contextHash);

    // 用一份完整的 TaskContext 覆盖重建缓存(全量下发时建基线)。
    // 保证缓存里的 history 与末尾 contextHash 自洽 —— 否则增量命中后会因基线缺失而校验失败。
    void replace(const std::string &contextId, const jz_hub::TaskContext &ctx);

    // 读回缓存; 返回 false = 没有缓存 / 格式损坏 / 上下文指纹为空(不能用于增量校验)。
    bool load(const std::string &contextId, jz_hub::TaskContext &out) const;

    // 删除 mtime 超过 maxAgeMs 的缓存文件(按 7 天清理)。
    void cleanupExpired(int64_t maxAgeMs);

    // 缓存文件路径(安全化 contextId, 与 server contextFile 同口径)。
    std::string fileOf(const std::string &contextId) const;

private:
    std::string m_dir;
};

#endif // JZ_CONTEXT_CACHE_H_
