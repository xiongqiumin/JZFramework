#ifndef JZ_GAME_BEHAVIOR_NODE_H_
#define JZ_GAME_BEHAVIOR_NODE_H_
#pragma once

#include "JZGameGlobal.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class JZBehaviorTree;

// ============================================================================
// JZBehavior: 行为树 / 效用选择的最小实现 (只给"控制流", 不含任何玩法)。
//
// 所有权: add() 收裸指针并**接管所有权** (节点析构时 delete), 与
//   JZGameView::pushScene(JZGameScene*) 同口径 —— 传进来的节点不要自己再 delete,
//   也不要在两棵树之间共享 (节点里有 Running 位置记忆)。
//
// 为什么不是"决策树"?
//   决策树 = 一串 if/else 按顺序判断条件, 命中就执行一个动作, 没有"执行中"
//   这个概念 (一次算完就返回)。游戏里动作几乎都要跨帧: 走到半路、等冷却、
//   攻城读条 —— 所以工业界用**行为树**取代它:
//     * 节点返回 Success / Failure / **Running**, Running 表示"下帧接着来";
//     * Sequence/Selector 记住走到第几个子节点, 天然支持"跨帧继续";
//     * 子树可复用/可组合, 加一个条件不用重排整棵 if-else。
//   行为树**包含**决策树: Selector(条件1 ? 动作A : 条件2 ? 动作B : ...) 就是
//   决策树; 区别只在它能停在中途 (Running) 并保留位置。
//
//   "该做哪件事"的权衡 (造兵/征税/出征/守城) 更适合用**效用评分**
//   (JZBehaviorUtility): 每个选项算一个分, 选最高分。条件一多, 决策树会退化成
//   N² 的分支维护, 评分表则是每项独立可加可删。
//
// 分层建议 (率土类这种规模):
//   战略层  每 3~10 秒一次, JZBehaviorUtility 评分 (国力/粮草/威胁 → 选目标)
//   战役层  行为树: 集结 → 行军 → 攻城 → 撤退 (跨帧的 Running 流程)
//   单位层  行为树/状态机: idle → move → attack → die (动作播放, 见 JZSpriteAction)
//
// ⚠ 一棵树只给一个执行器用 (节点里有 Running 位置记忆), 不要跨实例共享。
// ============================================================================

// 一次 tick 的结果。Running = 这一小步还没做完, 下一帧继续。
enum class JZBehaviorStatus { Success, Failure, Running };

// ---------------------------------------------------------------------------
// 节点基类: 虚 onTick 走分发, 子类只管自己的语义。
// ---------------------------------------------------------------------------
class JZGAME_API JZBehaviorNode
{
public:
    explicit JZBehaviorNode(std::string name = std::string());
    virtual ~JZBehaviorNode();

    JZBehaviorNode(const JZBehaviorNode&) = delete;
    JZBehaviorNode& operator=(const JZBehaviorNode&) = delete;

    const std::string& name() const { return m_name; }

    // 执行一步。dt = 距上一帧的秒数 (与 JZGameScene::update 同一个 dt)。
    JZBehaviorStatus tick(JZBehaviorTree& tree, double dt);

    // 丢弃 Running 记忆 (被打断/换目标时由 tree 调用), 下次 tick 从头开始。
    void reset();

    // 只读结构访问 (调试可视化/日志用)
    virtual size_t childCount() const { return 0; }
    virtual JZBehaviorNode* child(size_t index) const { (void)index; return nullptr; }

protected:
    // 返回 Success/Failure/Running; 自己决定要不要继续 tick 子节点。
    virtual JZBehaviorStatus onTick(JZBehaviorTree& tree, double dt) = 0;
    // 清掉自己的 Running 位置; 有子节点的一并 reset 下去。
    virtual void onReset() {}

private:
    std::string m_name;
};

// ---------------------------------------------------------------------------
// Sequence: 从左到右依次执行, 全成功才成功, 任一失败立即失败。
// 中途 Running 会记住走到第几个子节点, 下次从那里继续。
// ---------------------------------------------------------------------------
class JZGAME_API JZBehaviorSequence : public JZBehaviorNode
{
public:
    explicit JZBehaviorSequence(std::string name = std::string());

    JZBehaviorSequence& add(JZBehaviorNode* child);

    size_t childCount() const override;
    JZBehaviorNode* child(size_t index) const override;

protected:
    JZBehaviorStatus onTick(JZBehaviorTree& tree, double dt) override;
    void onReset() override;

private:
    std::vector<std::unique_ptr<JZBehaviorNode>> m_children;
    size_t m_running = 0;
};

// ---------------------------------------------------------------------------
// Selector: 从左到右试, 第一个成功的（或第一个开始 Running 的）就选中。
// 这就是"决策树"的形态: 条件分支 + 兜底动作; 全部失败才返回 Failure。
// ---------------------------------------------------------------------------
class JZGAME_API JZBehaviorSelector : public JZBehaviorNode
{
public:
    explicit JZBehaviorSelector(std::string name = std::string());

    JZBehaviorSelector& add(JZBehaviorNode* child);

    size_t childCount() const override;
    JZBehaviorNode* child(size_t index) const override;

protected:
    JZBehaviorStatus onTick(JZBehaviorTree& tree, double dt) override;
    void onReset() override;

private:
    std::vector<std::unique_ptr<JZBehaviorNode>> m_children;
    size_t m_running = 0;
};

// ---------------------------------------------------------------------------
// Inverter: Success <-> Failure (Running 原样透传)。
// ---------------------------------------------------------------------------
class JZGAME_API JZBehaviorInverter : public JZBehaviorNode
{
public:
    explicit JZBehaviorInverter(JZBehaviorNode* child,
                                std::string name = std::string());

    size_t childCount() const override;
    JZBehaviorNode* child(size_t index) const override;

protected:
    JZBehaviorStatus onTick(JZBehaviorTree& tree, double dt) override;
    void onReset() override;

private:
    std::unique_ptr<JZBehaviorNode> m_child;
};

// ---------------------------------------------------------------------------
// 条件叶: 回调返回 true = Success, false = Failure (不会 Running)。
// 条件通常只读黑板/世界快照, 不要在这里改状态。
// ---------------------------------------------------------------------------
class JZGAME_API JZBehaviorCondition : public JZBehaviorNode
{
public:
    using Fn = std::function<bool(JZBehaviorTree& tree)>;

    explicit JZBehaviorCondition(Fn fn, std::string name = std::string());

protected:
    JZBehaviorStatus onTick(JZBehaviorTree& tree, double dt) override;

private:
    Fn m_fn;
};

// ---------------------------------------------------------------------------
// 动作叶: 回调返回 Success / Failure / Running。玩法自己保证"同一个动作被
// 连续 tick 时能接着上次的进度" (进度放黑板, 别放节点的成员变量)。
// ---------------------------------------------------------------------------
class JZGAME_API JZBehaviorAction : public JZBehaviorNode
{
public:
    using Fn = std::function<JZBehaviorStatus(JZBehaviorTree& tree, double dt)>;

    explicit JZBehaviorAction(Fn fn, std::string name = std::string());

protected:
    JZBehaviorStatus onTick(JZBehaviorTree& tree, double dt) override;

private:
    Fn m_fn;
};

// ---------------------------------------------------------------------------
// JZBehaviorUtility: 效用选择器 (战略层用)。
//
// 每次决策时给所有选项打分, 选**严格大于** minScore 的最高分执行; 选中的
// 动作返回 Running 期间不重新评分 (先把手上的事做完), 结束后下一帧再重新评。
// 想中途改主意就 tree.interrupt()。
//
// 相比决策树: 选项之间互不影响 (加一个"造兵"不用改任何条件链), 评分函数
// 可以单独调参, 天然支持"多目标权衡" (缺粮 → 屯田分高; 兵多 → 出征分高)。
// ---------------------------------------------------------------------------
class JZGAME_API JZBehaviorUtility : public JZBehaviorNode
{
public:
    using ScoreFn = std::function<double(JZBehaviorTree& tree)>;
    using RunFn = std::function<JZBehaviorStatus(JZBehaviorTree& tree, double dt)>;

    explicit JZBehaviorUtility(std::string name = std::string());

    // 选项名只用于调试 (chosenName)。
    JZBehaviorUtility& add(const std::string& name, ScoreFn score, RunFn run);

    void setMinScore(double score);
    double minScore() const { return m_minScore; }

    // 最近一次选中的选项 / 得分 (日志与调试面板用)
    const std::string& chosenName() const { return m_chosenName; }
    double chosenScore() const { return m_chosenScore; }
    size_t optionCount() const { return m_options.size(); }

    size_t childCount() const override { return 0; }

protected:
    JZBehaviorStatus onTick(JZBehaviorTree& tree, double dt) override;
    void onReset() override;

private:
    struct Option
    {
        std::string name;
        ScoreFn score;
        RunFn run;
    };

    std::vector<Option> m_options;
    double m_minScore = 0.0;
    int m_running = -1;              // 正在执行的选项下标, -1 = 未选
    std::string m_chosenName;
    double m_chosenScore = 0.0;
};

#endif // !JZ_GAME_BEHAVIOR_NODE_H_
