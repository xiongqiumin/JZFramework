#include "JZUtilityAI.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

double clamp01(double v)
{
    if (!std::isfinite(v))
        return 0.0;
    return std::max(0.0, std::min(1.0, v));
}

} // namespace

double jzUtilityCurveValue(JZUtilityCurve curve, double raw)
{
    const double x = clamp01(raw);
    switch (curve) {
    case JZUtilityCurve::Smooth: {
        const double t = x * x * (3.0 - 2.0 * x);
        return clamp01(t);
    }
    case JZUtilityCurve::Sine:
        return clamp01(std::sin(x * 3.14159265358979323846 * 0.5));
    case JZUtilityCurve::Sigmoid: {
        // k=10: x=0 -> ~0, x=0.5 -> 0.5, x=1 -> ~1
        const double e = std::exp(-10.0 * (x - 0.5));
        return clamp01(1.0 / (1.0 + e));
    }
    case JZUtilityCurve::Step:
        return x >= 0.5 ? 1.0 : 0.0;
    case JZUtilityCurve::Linear:
    default:
        return x;
    }
}

JZUtilityConsideration::JZUtilityConsideration(std::string name, RawFn raw,
                                               JZUtilityCurve curve, double weight)
    : m_name(std::move(name)), m_raw(std::move(raw)), m_curve(curve),
      m_weight(std::isfinite(weight) && weight >= 0.0 ? weight : 0.0)
{
}

double JZUtilityConsideration::evaluate() const
{
    const double raw = m_raw ? m_raw() : 0.0;
    return jzUtilityCurveValue(m_curve, raw) * m_weight;
}

JZUtilityAction::JZUtilityAction(std::string name, RunFn run,
                                 double weight, double cooldown)
    : m_name(std::move(name)), m_run(std::move(run)),
      m_weight(std::isfinite(weight) && weight >= 0.0 ? weight : 0.0),
      m_cooldown(std::isfinite(cooldown) && cooldown >= 0.0 ? cooldown : 0.0)
{
}

JZUtilityAction& JZUtilityAction::add(JZUtilityConsideration* factor)
{
    if (factor)
        m_factors.emplace_back(factor);   // 接管所有权, 与 JZBehaviorNode::add 同口径
    return *this;
}

JZUtilityAction& JZUtilityAction::add(const std::string& name,
                                      JZUtilityConsideration::RawFn raw,
                                      JZUtilityCurve curve, double weight)
{
    return add(new JZUtilityConsideration(name, std::move(raw), curve, weight));
}

double JZUtilityAction::score() const
{
    if (m_factors.empty() || coolingDown())
        return 0.0;

    // 几何平均: 任一因素为 0 则整项为 0。用 log 累加再 exp 还原, 避免 n 次开方。
    double sum = 0.0;
    for (const auto& f : m_factors) {
        const double v = f->evaluate();
        if (v <= 0.0)
            return 0.0;
        sum += std::log(v);
    }
    return std::exp(sum / (double)m_factors.size()) * m_weight;
}

void JZUtilityAction::run()
{
    if (m_run)
        m_run();
    startCooldown();
}

void JZUtilityAction::startCooldown()
{
    m_cooldownLeft = m_cooldown;
}

void JZUtilityAction::tickCooldown(double dt)
{
    if (m_cooldownLeft > 0.0)
        m_cooldownLeft = std::max(0.0, m_cooldownLeft - dt);
}

JZUtilityAI::JZUtilityAI() = default;
JZUtilityAI::~JZUtilityAI() = default;

JZUtilityAction& JZUtilityAI::addAction(JZUtilityAction* action)
{
    if (!action) {
        // 空指针不接管: 返回一个进程级的空动作, 避免调用方解引用空引用。
        // 正常用法用 addAction(name, run) 重载, 不会走到这里。
        static JZUtilityAction nullAction("null");
        return nullAction;
    }
    m_actions.emplace_back(action);
    return *m_actions.back();
}

JZUtilityAction& JZUtilityAI::addAction(const std::string& name,
                                        JZUtilityAction::RunFn run,
                                        double weight, double cooldown)
{
    return addAction(new JZUtilityAction(name, std::move(run), weight, cooldown));
}

bool JZUtilityAI::tick(double dt)
{
    if (!std::isfinite(dt) || dt < 0.0)
        dt = 0.0;

    // 冷却逐帧推进 (与是否评分无关)。
    for (const auto& a : m_actions)
        a->tickCooldown(dt);

    m_sinceThink += dt;
    if (m_thinkInterval > 0.0 && m_sinceThink < m_thinkInterval)
        return false;
    m_sinceThink = 0.0;
    ++m_decisions;

    int best = -1;
    double bestScore = m_minScore;
    for (size_t i = 0; i < m_actions.size(); ++i) {
        double s = m_actions[i]->score();
        if (!std::isfinite(s))
            continue;
        if ((int)i == m_chosen)
            s += m_inertia;              // 惯性: 当前动作加分, 不轻易换
        if (!(s > bestScore))
            continue;
        bestScore = s;
        best = (int)i;
    }

    if (best < 0) {
        m_chosen = -1;
        m_chosenName.clear();
        m_chosenScore = 0.0;
        return false;
    }

    m_chosen = best;
    m_chosenName = m_actions[best]->name();
    m_chosenScore = bestScore;
    m_actions[best]->run();
    return true;
}

void JZUtilityAI::interrupt()
{
    m_chosen = -1;             // 只清惯性来源; 名字/分数留着供 HUD 显示
    m_sinceThink = m_thinkInterval;   // 下次 tick 立刻重新评分
}
