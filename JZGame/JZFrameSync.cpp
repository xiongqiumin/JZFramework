#include "JZFrameSync.h"

#include "JZDataStream.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace {

std::once_flag g_framePackOnce;

} // namespace

void JZFramePackInit()
{
    std::call_once(g_framePackOnce, []() {
        JZNetPackManager* manager = JZNetPackManager::instance();
        manager->registPack<JZFrameCommand>(FramePack_Command);
        manager->registPack<JZFrameBundle>(FramePack_Bundle);
    });
}

// ---- JZFrameCommand (JZNetPack) ----
int JZFrameCommand::packetType() const
{
    return FramePack_Command;
}

void JZFrameCommand::saveToStream(JZDataStream& s) const
{
    s << frame << playerId << seq << type << payload;
}

void JZFrameCommand::loadFromStream(JZDataStream& s)
{
    s >> frame >> playerId >> seq >> type >> payload;
}

JZByteArray JZFrameCommand::encode() const
{
    JZByteArray bytes;
    JZDataStream s(&bytes, JZ::WriteOnly);
    s.setByteOrder(JZDataStream::LittleEndian);
    saveToStream(s);
    return bytes;
}

bool JZFrameCommand::decode(const JZByteArray& bytes)
{
    JZDataStream s(&bytes);
    s.setByteOrder(JZDataStream::LittleEndian);
    loadFromStream(s);
    return !s.isError();
}

// ---- JZFrameBundle (JZNetPack) ----
int JZFrameBundle::packetType() const
{
    return FramePack_Bundle;
}

void JZFrameBundle::saveToStream(JZDataStream& s) const
{
    s << frame << (uint32_t)commands.size();
    for (size_t i = 0; i < commands.size(); i++)
    {
        JZByteArray cmd = commands[i].encode();
        s << cmd;
    }
}

void JZFrameBundle::loadFromStream(JZDataStream& s)
{
    uint32_t count = 0;
    s >> frame >> count;

    commands.clear();
    for (uint32_t i = 0; i < count; i++)
    {
        JZByteArray cmdBytes;
        JZFrameCommand cmd;
        s >> cmdBytes;
        if (s.isError() || !cmd.decode(cmdBytes))
            return;
        commands.push_back(std::move(cmd));
    }
}

JZByteArray JZFrameBundle::encode() const
{
    JZByteArray bytes;
    JZDataStream s(&bytes, JZ::WriteOnly);
    s.setByteOrder(JZDataStream::LittleEndian);
    saveToStream(s);
    return bytes;
}

bool JZFrameBundle::decode(const JZByteArray& bytes)
{
    JZFrameBundle bundle;
    JZDataStream s(&bytes);
    s.setByteOrder(JZDataStream::LittleEndian);
    bundle.loadFromStream(s);
    if (s.isError())
        return false;
    *this = std::move(bundle);
    return true;
}

// ---- 链路抽象基类 ----
JZFrameClientLink::JZFrameClientLink(JZObject* parent)
    : JZObject(parent), sigConnected(this), sigDisconnected(this), sigPacketReceive(this)
{
    JZFramePackInit();
}

JZFrameClientLink::~JZFrameClientLink() {}

void JZFrameClientLink::sendPacket(const JZNetPack* pack)
{
    if (!pack)
        return;
    JZByteArray bytes = m_processor.formatPacket(pack);
    onSend(bytes);
}

void JZFrameClientLink::recvData(const JZByteArray& buffer)
{
    if (buffer.isEmpty())
        return;
    m_processor.append(buffer.constData(), buffer.size());
    if (!m_processor.parse())
        return;

    while (JZNetPackPtr pack = m_processor.takePacket()) {
        sigPacketReceive.emit(pack);
    }
}

JZFrameServerLink::JZFrameServerLink(JZObject* parent)
    : JZObject(parent), sigAccept(this), sigDisconnected(this), sigPacketReceive(this)
{
    JZFramePackInit();
}

JZFrameServerLink::~JZFrameServerLink() {}

uint64_t JZFrameServerLink::addLink(JZFrameClientLink* link)
{
    uint64_t id = m_linkId++;
    m_links[id] = link;
    return id;
}

void JZFrameServerLink::removeLink(uint64_t id)
{
    auto it = m_links.find(id);
    if (it == m_links.end())
        return;

    m_links.erase(it);
}

// ---- JZFrameServer ----
JZFrameServer::JZFrameServer()
{
    setPlayers({ 1 });
}

void JZFrameServer::setPlayers(std::vector<uint32_t> ids)
{
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    if (ids.empty())
        ids.push_back(1);
    m_players = std::move(ids);
}

bool JZFrameServer::isComplete(uint64_t frame) const
{
    auto it = m_pending.find(frame);
    if (it == m_pending.end())
        return false;
    for (uint32_t p : m_players)
    {
        if (it->second.find(p) == it->second.end())
            return false;
    }
    return true;
}

bool JZFrameServer::submit(const JZFrameCommand& cmd)
{
    if (cmd.frame < m_nextFrame)
        return false;
    m_pending[cmd.frame][cmd.playerId] = cmd;   // 同帧同玩家: 最后一条生效
    if (isComplete(cmd.frame))
    {
        emit(cmd.frame, false);
        return true;
    }
    return false;
}

bool JZFrameServer::resolveFrame(uint64_t frame)
{
    if (frame != m_nextFrame)
        return false;
    // 严格模式永远不补空位: 缺人时继续等。
    const uint64_t before = m_nextFrame;
    emit(frame, !m_strict);
    return m_nextFrame > before;
}

void JZFrameServer::emit(uint64_t frame, bool fillMissing)
{
    auto it = m_pending.find(frame);
    if (it == m_pending.end())
        return;
    if (!isComplete(frame) && !fillMissing)
        return;

    JZFrameBundle bundle;
    bundle.frame = frame;
    for (uint32_t p : m_players)
    {
        auto c = it->second.find(p);
        if (c != it->second.end())
        {
            bundle.commands.push_back(c->second);
        }
        else if (fillMissing)
        {
            JZFrameCommand noop;
            noop.frame = frame;
            noop.playerId = p;
            bundle.commands.push_back(std::move(noop));
        }
    }
    m_pending.erase(it);
    m_nextFrame = frame + 1;
}

// ---- JZFrameSync (帧客户端: 帧号/RNG/输入/摘要) ----
namespace {

void frameHashU64(uint64_t& hash, uint64_t value)
{
    hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
}

} // namespace

JZFrameSync::JZFrameSync()
{
    reset(1);
}

void JZFrameSync::setLink(JZFrameClientLink* link)
{
}

void JZFrameSync::reset(uint64_t firstFrame)
{
    m_frame = firstFrame > 0 ? firstFrame - 1 : 0;
    m_nextFrame = m_frame + 1;
    m_seq = 0;
}

void JZFrameSync::setTarget(JZFrameTarget* target)
{
    if (m_target && m_target != target)
        m_target->setFrameDriven(false);
    m_target = target;
    if (m_target)
        m_target->setFrameDriven(true);
}

bool JZFrameSync::sendReq(const JZByteArray& payload, uint32_t type)
{
    return true;
}

void JZFrameSync::onReply(const JZFrameBundle& bundle)
{
    if (bundle.frame < m_nextFrame)
        return;                 // 旧包/重复包
    if (bundle.frame == m_nextFrame)
        stepFrame(bundle);      // 跳帧交给调用方缓冲, 这里不追帧
}

void JZFrameSync::stepFrame(const JZFrameBundle& bundle)
{
    if (bundle.frame != m_nextFrame)
        return;

    if (m_target) {
        m_target->onFrameStart(bundle.frame, bundle.commands);
        for (const JZFrameCommand& cmd : bundle.commands)
            m_target->applyFrameCommand(cmd);
        m_target->advanceFrame();
        m_target->onFrameFinish(bundle.frame);
    }
    m_frame = bundle.frame;
    m_nextFrame = m_frame + 1;
    if (m_frameHandler)
        m_frameHandler(bundle);
}

uint64_t JZFrameSync::stateHash() const
{
    uint64_t hash = 1469598103934665603ULL;
    frameHashU64(hash, m_frame);
    frameHashU64(hash, m_rng.state());
    if (m_target)
        hash = m_target->frameStateHash(hash);
    return hash;
}

// ---- JZGameRng ----
uint32_t JZGameRng::nextU32()
{
    uint32_t x = m_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    m_state = x;
    return x;
}

double JZGameRng::nextDouble()
{
    // 53 位尾数, 避开浮点取整误差。
    return (double)(nextU32() >> 11) * (1.0 / 9007199254740992.0);
}
