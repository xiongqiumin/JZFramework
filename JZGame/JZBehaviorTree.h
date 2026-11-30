#ifndef JZ_GAME_BEHAVIOR_TREE_H_
#define JZ_GAME_BEHAVIOR_TREE_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZBehaviorNode.h"
#include "JZBehaviorBoard.h"

#include <memory>

// ============================================================================
// JZBehaviorTree: 行为树执行器 —— 一个单位/势力挂一棵。
//
// 组成 = 一棵树 + 一块黑板 + 思考节流。玩法每帧调一次 tick(dt) 即可,
// 不需要自己做计时器; 也不要一个单位一个 JZTimer (几百个单位就是几百个定时器)。
//
// 思考节流 (setThinkInterval):
//   0 (默认) = 每帧都从根重新决策 —— 适合几十个单位的战术层;
//   >0       = 动作做完后先"歇"这么久再决策 —— 适合上千个单位的战略层。
//   有动作在 Running 时**始终每帧推进** (行军/读条不能因为节流而卡住)。
//
// 错峰 (避免同帧一起思考):
//   用 thinkInterval + 每单位不同的初始相位, 例如
//     tree.setThinkInterval(2.0);
//     tree.interrupt();   // 只让第一批立刻决策, 其余等第一次节流到期
//   或按索引错开: 第 i 个单位 `if (i % 8 == frame % 8) tree.tick(dt);`
//   tickCount() 可用来观察实际的决策次数 (调参/性能核对)。
//
// ⚠ 与渲染解耦: 回调只改"数据/命令", 不要在回调里直接 new/delete 场景精灵;
//    先写进黑板的待执行命令, 由场景在 update 末尾统一提交。
// ============================================================================
class JZGAME_API JZBehaviorTree
{
public:
    JZBehaviorTree();
    ~JZBehaviorTree();

    JZBehaviorTree(const JZBehaviorTree&) = delete;
    JZBehaviorTree& operator=(const JZBehaviorTree&) = delete;

    // 接管所有权: 传进来的树由本对象 delete (旧树在这里释放); 传 nullptr 清空。
    void setRoot(JZBehaviorNode* root);
    JZBehaviorNode* root() const { return m_root.get(); }

    JZBehaviorBoard& blackboard() { return m_blackboard; }
    const JZBehaviorBoard& blackboard() const { return m_blackboard; }

    void setThinkInterval(double seconds);
    double thinkInterval() const { return m_thinkInterval; }

    // 推进一帧。返回本次状态 (Running = 还有动作没做完)。
    JZBehaviorStatus tick(double dt);

    JZBehaviorStatus status() const { return m_status; }
    bool isRunning() const { return m_status == JZBehaviorStatus::Running; }

    // 打断当前动作: 下一次 tick 从根重新决策 (目标消失/被攻击/资源突变时用)。
    // 黑板内容保留。
    void interrupt();

    double elapsed() const { return m_elapsed; }   // 累计 tick 时间 (秒)
    int thinkCount() const { return m_thinkCount; } // 从根决策过的次数

private:
    std::unique_ptr<JZBehaviorNode> m_root;
    JZBehaviorBoard m_blackboard;
    double m_thinkInterval = 0.0;
    double m_sinceThink = 0.0;
    double m_elapsed = 0.0;
    bool m_interrupt = false;
    JZBehaviorStatus m_status = JZBehaviorStatus::Success;
    int m_thinkCount = 0;
};

#endif // !JZ_GAME_BEHAVIOR_TREE_H_
