#include "JZBehaviorNode.h"

#include <utility>

// ---------------------------------------------------------------------------
// JZBehaviorNode
// ---------------------------------------------------------------------------
JZBehaviorNode::JZBehaviorNode(std::string name)
    : m_name(std::move(name))
{
}

JZBehaviorNode::~JZBehaviorNode() = default;

JZBehaviorStatus JZBehaviorNode::tick(JZBehaviorTree& tree, double dt)
{
    return onTick(tree, dt);
}

void JZBehaviorNode::reset()
{
    onReset();
}

// ---------------------------------------------------------------------------
// JZBehaviorSequence
// ---------------------------------------------------------------------------
JZBehaviorSequence::JZBehaviorSequence(std::string name)
    : JZBehaviorNode(std::move(name))
{
}

JZBehaviorSequence& JZBehaviorSequence::add(JZBehaviorNode* child)
{
    if (child)
        m_children.emplace_back(child);   // 接管所有权
    return *this;
}

size_t JZBehaviorSequence::childCount() const
{
    return m_children.size();
}

JZBehaviorNode* JZBehaviorSequence::child(size_t index) const
{
    return index < m_children.size() ? m_children[index].get() : nullptr;
}

JZBehaviorStatus JZBehaviorSequence::onTick(JZBehaviorTree& tree, double dt)
{
    while (m_running < m_children.size())
    {
        const JZBehaviorStatus s = m_children[m_running]->tick(tree, dt);
        if (s == JZBehaviorStatus::Running)
            return JZBehaviorStatus::Running;      // 记住位置, 下次从这一项继续
        if (s == JZBehaviorStatus::Failure)
        {
            m_running = 0;                   // 一步失败 = 整条顺序失败
            return JZBehaviorStatus::Failure;
        }
        ++m_running;                         // Success → 下一项
    }
    m_running = 0;
    return JZBehaviorStatus::Success;
}

void JZBehaviorSequence::onReset()
{
    m_running = 0;
    for (auto& c : m_children)
        c->reset();
}

// ---------------------------------------------------------------------------
// JZBehaviorSelector
// ---------------------------------------------------------------------------
JZBehaviorSelector::JZBehaviorSelector(std::string name)
    : JZBehaviorNode(std::move(name))
{
}

JZBehaviorSelector& JZBehaviorSelector::add(JZBehaviorNode* child)
{
    if (child)
        m_children.emplace_back(child);   // 接管所有权
    return *this;
}

size_t JZBehaviorSelector::childCount() const
{
    return m_children.size();
}

JZBehaviorNode* JZBehaviorSelector::child(size_t index) const
{
    return index < m_children.size() ? m_children[index].get() : nullptr;
}

JZBehaviorStatus JZBehaviorSelector::onTick(JZBehaviorTree& tree, double dt)
{
    while (m_running < m_children.size())
    {
        const JZBehaviorStatus s = m_children[m_running]->tick(tree, dt);
        if (s == JZBehaviorStatus::Running)
            return JZBehaviorStatus::Running;      // 选中了这一支, 继续跑
        if (s == JZBehaviorStatus::Success)
        {
            m_running = 0;
            return JZBehaviorStatus::Success;
        }
        ++m_running;                         // Failure → 试下一支
    }
    m_running = 0;
    return JZBehaviorStatus::Failure;
}

void JZBehaviorSelector::onReset()
{
    m_running = 0;
    for (auto& c : m_children)
        c->reset();
}

// ---------------------------------------------------------------------------
// JZBehaviorInverter
// ---------------------------------------------------------------------------
JZBehaviorInverter::JZBehaviorInverter(JZBehaviorNode* child, std::string name)
    : JZBehaviorNode(std::move(name))
    , m_child(child)
{
}

size_t JZBehaviorInverter::childCount() const
{
    return m_child ? 1 : 0;
}

JZBehaviorNode* JZBehaviorInverter::child(size_t index) const
{
    return (index == 0 && m_child) ? m_child.get() : nullptr;
}

JZBehaviorStatus JZBehaviorInverter::onTick(JZBehaviorTree& tree, double dt)
{
    if (!m_child)
        return JZBehaviorStatus::Failure;
    const JZBehaviorStatus s = m_child->tick(tree, dt);
    if (s == JZBehaviorStatus::Success)
        return JZBehaviorStatus::Failure;
    if (s == JZBehaviorStatus::Failure)
        return JZBehaviorStatus::Success;
    return JZBehaviorStatus::Running;
}

void JZBehaviorInverter::onReset()
{
    if (m_child)
        m_child->reset();
}

// ---------------------------------------------------------------------------
// JZBehaviorCondition / JZBehaviorAction
// ---------------------------------------------------------------------------
JZBehaviorCondition::JZBehaviorCondition(Fn fn, std::string name)
    : JZBehaviorNode(std::move(name))
    , m_fn(std::move(fn))
{
}

JZBehaviorStatus JZBehaviorCondition::onTick(JZBehaviorTree& tree, double dt)
{
    (void)dt;
    if (!m_fn)
        return JZBehaviorStatus::Failure;
    return m_fn(tree) ? JZBehaviorStatus::Success : JZBehaviorStatus::Failure;
}

JZBehaviorAction::JZBehaviorAction(Fn fn, std::string name)
    : JZBehaviorNode(std::move(name))
    , m_fn(std::move(fn))
{
}

JZBehaviorStatus JZBehaviorAction::onTick(JZBehaviorTree& tree, double dt)
{
    if (!m_fn)
        return JZBehaviorStatus::Failure;
    return m_fn(tree, dt);
}

// ---------------------------------------------------------------------------
// JZBehaviorUtility
// ---------------------------------------------------------------------------
JZBehaviorUtility::JZBehaviorUtility(std::string name)
    : JZBehaviorNode(std::move(name))
{
}

JZBehaviorUtility& JZBehaviorUtility::add(const std::string& name, ScoreFn score, RunFn run)
{
    Option opt;
    opt.name = name;
    opt.score = std::move(score);
    opt.run = std::move(run);
    m_options.push_back(std::move(opt));
    return *this;
}

void JZBehaviorUtility::setMinScore(double score)
{
    m_minScore = score;
}

JZBehaviorStatus JZBehaviorUtility::onTick(JZBehaviorTree& tree, double dt)
{
    // 手上还有没做完的事 → 继续做完, 不重新评分 (避免每帧改主意原地抖)
    if (m_running >= 0 && m_running < (int)m_options.size())
    {
        const JZBehaviorStatus s = m_options[m_running].run
            ? m_options[m_running].run(tree, dt)
            : JZBehaviorStatus::Failure;
        if (s == JZBehaviorStatus::Running)
            return JZBehaviorStatus::Running;
        m_running = -1;
        return s;
    }

    int best = -1;
    double bestScore = m_minScore;      // 必须严格高于下限才算可选
    for (size_t i = 0; i < m_options.size(); ++i)
    {
        const double sc = m_options[i].score ? m_options[i].score(tree) : 0.0;
        if (!(sc > bestScore))          // NaN 比较恒 false ⇒ 自然被忽略
            continue;
        bestScore = sc;
        best = (int)i;
    }

    if (best < 0)
    {
        m_chosenName.clear();
        m_chosenScore = 0.0;
        return JZBehaviorStatus::Failure;     // 没有任何选项够格
    }

    m_running = best;
    m_chosenName = m_options[best].name;
    m_chosenScore = bestScore;
    return m_options[best].run ? m_options[best].run(tree, dt)
                               : JZBehaviorStatus::Failure;
}

void JZBehaviorUtility::onReset()
{
    m_running = -1;
}
