// JZBehavior 自检: Sequence/Selector 的 Running 记忆、条件重估、思考节流、
// 打断、效用选择、黑板取值。
#include "JZBehaviorTree.h"
#include "JZBehaviorNode.h"
#include "JZBehaviorBoard.h"

#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

// 工厂: 新节点由 add()/setRoot() 接管所有权, 这里只负责 new。
JZBehaviorNode* cond(std::function<bool(JZBehaviorTree&)> fn, const char* name = "cond")
{
    return new JZBehaviorCondition(std::move(fn), name);
}

JZBehaviorNode* act(std::function<JZBehaviorStatus(JZBehaviorTree&, double)> fn,
                    const char* name = "act")
{
    return new JZBehaviorAction(std::move(fn), name);
}

// Sequence: 顺序执行 + 首次失败短路。
void testSequence()
{
    std::vector<std::string> log;
    auto* seq = new JZBehaviorSequence("seq");
    seq->add(act([&](JZBehaviorTree&, double) { log.push_back("a"); return JZBehaviorStatus::Success; }));
    seq->add(act([&](JZBehaviorTree&, double) { log.push_back("b"); return JZBehaviorStatus::Failure; }));
    seq->add(act([&](JZBehaviorTree&, double) { log.push_back("c"); return JZBehaviorStatus::Success; }));

    JZBehaviorTree tree;
    tree.setRoot(seq);
    check(tree.tick(0.016) == JZBehaviorStatus::Failure, "sequence fails on a failing child");
    check(log.size() == 2 && log[0] == "a" && log[1] == "b",
          "sequence stops at the first failure");
}

// Sequence: Running 记住位置, 下次从该项继续 (前面的成功动作不重跑)。
void testRunningMemory()
{
    int bCalls = 0;
    std::vector<std::string> log;
    auto* seq = new JZBehaviorSequence("seq");
    seq->add(act([&](JZBehaviorTree&, double) { log.push_back("a"); return JZBehaviorStatus::Success; }));
    seq->add(act([&](JZBehaviorTree&, double) {
        log.push_back("b");
        return (++bCalls < 2) ? JZBehaviorStatus::Running : JZBehaviorStatus::Success;
    }));
    seq->add(act([&](JZBehaviorTree&, double) { log.push_back("c"); return JZBehaviorStatus::Success; }));

    JZBehaviorTree tree;
    tree.setRoot(seq);
    check(tree.tick(0.016) == JZBehaviorStatus::Running, "sequence reports running");
    check(log.size() == 2 && log[0] == "a" && log[1] == "b",
          "running child stops the sequence for this tick");
    check(tree.tick(0.016) == JZBehaviorStatus::Success, "sequence resumes and completes");
    check(log.size() == 4 && log[2] == "b" && log[3] == "c",
          "sequence resumed at the running child, not from the root");
}

// Selector + 分层 Sequence = 决策树; 条件每帧重新评估。
void testDecisionTree()
{
    std::string chosen;
    auto* sel = new JZBehaviorSelector("root");

    auto* branchAttack = new JZBehaviorSequence("attackBranch");
    branchAttack->add(cond([](JZBehaviorTree& a) {
        return a.blackboard().boolValue("enemyVisible");
    }, "enemyVisible"));
    branchAttack->add(act([&](JZBehaviorTree&, double) { chosen = "attack"; return JZBehaviorStatus::Success; }));
    sel->add(branchAttack);

    auto* branchFarm = new JZBehaviorSequence("farmBranch");
    branchFarm->add(cond([](JZBehaviorTree& a) {
        return a.blackboard().doubleValue("food", 100.0) < 10.0;
    }, "lowFood"));
    branchFarm->add(act([&](JZBehaviorTree&, double) { chosen = "farm"; return JZBehaviorStatus::Success; }));
    sel->add(branchFarm);

    sel->add(act([&](JZBehaviorTree&, double) { chosen = "idle"; return JZBehaviorStatus::Success; }, "idle"));

    JZBehaviorTree tree;
    tree.setRoot(sel);

    tree.blackboard().setDouble("food", 100.0);
    tree.tick(0.016);
    check(chosen == "idle", "decision tree falls through to the default branch");

    tree.blackboard().setDouble("food", 3.0);
    tree.tick(0.016);
    check(chosen == "farm", "condition re-evaluated each decision (low food)");

    tree.blackboard().setBool("enemyVisible", true);
    tree.tick(0.016);
    check(chosen == "attack", "higher-priority branch wins once its condition holds");

    tree.blackboard().setBool("enemyVisible", false);
    tree.blackboard().setDouble("food", 100.0);
    tree.tick(0.016);
    check(chosen == "idle", "condition goes false again -> default branch");
}

// 思考节流: 首次立刻决策, 间隔内不重跑, 到期再决策。
void testThinkInterval()
{
    int n = 0;
    JZBehaviorTree tree;
    tree.setRoot(act([&](JZBehaviorTree&, double) { ++n; return JZBehaviorStatus::Success; }));
    tree.setThinkInterval(1.0);

    tree.tick(0.1);
    check(n == 1, "first tick decides immediately even with a think interval");
    tree.tick(0.1);
    check(n == 1, "no re-decision inside the think interval");
    tree.tick(0.9);
    check(n == 2, "re-decides once the interval has elapsed");
}

// Running 期间不受节流影响 (行军/读条必须每帧推进)。
void testRunningIgnoresThrottle()
{
    int n = 0;
    JZBehaviorTree tree;
    tree.setRoot(act([&](JZBehaviorTree&, double) {
        return (++n < 3) ? JZBehaviorStatus::Running : JZBehaviorStatus::Success;
    }));
    tree.setThinkInterval(5.0);

    tree.tick(0.016);
    tree.tick(0.016);
    tree.tick(0.016);
    check(n == 3, "running action is advanced every frame regardless of throttle");
}

// interrupt: 无视间隔, 下一帧从根重新决策。
void testInterrupt()
{
    int n = 0;
    JZBehaviorTree tree;
    tree.setRoot(act([&](JZBehaviorTree&, double) { ++n; return JZBehaviorStatus::Success; }));
    tree.setThinkInterval(10.0);

    tree.tick(0.01);
    tree.tick(0.01);
    check(n == 1, "throttled before the interrupt");
    tree.interrupt();
    tree.tick(0.01);
    check(n == 2, "interrupt forces a fresh decision");
}

// 效用选择: 选严格高于 minScore 的最高分; 都不够格 → Failure。
void testUtility()
{
    double food = 0.0;
    std::string chosen;
    auto* util = new JZBehaviorUtility("strategy");
    util->setMinScore(0.5);
    util->add("farm",
              [&](JZBehaviorTree&) { return 10.0 - food; },
              [&](JZBehaviorTree&, double) { chosen = "farm"; return JZBehaviorStatus::Success; });
    util->add("war",
              [&](JZBehaviorTree&) { return food; },
              [&](JZBehaviorTree&, double) { chosen = "war"; return JZBehaviorStatus::Success; });
    util->add("idle",
              [&](JZBehaviorTree&) { return 0.5; },   // 恰好等于 minScore ⇒ 永远不可选
              [&](JZBehaviorTree&, double) { chosen = "idle"; return JZBehaviorStatus::Success; });

    JZBehaviorTree tree;
    tree.setRoot(util);

    tree.tick(0.016);
    check(chosen == "farm" && util->chosenName() == "farm",
          "utility picks the highest score");

    food = 8.0;
    tree.tick(0.016);
    check(chosen == "war", "utility re-scores and switches option");

    util->setMinScore(100.0);
    tree.tick(0.016);
    check(tree.status() == JZBehaviorStatus::Failure && util->chosenName().empty(),
          "no option above minScore -> failure");
}

// 效用选项 Running 期间不重新评分, 做完后下一帧再评。
void testUtilityRunning()
{
    int scoreCalls = 0;
    int runCalls = 0;
    auto* util = new JZBehaviorUtility("strategy");
    util->add("build",
              [&](JZBehaviorTree&) { ++scoreCalls; return 1.0; },
              [&](JZBehaviorTree&, double) {
                  ++runCalls;
                  return (runCalls < 3) ? JZBehaviorStatus::Running : JZBehaviorStatus::Success;
              });

    JZBehaviorTree tree;
    tree.setRoot(util);

    tree.tick(0.016);
    tree.tick(0.016);
    tree.tick(0.016);
    check(scoreCalls == 1 && runCalls == 3,
          "utility keeps the running option and does not re-score");
    tree.tick(0.016);
    check(scoreCalls == 2, "utility re-scores after the option finished");
}

// 黑板: 默认值 / 数值互转 / 类型不符 / 累加 / 删除。
void testBlackboard()
{
    JZBehaviorBoard bb;
    check(bb.intValue("missing", -1) == -1, "blackboard returns the default for a missing key");
    check(!bb.contains("missing"), "missing key does not get created by reads");

    bb.setBool("b", true);
    check(bb.intValue("b", 0) == 1 && bb.doubleValue("b", 0.0) == 1.0,
          "bool value reads as 1/0 for numbers");

    bb.setDouble("d", 2.75);
    check(bb.intValue("d", 0) == 2, "double truncates when read as int");

    bb.setString("s", "city");
    check(bb.stringValue("s") == "city", "string round trip");
    check(bb.doubleValue("s", 7.0) == 7.0, "string does not coerce to a number");
    check(bb.typeOf("s") == JZBehaviorBoard::Type::String, "typeOf reports the stored type");

    check(bb.addDouble("c", 1.5) == 1.5, "addDouble creates from zero");
    check(bb.addDouble("c", 1.0) == 2.5, "addDouble accumulates");

    bb.remove("s");
    check(!bb.contains("s") && bb.size() == 3, "remove drops the key");
}

// Inverter + 空执行器。
void testMisc()
{
    auto* inv = new JZBehaviorInverter(
        cond([](JZBehaviorTree& a) { return a.blackboard().boolValue("ok"); }), "notOk");
    JZBehaviorTree tree;
    tree.setRoot(inv);
    tree.blackboard().setBool("ok", false);
    check(tree.tick(0.016) == JZBehaviorStatus::Success, "inverter turns failure into success");
    tree.blackboard().setBool("ok", true);
    check(tree.tick(0.016) == JZBehaviorStatus::Failure, "inverter turns success into failure");

    JZBehaviorTree empty;
    check(empty.tick(0.016) == JZBehaviorStatus::Failure, "tree without a root reports failure");
}

} // namespace

int test_game_behavior()
{
    testSequence();
    testRunningMemory();
    testDecisionTree();
    testThinkInterval();
    testRunningIgnoresThrottle();
    testInterrupt();
    testUtility();
    testUtilityRunning();
    testBlackboard();
    testMisc();
    std::printf("behavior_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
