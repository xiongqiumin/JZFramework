#include "JZBehaviorTree.h"

#include <utility>

JZBehaviorTree::JZBehaviorTree() = default;

JZBehaviorTree::~JZBehaviorTree() = default;

void JZBehaviorTree::setRoot(JZBehaviorNode* root)
{
    if (m_root.get() == root)
        return;                       // 同一棵树: 不动 Running 状态
    m_root.reset(root);               // 接管所有权, 旧树在这里释放
    m_status = JZBehaviorStatus::Success;
    m_sinceThink = m_thinkInterval;   // 换了树 → 立刻重新决策
    m_interrupt = false;
}

void JZBehaviorTree::setThinkInterval(double seconds)
{
    m_thinkInterval = seconds > 0.0 ? seconds : 0.0;
    // 新设置的间隔立即生效 (不要求先等一个完整间隔)
    m_sinceThink = m_thinkInterval;
}

JZBehaviorStatus JZBehaviorTree::tick(double dt)
{
    if (dt < 0.0)
        dt = 0.0;
    m_elapsed += dt;
    m_sinceThink += dt;

    if (!m_root)
    {
        m_status = JZBehaviorStatus::Failure;
        return m_status;
    }

    // 节流: 没有未完成的动作、也不在打断状态时, 等间隔到再从根决策。
    // (Running 期间必须每帧推进 —— 行军/读条靠这一帧一帧往前走)
    const bool running = (m_status == JZBehaviorStatus::Running);
    if (!running && !m_interrupt && m_thinkInterval > 0.0 &&
        m_sinceThink < m_thinkInterval)
        return m_status;

    if (m_interrupt)
    {
        m_root->reset();
        m_interrupt = false;
    }

    m_sinceThink = 0.0;
    ++m_thinkCount;
    m_status = m_root->tick(*this, dt);

    // 一次性动作结束 → 清掉树里的 Running 位置, 下次从根重新评估。
    // (留着重置的话, Selector/Sequence 会从旧的子节点下标继续, 条件不再重估)
    if (m_status != JZBehaviorStatus::Running)
        m_root->reset();
    return m_status;
}

void JZBehaviorTree::interrupt()
{
    m_interrupt = true;
}
