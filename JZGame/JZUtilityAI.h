#ifndef JZ_GAME_UTILITY_AI_H_
#define JZ_GAME_UTILITY_AI_H_
#pragma once

#include "JZGameGlobal.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

// ============================================================================
// JZUtilityAI: 独立的效用决策器 (战略层用) —— 不依赖行为树/黑板, 自管评分与执行。
//
// 与 JZBehaviorTree::JZBehaviorUtility 的区别:
//   * 后者是行为树的一个节点, 得分回调拿 tree/黑板, 选中后靠 Running 记忆保持;
//   * 本类是纯决策器: 每步对所有动作算效用分, 选最高分执行, 用**惯性**和**冷却**
//     防抖, 用**思考间隔**节流。没有 Running/Sequence 那套控制流。
//   战略层 (造兵/攒钱/攻城这类平权权衡) 用本类; 跨帧流程仍用行为树。
//
// 正规 Utility AI 的四件套:
//   1. 考虑因素 Consideration: 从世界读一个原始量, 经**响应曲线**映射成 0..1 效用,
//      再带权重。例如 "金币够不够造骑士" 用 S 曲线, "己方骑士少" 用反向线性。
//   2. 响应曲线 Curve: Linear / Smooth / Sine / Sigmoid / 阈值切档, 把原始值规范化;
//      曲线是效用系统的核心 —— "缺多少 vs 够多少" 的非线性全靠它。
//   3. 动作 Action: 一组考虑因素 + 权重 + 执行回调; 动作分 = 各因素几何平均 × 动作权重。
//      几何平均 (而不是加和): 任一关键因素为 0 就把整项拉低, 避免"一项爆表掩盖短板"。
//   4. 选择器: 选最高分; 当前动作加惯性分 (不轻易换); 执行后进冷却 (不连续刷同一动作)。
//
// 用法:
//   JZUtilityAI ai;
//   ai.setThinkInterval(1.0);
//   auto& sword = ai.addAction("sword", [&]{ recruit(Sword); });
//   sword.add("gold", [&]{ return gold/100.0; }, JZUtilityCurve::Sigmoid, 1.0);
//   sword.add("shortage", [&]{ return 1.0 - swordCount/5.0; }, JZUtilityCurve::Linear, 1.2);
//   ai.tick(dt);
// ============================================================================

// 响应曲线: 输入 raw ∈ [0,1] (超界会夹紧) → 输出效用 ∈ [0,1]。
enum class JZUtilityCurve
{
    Linear,     // y = x
    Smooth,     // y = x²(3-2x): 两端平缓, 中间陡 (smoothstep)
    Sine,       // y = sin(x·π/2): 起段敏感, 末段饱和
    Sigmoid,    // y = 1/(1+exp(-10(x-0.5))): 阈值附近陡变, 适合"够/不够"判定
    Step,       // y = x >= 0.5 ? 1 : 0: 硬切档 (少用, 会让分数跳变)
};

JZGAME_API double jzUtilityCurveValue(JZUtilityCurve curve, double raw);

// 考虑因素: rawFn 返回原始量 (调用方自己归一到 0..1, 本类会夹紧),
// 经 curve 映射后乘 weight 参与几何平均。
class JZGAME_API JZUtilityConsideration
{
public:
    using RawFn = std::function<double()>;

    JZUtilityConsideration(std::string name, RawFn raw,
                           JZUtilityCurve curve = JZUtilityCurve::Linear,
                           double weight = 1.0);

    const std::string& name() const { return m_name; }
    // 评估本因素效用 = curve(rawFn()) × weight, 并对结果做有限值保护。
    double evaluate() const;

private:
    std::string m_name;
    RawFn m_raw;
    JZUtilityCurve m_curve;
    double m_weight;
};

// 一个候选动作。add() 接受裸指针并接管所有权 (与 JZBehaviorNode::add 同口径)。
class JZGAME_API JZUtilityAction
{
public:
    using RunFn = std::function<void()>;

    explicit JZUtilityAction(std::string name, RunFn run = nullptr,
                             double weight = 1.0, double cooldown = 0.0);

    JZUtilityAction(const JZUtilityAction&) = delete;
    JZUtilityAction& operator=(const JZUtilityAction&) = delete;

    JZUtilityAction& add(JZUtilityConsideration* factor);
    // 便捷重载: 直接给名字/回调/曲线/权重, 内部 new 一个考虑因素。
    JZUtilityAction& add(const std::string& name, JZUtilityConsideration::RawFn raw,
                         JZUtilityCurve curve = JZUtilityCurve::Linear,
                         double weight = 1.0);

    const std::string& name() const { return m_name; }
    double weight() const { return m_weight; }
    double cooldown() const { return m_cooldown; }
    size_t factorCount() const { return m_factors.size(); }
    const JZUtilityConsideration* factor(size_t i) const
    {
        return i < m_factors.size() ? m_factors[i].get() : nullptr;
    }

    // 动作分 = 所有因素效用的几何平均 × 动作权重; 无因素或冷却中返回 0。
    double score() const;
    void run();

    // 冷却: 执行后开始倒计时, 结束前 score() 恒为 0 (不会被选中)。
    void startCooldown();
    void tickCooldown(double dt);
    bool coolingDown() const { return m_cooldownLeft > 0.0; }
    double cooldownLeft() const { return m_cooldownLeft; }

private:
    std::string m_name;
    RunFn m_run;
    double m_weight;
    double m_cooldown;
    double m_cooldownLeft = 0.0;
    std::vector<std::unique_ptr<JZUtilityConsideration>> m_factors;
};

// 效用决策器: 一个势力/系统挂一个。每帧 tick(dt), 内部按 thinkInterval 节流评分。
class JZGAME_API JZUtilityAI
{
public:
    JZUtilityAI();
    ~JZUtilityAI();

    JZUtilityAI(const JZUtilityAI&) = delete;
    JZUtilityAI& operator=(const JZUtilityAI&) = delete;

    JZUtilityAction& addAction(JZUtilityAction* action);
    JZUtilityAction& addAction(const std::string& name, JZUtilityAction::RunFn run,
                               double weight = 1.0, double cooldown = 0.0);

    size_t actionCount() const { return m_actions.size(); }
    const JZUtilityAction* action(size_t i) const
    {
        return i < m_actions.size() ? m_actions[i].get() : nullptr;
    }

    // 思考间隔: 0 = 每帧都评分; >0 = 两次评分之间至少等这么久 (冷却仍逐帧走)。
    void setThinkInterval(double seconds) { m_thinkInterval = seconds > 0 ? seconds : 0; }
    double thinkInterval() const { return m_thinkInterval; }

    // 惯性: 当前动作的得分加成, 防止分数接近时来回横跳。默认 0.1。
    void setInertia(double bonus) { m_inertia = bonus > 0 ? bonus : 0; }
    double inertia() const { return m_inertia; }

    // 门槛: 只有严格高于该分数的动作才可选。默认 0 (0 分的动作不执行)。
    void setMinScore(double score) { m_minScore = score; }
    double minScore() const { return m_minScore; }

    // 推进一帧。返回是否**执行了**某个动作 (节流期/无可选动作返回 false)。
    bool tick(double dt);

    // 打断当前动作: 下次评分不再享受惯性, 且立刻重新评 (不等节流)。
    void interrupt();

    const std::string& chosenName() const { return m_chosenName; }
    double chosenScore() const { return m_chosenScore; }
    int chosenIndex() const { return m_chosen; }
    int decisionCount() const { return m_decisions; }   // 累计评分次数 (调参/性能核对)

private:
    std::vector<std::unique_ptr<JZUtilityAction>> m_actions;
    double m_thinkInterval = 0.0;
    double m_inertia = 0.1;
    double m_minScore = 0.0;
    double m_sinceThink = 0.0;      // 距上次评分的秒数
    int m_chosen = -1;              // 当前动作下标, -1 = 无
    std::string m_chosenName;
    double m_chosenScore = 0.0;
    int m_decisions = 0;
};

#endif // !JZ_GAME_UTILITY_AI_H_
