// JZBehavior 自检: Sequence/Selector 的 Running 记忆、条件重估、思考节流、
// 打断、效用选择、黑板取值。
#include "JZBehaviorTree.h"
#include "JZBehaviorNode.h"
#include "JZBehaviorBoard.h"
#include "JZUtilityAI.h"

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

// ---- 独立效用决策器 JZUtilityAI ----
void testUtilityAI()
{
    check(jzUtilityCurveValue(JZUtilityCurve::Linear, 0.5) > 0.49 &&
          jzUtilityCurveValue(JZUtilityCurve::Linear, 0.5) < 0.51,
          "utility curve linear");
    check(jzUtilityCurveValue(JZUtilityCurve::Sigmoid, 0.0) < 0.1 &&
          jzUtilityCurveValue(JZUtilityCurve::Sigmoid, 1.0) > 0.9,
          "utility curve sigmoid endpoints");
    check(jzUtilityCurveValue(JZUtilityCurve::Step, 0.49) == 0.0 &&
          jzUtilityCurveValue(JZUtilityCurve::Step, 0.5) == 1.0,
          "utility curve step at 0.5");

    // 几何平均: 任一因素为 0 → 整项 0, 不被其它高分掩盖。
    double a = 0.0, b = 0.0;
    JZUtilityAI ai;
    ai.setThinkInterval(0.0);
    ai.setInertia(0.0);
    auto& farm = ai.addAction("farm", [&] { ++a; });
    farm.add("food", [&] { return 0.0; });        // 0 分因素
    farm.add("safe", [&] { return 1.0; });
    check(farm.score() == 0.0, "utility action geometric mean with zero factor");

    auto& war = ai.addAction("war", [&] { ++b; });
    war.add("target", [&] { return 1.0; });
    // gold 从 0.9 起: war 几何平均 = sqrt(1*0.9)=0.949 > farm 0 → 选 war
    double gold = 0.9;
    war.add("gold", [&] { return gold; });
    ai.tick(0.016);
    check(b == 1 && a == 0 && ai.chosenName() == "war",
          "utility AI picks highest scoring action");

    // gold 掉到 0.1: 用 minScore 门槛挡掉低分局 → war sqrt(1*0.1)=0.316 不够 → 无动作
    gold = 0.1;
    ai.setMinScore(0.5);
    ai.tick(0.016);
    check(b == 1 && ai.chosenIndex() == -1, "utility AI minScore rejects low score");

    // 冷却: 执行后进冷却期间分恒 0, 冷却结束恢复。
    JZUtilityAI cd;
    cd.setThinkInterval(0.0);
    cd.setInertia(0.0);
    int runs = 0;
    auto& hit = cd.addAction("hit", [&] { ++runs; }, 1.0, 1.0);
    hit.add("always", [&] { return 1.0; });
    cd.tick(0.016);                 // 执行, 进 1s 冷却
    check(runs == 1 && hit.coolingDown(), "utility action enters cooldown");
    cd.tick(0.5);
    check(runs == 1 && hit.score() == 0.0, "cooldown keeps score at zero");
    // tick(0.6) 会先推进冷却到 0, 再评分执行; 所以这一次就已经是第 2 次执行。
    check(cd.tick(0.6) && runs == 2 && hit.coolingDown(),
          "cooldown expires and action can run again");

    // 惯性: 当前动作加分, 分数接近时不换。
    // 先让 y 成为当前动作 (0.6 > 0.5), 再把 y 的分数降到 0.5:
    // 此时 x=0.5, y=0.5+惯性0.3=0.8 → 仍选 y; interrupt 后惯性消失 → x 胜出。
    JZUtilityAI iner;
    iner.setThinkInterval(0.0);
    iner.setInertia(0.3);
    int xRuns = 0, yRuns = 0;
    auto& x = iner.addAction("x", [&] { ++xRuns; });
    x.add("v", [&] { return 0.5; });
    double yv = 0.6;
    auto& y = iner.addAction("y", [&] { ++yRuns; });
    y.add("v", [&] { return yv; });
    iner.tick(0.016);
    check(yRuns == 1 && iner.chosenName() == "y", "utility AI picks higher initial action");
    yv = 0.5;                         // 两者原始分相同, y 靠惯性保持
    iner.tick(0.016);
    check(yRuns == 2 && xRuns == 0 && iner.chosenName() == "y",
          "utility AI inertia keeps current action");
    iner.interrupt();                 // 清惯性, 下次重新评分 → x 胜出 (同分取先)
    iner.tick(0.016);
    check(xRuns == 1 && iner.chosenName() == "x", "utility AI interrupt drops inertia");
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
    testUtilityAI();
    testBlackboard();
    testMisc();
    std::printf("behavior_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
