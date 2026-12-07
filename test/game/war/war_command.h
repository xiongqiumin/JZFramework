#ifndef WAR_COMMAND_H_
#define WAR_COMMAND_H_
#pragma once

#include "JZJson/JZJsonStream.h"
#include "war_unit_types.h"

#include <memory>
#include <string>
#include <vector>

// ============================================================================
// WarCommand: 一条"可以下发给 WarScene"的命令。只有数据 + 序列化, 不做执行。
//
// 约束
//   1) 命令 = 意图的描述: 谁 (units/team) 做什么 (type) 到哪 (point/target),
//      以及回放要的元数据 (tick/seq/source)。不带指针、时间戳、当前选中状态;
//      坐标一律世界坐标 (像素), 格坐标由下发方自己换算。
//   2) 执行不在命令里: 场景侧按具体类型翻译成 orderXxx / recruit / merge 等,
//      命令本身不 include WarScene, 也不认识场景私有接口。
//   3) 继承: 公共字段在基类, 目标字段在各自子类; JSON 是"公共字段 + 子类 body",
//      由 typeName() 分派。
//   4) 回放: 一局 = seed + 固定 dt + 按 tick 排好序的命令流。回放时 AI 不决策,
//      只把日志里的命令逐 tick 喂回 (见 WarCommandReplayer)。
//
// 命令一览 (对应现有能力)
//   WarGuardCommand / WarHoldCommand            待机 / 原地不动
//   WarMoveCommand / WarAttackMoveCommand       移动 / 进攻移动 (世界坐标)
//   WarPatrolCommand                            巡逻 (世界坐标, 至少两点)
//   WarAttackUnitCommand / WarAttackCastleCommand
//   WarFollowCommand / WarGatherCommand
//   WarRecruitCommand / WarBuildCommand         招募 / 造兵种建筑
//   WarMergeCommand / WarSplitCommand           合兵 / 分兵
//   WarAutoPilotCommand                         托管开关 (T 键/按钮, 会改对局行为)
// ============================================================================

// 命令来源: 日志里区分人 / AI / 脚本, 也用于回放时"只放日志、AI 不决策"。
enum class WarCommandSource
{
    Player = 0,     // 键鼠 / HUD
    Ai = 1,         // 电脑方行为树 / 战略层
    Script = 2,     // 固定图 commands / --test
    Env = 3,        // RL round_policy
    Replay = 4      // 回放读出的命令
};

const char* warCommandSourceName(WarCommandSource source);
bool warCommandSourceFromName(const std::string& name, WarCommandSource& out);

class WarCommand
{
public:
    virtual ~WarCommand() {}

    // 回放字段: tick = 第几个逻辑步生效 (16ms/步);
    // seq = 日志内自增序号, 由 WarCommandLog::append 补号。
    int tick = -1;
    int seq = -1;
    WarCommandSource source = WarCommandSource::Player;

    virtual const char* typeName() const = 0;

    // 字段校验 (不碰场景)。提交与反序列化都会跑。
    virtual bool validate(std::string& error) const = 0;

    // 执行后单位应处的 WarOrder (状态上报用); 非单位命令返回 Guard。
    virtual WarOrder orderOf() const { return WarOrder::Guard; }

    // JSON: 公共字段 (type/tick/seq/source) + 子类 body。
    void writeJson(JZJsonStream& s) const;
    void readJson(JZJsonStream& s);

protected:
    virtual void writeBody(JZJsonStream& s) const = 0;
    virtual bool readBody(JZJsonStream& s) = 0;
};

using WarCommandPtr = std::shared_ptr<WarCommand>;
using WarCommandList = std::vector<WarCommandPtr>;

// 按 typeName 造一个空命令 (反序列化用); 未知类型返回 nullptr。
WarCommandPtr createWarCommand(const std::string& typeName);
bool isWarCommandType(const std::string& typeName);
const char* warCommandTypeName(const WarCommand& cmd);   // == cmd.typeName()

// ---- 全部带 units 的单位命令 ----
class WarUnitOrderCommand : public WarCommand
{
public:
    std::vector<int> units;     // 执行者 unit id

    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

// 点目标一律世界坐标 (像素); 下发方负责把格坐标换算好。
class WarPointCommand : public WarUnitOrderCommand
{
public:
    bool hasPoint = false;
    WarWorldPoint point{0.0, 0.0};

    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

class WarGuardCommand : public WarUnitOrderCommand
{
public:
    const char* typeName() const override { return "guard"; }
    WarOrder orderOf() const override { return WarOrder::Guard; }
};

class WarHoldCommand : public WarUnitOrderCommand
{
public:
    const char* typeName() const override { return "hold"; }
    WarOrder orderOf() const override { return WarOrder::Hold; }
};

class WarMoveCommand : public WarPointCommand
{
public:
    const char* typeName() const override { return "move"; }
    WarOrder orderOf() const override { return WarOrder::Move; }
};

class WarAttackMoveCommand : public WarPointCommand
{
public:
    const char* typeName() const override { return "attack_move"; }
    WarOrder orderOf() const override { return WarOrder::AttackMove; }
};

class WarPatrolCommand : public WarUnitOrderCommand
{
public:
    std::vector<WarWorldPoint> points;   // 巡逻点 (世界坐标, 至少两点)

    const char* typeName() const override { return "patrol"; }
    WarOrder orderOf() const override { return WarOrder::Patrol; }
    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

class WarAttackUnitCommand : public WarUnitOrderCommand
{
public:
    int targetId = -1;      // 敌方单位 id

    const char* typeName() const override { return "attack_unit"; }
    WarOrder orderOf() const override { return WarOrder::AttackUnit; }
    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

// 攻城沿用旧协议语义: 等价 AttackMove 到敌城格, 不是独立 WarOrder。
class WarAttackCastleCommand : public WarUnitOrderCommand
{
public:
    int castle = -1;        // 城堡下标 (通常 1 = 红方)

    const char* typeName() const override { return "attack_castle"; }
    WarOrder orderOf() const override { return WarOrder::AttackMove; }
    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

class WarFollowCommand : public WarUnitOrderCommand
{
public:
    int targetId = -1;      // 友方单位 id

    const char* typeName() const override { return "follow"; }
    WarOrder orderOf() const override { return WarOrder::Follow; }
    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

class WarGatherCommand : public WarUnitOrderCommand
{
public:
    int mine = -1;          // m_mines 下标

    const char* typeName() const override { return "gather"; }
    WarOrder orderOf() const override { return WarOrder::Gather; }
    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

// ---- 城堡级命令 (不需要 units) ----
class WarCastleCommand : public WarCommand
{
public:
    WarTeam team = WarTeam::Blue;
    WarUnitKind kind = WarUnitKind::Sword;

    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

class WarRecruitCommand : public WarCastleCommand
{
public:
    const char* typeName() const override { return "recruit"; }
};

class WarBuildCommand : public WarCastleCommand
{
public:
    const char* typeName() const override { return "build"; }
};

// ---- 其余 ----
class WarMergeCommand : public WarCommand
{
public:
    int targetId = -1;      // 保留的单位
    int sourceId = -1;      // 被吸收的单位

    const char* typeName() const override { return "merge"; }
    bool validate(std::string& error) const override;

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

class WarSplitCommand : public WarUnitOrderCommand
{
public:
    const char* typeName() const override { return "split"; }
    bool validate(std::string& error) const override;
};

class WarAutoPilotCommand : public WarCommand
{
public:
    bool on = false;

    const char* typeName() const override { return "autopilot"; }
    bool validate(std::string& error) const override { (void)error; return true; }

protected:
    void writeBody(JZJsonStream& s) const override;
    bool readBody(JZJsonStream& s) override;
};

// ---- JSON (统一走 JZJsonStream) ----
void operator<<(JZJsonStream& s, const WarCommand& cmd);
void operator>>(JZJsonStream& s, WarCommand& cmd);

Json::Value warCommandToJson(const WarCommand& cmd);
bool parseWarCommand(const Json::Value& value, WarCommandPtr& out, std::string& error);

Json::Value warCommandsToJson(const WarCommandList& list);
bool warCommandsFromJson(const Json::Value& value, WarCommandList& out, std::string& error);
bool parseWarCommandsText(const std::string& text, WarCommandList& out, std::string& error);

// ============================================================================
// 回放
// ============================================================================
// 命令日志: 只存已提交 (且已盖章) 的命令, 按 tick 单调排列。
// 一局的回放数据 = 地图 seed + 固定 dt + 这份日志; 战斗/寻路/经济不记录,
// 它们由 seed 绑定的 LCG (m_rngState) 决定, 只要 dt 与命令流一致就可复现。
class WarCommandLog
{
public:
    void clear();
    bool empty() const { return m_commands.empty(); }
    size_t size() const { return m_commands.size(); }
    const WarCommandList& commands() const { return m_commands; }

    int nextSeq() const { return m_nextSeq; }
    void append(const WarCommandPtr& cmd);   // seq<0 时自动补号

    Json::Value toJson() const;
    bool fromJson(const Json::Value& value, std::string& error);   // 校验 tick/seq 单调

private:
    WarCommandList m_commands;
    int m_nextSeq = 0;
};

// 回放游标: 逐 tick 吐出该逻辑步应执行的命令 (tick <= 当前 tick)。
class WarCommandReplayer
{
public:
    explicit WarCommandReplayer(const WarCommandList& log) : m_log(log) {}

    void restart() { m_index = 0; }
    bool finished() const { return m_index >= m_log.size(); }
    int nextTick() const;                          // 下一条待执行命令的 tick; 空日志 -1
    void takeDue(int tick, WarCommandList& out);   // 取出并前进

private:
    const WarCommandList& m_log;
    size_t m_index = 0;
};

#endif // WAR_COMMAND_H_
