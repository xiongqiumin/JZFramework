#ifndef JZ_GAME_FRAME_SYNC_H_
#define JZ_GAME_FRAME_SYNC_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZByteArray.h"
#include "JZObject.h"
#include "JZSignal.h"
#include "JZNetPacket.h"
#include "JZNetPacketProcessor.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

// ============================================================================
// 帧同步 (回包驱动 lockstep) 基础设施
//
// 模型: 玩法命令打包成 JZFrameCommand 经 JZFrameClientLink 发出; 收到 JZFrameBundle 回包后
//       才推进一个逻辑帧 (stepFrame)。没有回包就不推进、不补帧、不看墙钟。
//       JZFixedTimer 保持原样, 只作本地时钟 (渲染/输入采样), 不驱动帧号。
//
// 角色:
//   * JZFrameCommand / JZFrameBundle : 定宽二进制协议 (JZDataStream, 小端)
//   * JZFrameClientLink / JZFrameServerLink : 独立的客户端/服务端链路抽象 (无公共基类)
//   * JZFrameServer                : 服务端按帧收集/去重/广播, 自己不跑模拟
//   * JZFrameLoopbackLink           : 本机回环, 给单机/测试用
//   * JZGameRng                     : 场景级确定性随机源 (seed 由 reset 注入)
//
// 默认策略: 回包只含命令不含状态; 命令打下一帧号; 缺人超时由外部 resolveFrame()
//           填 no-op 推进 (setStrict(true) 则停等), rollback 不在本版本。
// ============================================================================

enum JZFrameCommandType : uint32_t
{
    kFrameCmdNone  = 0,     // no-op (补空位用)
    kFrameCmdUser  = 1000,  // 玩法自定义命令从这里开始 (键鼠不进帧同步)
};

// 传输层"接口号": 抽象接口的消息编号 (对齐 TCP 那套 connect/listen/accept/send/recv)。
// 线上包的第一字节就是它; 1/2 对应命令上行与回包下行, 其余保留。
enum JZFrameMsgType : uint8_t
{
    kFrameMsgCommand = 1,   // client -> server: JZFrameCommand
    kFrameMsgBundle  = 2,   // server -> client: JZFrameBundle
};

// JZNetPack 注册类型 (JZNetPackManager), 与上面的线上接口号一一对应。
enum
{
    FramePack_Command = NetPack_user + 1,
    FramePack_Bundle  = NetPack_user + 2,
};

// 注册 JZFrameCommand / JZFrameBundle 到 JZNetPackManager (幂等, 构造链路前调一次)。
void JZFramePackInit();

// 一条帧命令。frame/playerId/seq 三元组唯一; 同一帧同一玩家重复提交由 server 取最后一条。
// 同时是 JZNetPack, 可直接走 JZFrameClientLink::sendPacket / JZSignal<JZNetPackPtr>。
class JZGAME_API JZFrameCommand : public JZNetPack
{
public:
    uint64_t frame = 0;
    uint32_t playerId = 0;
    uint32_t seq = 0;
    uint32_t type = kFrameCmdNone;
    JZByteArray payload;

    int packetType() const override;
    void saveToStream(JZDataStream& s) const override;
    void loadFromStream(JZDataStream& s) override;

    JZByteArray encode() const;
    bool decode(const JZByteArray& bytes);
};

// 一帧的回包: 收集到的所有玩家命令, 按 playerId 升序 (同样是 JZNetPack)。
class JZGAME_API JZFrameBundle : public JZNetPack
{
public:
    uint64_t frame = 0;
    std::vector<JZFrameCommand> commands;

    int packetType() const override;
    void saveToStream(JZDataStream& s) const override;
    void loadFromStream(JZDataStream& s) override;

    JZByteArray encode() const;
    bool decode(const JZByteArray& bytes);
};

// 客户端链路抽象: 基类只做"发包格式化 + 收包解包", 具体 IO 由派生类实现四个钩子。
//   sendCommand(pack) -> formatPacket -> onSend(bytes)
//   recvData(bytes)   -> append/parse/takePacket -> sigPacketReceive + onRecv(pack)
class JZFrameServerLink;
class JZGAME_API JZFrameClientLink : public JZObject
{
public:
    explicit JZFrameClientLink(JZObject *parent = 0);
    virtual ~JZFrameClientLink();

    void sendPacket(const JZNetPack* pack);

jz_signals:
    JZSigVoid sigConnected;
    JZSigVoid sigDisconnected;
    JZSignal<JZNetPackPtr> sigPacketReceive;

protected:
    friend JZFrameServerLink;

    void recvData(const JZByteArray& buffer);
    virtual void onSend(const JZByteArray& buffer) = 0;
    
    JZNetPacketProcessor m_processor;
};

// 服务端链路抽象: 对齐 JZTcpServer / JZLocalSocketServer / JZWebSocketServer。
//   listen(url) -> sigAccept -> nextPendingConnection(); 三个 sendPacket 对应单播/广播/排除广播。
class JZGAME_API JZFrameServerLink : public JZObject
{
public:
    explicit JZFrameServerLink(JZObject* parent = 0);
    virtual ~JZFrameServerLink();

    void sendPacket(uint64_t c, const JZNetPack* pack);
    void sendPacketToAll(const JZNetPack* pack);
    void sendPacketToAllExclude(uint64_t c, const JZNetPack* pack);

jz_signals:
    JZSignal<uint64_t> sigAccept;
    JZSignal<uint64_t> sigDisconnected;
    JZSignal<uint64_t, JZNetPackPtr> sigPacketReceive;

protected:
    uint64_t addLink(JZFrameClientLink *link);
    void removeLink(uint64_t id);
    void recvData(uint64_t id, const JZByteArray &buffer);
        
    uint64_t m_linkId = 0;
    std::map<uint64_t, JZFrameClientLink*> m_links;
};

// 服务端/仲裁端: 只做命令收集与广播, 不模拟玩法。
// 玩家 id 显式登记 (默认 {1}); 收齐所有玩家的命令即广播。
// 超时由驱动方调 resolveFrame(frame): 非严格模式补 no-op, 严格模式继续等。
class JZGAME_API JZFrameServer
{
public:
    JZFrameServer();

    void setPlayers(std::vector<uint32_t> ids);
    const std::vector<uint32_t>& players() const { return m_players; }
    void setStrict(bool on) { m_strict = on; }
    bool strict() const { return m_strict; }

    bool isComplete(uint64_t frame) const;
    // 收到一条命令; 本帧收齐则立即广播并返回 true。过期帧 (frame < nextFrame) 丢弃。
    bool submit(const JZFrameCommand& cmd);
    // 外部超时驱动; 返回是否广播了。
    bool resolveFrame(uint64_t frame);
    uint64_t nextFrame() const { return m_nextFrame; }
    size_t pendingCount() const { return m_pending.size(); }

    size_t linkCount() const { return m_links.size(); }

private:
    void emit(uint64_t frame, bool fillMissing);

    std::vector<uint32_t> m_players;
    bool m_strict = false;
    uint64_t m_nextFrame = 1;
    std::map<uint64_t, std::map<uint32_t, JZFrameCommand>> m_pending;
    std::vector<JZFrameServerLink*> m_links;
};

// 本机回环实现: 进程内按"名字"寻址, 接口照 TCP 那套 (listen/accept/connect)。
// 命令上行直接交给 JZFrameServer::submit; 回包下行进客户端队列, 显式 deliverPending()
// 才回调, 一次 pump 一帧 (同步回包时不会递归跑飞)。
class JZGAME_API JZFrameLoopbackClient;

class JZGAME_API JZFrameLoopbackServer : public JZFrameServerLink
{
public:
};

class JZGAME_API JZFrameLoopbackClient : public JZFrameClientLink
{
public:
};

// 确定性随机源 (xorshift32): 同 seed + 同调用序列 ⇒ 同结果。
// 玩法/AI/掉落/弹幕都从这里取, 不要在逻辑步里用 rand()/time()。
class JZGAME_API JZGameRng
{
public:
    void seed(uint32_t seed) { m_state = seed ? seed : 0x9e3779b9u; }
    uint32_t state() const { return m_state; }
    uint32_t nextU32();
    double nextDouble();    // [0, 1)

private:
    uint32_t m_state = 0x9e3779b9u;
};

// 帧客户端推进时回调的"被驱动方": 只做输入应用 + 一帧模拟 + 状态摘要, 不持有帧号/RNG。
class JZGAME_API JZFrameTarget
{
public:
    virtual ~JZFrameTarget() {}
    virtual void onFrameStart(uint64_t frame, const std::vector<JZFrameCommand>& commands) = 0;
    virtual void applyFrameCommand(const JZFrameCommand& cmd) = 0;
    virtual void advanceFrame() = 0;                 // 场景用自己的 logicInterval 算 dt
    virtual void onFrameFinish(uint64_t frame) = 0;
    virtual uint64_t frameStateHash(uint64_t seed) const = 0;
    // setTarget 时通知被驱动方: 有帧客户端接管后本地定时器不能再推逻辑 (避免双推)。
    virtual void setFrameDriven(bool on) { (void)on; }
};

// 帧客户端: 帧号/seq/RNG/输入采样/状态摘要全在这里, 不挂 JZFixedTimer 也不挂 JZGameScene。
// 用户在自己的 sigTimeout 槽里上传: frameSync->sendReq(payload);
// 回包 -> stepFrame -> 依次回调 JZFrameTarget, 帧号++。服务端只收集命令, 不跑模拟。
class JZGAME_API JZFrameSync
{
public:
    JZFrameSync();

    void setLink(JZFrameClientLink* link);
    JZFrameClientLink* link() const { return m_link; }
    void setPlayerId(uint32_t id) { m_playerId = id; }
    uint32_t playerId() const { return m_playerId; }
    void setTarget(JZFrameTarget* target);
    JZFrameTarget* target() const { return m_target; }

    // 新局: 下一条请求用 firstFrame 帧, seq 归零, 输入/边沿清空。
    void reset(uint64_t firstFrame = 1);
    uint64_t currentFrame() const { return m_frame; }
    uint64_t nextFrame() const { return m_nextFrame; }

    // 帧状态 (不再放在场景里); 键鼠是本地事件, 不进帧同步。
    void setFrameSeed(uint32_t seed) { m_rng.seed(seed); }
    JZGameRng& rng() { return m_rng; }
    uint64_t stateHash() const;

    void setFrameHandler(std::function<void(const JZFrameBundle&)> handler)
    {
        m_frameHandler = std::move(handler);
    }

    // 上传一条玩法命令; 同一帧连发多条时 seq 递增, server 取最后一条。无 link 返回 false。
    bool sendReq(const JZByteArray& payload, uint32_t type = kFrameCmdUser);
    // link 回包入口 (setLink 已自动接管): 连续帧 -> stepFrame; 旧包忽略。
    void onReply(const JZFrameBundle& bundle);
    // 回包驱动一帧: 只接受 frame == currentFrame()+1; 跳帧请调用方缓冲。
    void stepFrame(const JZFrameBundle& bundle);

private:
    JZFrameClientLink* m_link = nullptr;
    JZFrameTarget* m_target = nullptr;
    uint32_t m_playerId = 1;
    uint32_t m_seq = 0;
    uint64_t m_frame = 0;
    uint64_t m_nextFrame = 1;
    JZGameRng m_rng;
    std::function<void(const JZFrameBundle&)> m_frameHandler;
};

#endif // !JZ_GAME_FRAME_SYNC_H_
