#include "JZContextCache.h"

#include "JZByteArray.h"
#include "JZDataStream.h"
#include "JZDateTime.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFileInfo.h"

#include <cstring>
#include <fstream>
#include <functional>

namespace
{
const char kCtxMagic[4] = {'J', 'Z', 'C', 'T'};
const uint32_t kCtxVersion = 2;   // 与 server JZAgentCliServer.cpp 一致
enum CtxRecordType : uint8_t
{
    CtxMsg = 1,
    CtxUsage = 2,
    CtxSystem = 3,
    CtxHash = 4,
    CtxHashClear = 5,
};

static JZByteArray encodeCtxRecord(uint8_t type, const JZByteArray &payload)
{
    JZByteArray out;
    out.append((const char *)&type, sizeof(type));
    const uint32_t size = (uint32_t)payload.size();
    out.append((const char *)&size, sizeof(size));
    out.append(payload.constData(), payload.size());
    return out;
}

static bool ensureCtxHeader(const std::string &path)
{
    {
        std::ifstream chk(path, std::ios::binary | std::ios::ate);
        if (chk && chk.tellg() >= (std::streamoff)(sizeof(kCtxMagic) + sizeof(uint32_t)))
            return true;
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs)
        return false;
    ofs.write(kCtxMagic, sizeof(kCtxMagic));
    uint32_t ver = kCtxVersion;
    ofs.write((const char *)&ver, sizeof(ver));
    return ofs.good();
}

template <class T>
static void appendCtxStruct(const std::string &path, uint8_t type, const T &value)
{
    if (!ensureCtxHeader(path))
    {
        jzWarning() << "cli 上下文缓存建头失败:" << path.c_str();
        return;
    }
    JZByteArray payload;
    {
        JZDataStream s(&payload, JZ::WriteOnly);
        s << value;
    }
    const JZByteArray rec = encodeCtxRecord(type, payload);
    std::ofstream ofs(path, std::ios::binary | std::ios::app);
    if (!ofs)
    {
        jzWarning() << "cli 上下文缓存追加失败:" << path.c_str();
        return;
    }
    ofs.write(rec.constData(), rec.size());
}
} // namespace

std::string JZContextCache::fileOf(const std::string &contextId) const
{
    if (m_dir.empty() || contextId.empty())
        return std::string();
    std::string safe;
    for (char c : contextId)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        safe.push_back(ok ? c : '_');
    }
    if (safe.empty())
        safe = "ctx";
    if (safe != contextId)
        safe += "-" + std::to_string(std::hash<std::string>()(contextId));
    return m_dir + "/" + safe + ".bin";
}

void JZContextCache::appendMessage(const std::string &contextId,
                                   const jz_hub::ContextMessage &msg,
                                   const std::string &contextHash)
{
    const std::string path = fileOf(contextId);
    if (path.empty())
        return;
    appendCtxStruct(path, CtxMsg, msg);
    if (!contextHash.empty())
        appendCtxStruct(path, CtxHash, contextHash);
}

void JZContextCache::replace(const std::string &contextId, const jz_hub::TaskContext &ctx)
{
    const std::string path = fileOf(contextId);
    if (path.empty())
        return;
    // 整份重写: 先写头(截断旧内容), 再依次落 history / usage / contextHash。
    {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs)
        {
            jzWarning() << "cli 上下文缓存重建失败:" << path.c_str();
            return;
        }
        ofs.write(kCtxMagic, sizeof(kCtxMagic));
        uint32_t ver = kCtxVersion;
        ofs.write((const char *)&ver, sizeof(ver));
    }
    for (const auto &m : ctx.history)
        appendCtxStruct(path, CtxMsg, m);
    appendCtxStruct(path, CtxUsage, ctx.usage);
    if (!ctx.contextHash.empty())
        appendCtxStruct(path, CtxHash, ctx.contextHash);
}

bool JZContextCache::load(const std::string &contextId, jz_hub::TaskContext &out) const
{
    out = jz_hub::TaskContext();
    const std::string path = fileOf(contextId);
    if (path.empty())
        return false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
        return false;

    const size_t headerSize = sizeof(kCtxMagic) + sizeof(uint32_t);
    std::string all((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (all.size() < headerSize || std::memcmp(all.data(), kCtxMagic, sizeof(kCtxMagic)) != 0)
        return false;
    uint32_t ver = 0;
    std::memcpy(&ver, all.data() + sizeof(kCtxMagic), sizeof(ver));
    if (ver != kCtxVersion)
        return false;

    size_t pos = headerSize;
    while (pos + 5 <= all.size())
    {
        const uint8_t type = (uint8_t)all[pos];
        uint32_t size = 0;
        std::memcpy(&size, all.data() + pos + 1, sizeof(size));
        pos += 5;
        if (size > all.size() - pos)
            break;   // 崩在写一半的尾记录: 跳过
        JZByteArray payload(all.data() + pos, (int)size);
        pos += size;

        JZDataStream s(&payload);
        if (type == CtxMsg)
        {
            jz_hub::ContextMessage m;
            s >> m;
            if (!s.isError())
                out.history.push_back(m);
        }
        else if (type == CtxUsage)
        {
            s >> out.usage;
        }
        else if (type == CtxHash)
        {
            s >> out.contextHash;   // 取最后一条: 后写的才是最新指纹
        }
        else if (type == CtxHashClear)
        {
            out.contextHash.clear();
        }
    }
    return !out.contextHash.empty();
}

void JZContextCache::cleanupExpired(int64_t maxAgeMs)
{
    if (m_dir.empty())
        return;
    JZDir dir(m_dir);
    if (!dir.exists())
        return;
    const int64_t now = JZDateTime::currentMSecsSinceEpoch();
    for (const auto &fi : dir.entryInfoList(JZDir::Files))
    {
        if (fi.lastModified() > 0 && now - fi.lastModified() > maxAgeMs)
            dir.remove(fi.fileName());
    }
}
