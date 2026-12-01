// JZGameView 场景页/返回栈语义自检。
// 规则: add 只注册; push 只能压不在栈里的页; pop 按 retainOnPop 决定去留;
// switchTo(已在栈)=连续 pop, switchTo(不在栈)=pop 当前再 push。
// 另含生命周期: enter 自动 startLoop / pause 幂等 / resume 钩子 / 关闭自动启动。
#include "JZApplication.h"
#include "JZGameView.h"

#include <cstdio>

namespace {

int g_failed = 0;
int g_checks = 0;

void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

class TestScene : public JZGameScene
{
public:
    int shows = 0;
    int hides = 0;

    TestScene() = default;

    void onShow() override { ++shows; }
    void onHide() override { ++hides; }
};

} // namespace

int test_game_scene_stack()
{
    JZGameView view;
    TestScene* a = new TestScene();
    TestScene* b = new TestScene();
    TestScene* c = new TestScene();
    TestScene* d = new TestScene();

    view.addScene(a);
    check(view.sceneCount() == 1, "addScene registers page");
    check(view.currentScene() == nullptr, "addScene does not display anything");
    check(view.stackCount() == 0, "addScene does not touch back stack");
    check(a->shows == 0 && !a->JZWidget::isVisible(), "added page is hidden and not shown");

    view.addScene(a);
    check(view.sceneCount() == 1, "duplicate addScene is ignored");

    view.addScene(b);
    check(view.sceneCount() == 2 && view.currentScene() == nullptr, "multiple pages stay hidden");

    view.pushScene(a);
    check(view.currentScene() == a && a->JZWidget::isVisible(), "first push displays target");
    check(view.stackCount() == 1 && !view.canPopScene(), "first push creates stack bottom");
    check(a->shows == 1 && a->logicActive(), "first push shows target and starts its loop");

    view.pushScene(b);
    check(view.currentScene() == b && b->JZWidget::isVisible(), "push shows target");
    check(!a->JZWidget::isVisible(), "push hides previous page");
    check(view.stackCount() == 2 && view.canPopScene(), "push grows back stack");
    check(b->shows == 1 && a->hides == 1, "push hides previous and shows target once");

    view.pushScene(b);
    check(view.stackCount() == 2 && view.currentScene() == b, "duplicate push is rejected");

    view.pushScene(a);   // 已在栈里: 不允许
    check(view.stackCount() == 2 && view.currentScene() == b, "push page already in stack is rejected");

    view.switchTo(a);    // 已在栈: 连续 pop 到 a (b 非驻留 -> 销毁)
    check(view.currentScene() == a && a->JZWidget::isVisible(), "switchTo pops back to existing target");
    check(view.stackCount() == 1 && view.sceneCount() == 1, "switchTo drops pages above target");
    check(b->hides == 1, "switchTo hides then destroys non-retained popped page");

    view.addScene(c);
    check(view.sceneCount() == 2 && view.currentScene() == a, "add while current does not steal display");
    c->setRetainOnPop(true);
    view.pushScene(c);
    check(view.currentScene() == c && view.stackCount() == 2, "push registered page not in stack");

    view.popScene();
    check(view.currentScene() == a, "pop shows previous page");
    check(view.sceneCount() == 2 && c->hides == 1, "retained page survives pop");
    check(!c->JZWidget::isVisible(), "retained page is hidden after pop");

    view.pushScene(c);   // 被 pop 的常驻页可重新 push
    check(view.currentScene() == c && view.stackCount() == 2, "retained page can be pushed again");
    check(c->shows == 2, "re-push retained page reuses instance and calls onShow again");
    view.popScene();
    check(view.currentScene() == a && view.sceneCount() == 2, "retained page survives second pop");

    // 不在栈里: 先 pop 当前 (a 非驻留 -> 销毁), 再 push c。
    view.switchTo(c);
    check(view.currentScene() == c && view.stackCount() == 1, "switchTo absent target replaces current");
    check(view.sceneCount() == 1 && a->hides == 4, "switchTo absent target hides then destroys current");

    view.addScene(d);
    check(view.sceneCount() == 2 && view.currentScene() == c, "add d keeps current c");

    view.removeScene(c);   // 删当前: 返回栈空, 回页表相邻页 d
    check(view.currentScene() == d && d->JZWidget::isVisible(), "removing current falls back to neighbor");
    check(view.sceneCount() == 1 && view.stackCount() == 1, "remove current rebuilds a stack bottom");
    check(c->hides == 3, "removeScene hides the removed page");

    view.removeScene(d);
    check(view.currentScene() == nullptr, "removing last page clears current");
    check(view.sceneCount() == 0 && view.stackCount() == 0, "removeScene leaves empty view");
    check(d->hides == 1, "removeScene hides the last page");

    // ---- 生命周期: 显示即启动 / 隐藏即停表 / onShow·onHide 各一次 ----
    {
        JZGameView v2;
        TestScene* e = new TestScene();
        v2.pushScene(e);                       // 未注册: pushScene 内部先 add
        check(e->shows == 1, "onShow fires on first push");
        check(e->logicActive(), "showing a page starts its loop");

        e->pause();
        check(!e->logicActive(), "pause stops the loop");
        e->pause();                            // 幂等: 重复 pause 不改变状态
        e->resume();
        check(e->logicActive(), "resume restarts the loop that was running");

        v2.removeScene(e);
        check(e->hides == 1, "onHide fires once when the page is removed");
        check(!e->logicActive(), "removed page stops its loop");
    }

    // ---- 再次显示: onShow 再触发, 循环按 pause 前的状态恢复 ----
    {
        JZGameView v3;
        TestScene* p = new TestScene();
        TestScene* q = new TestScene();
        p->setRetainOnPop(true);
        v3.pushScene(p);
        check(p->logicActive(), "first page runs");
        v3.pushScene(q);                       // p 隐藏
        check(p->hides == 1 && !p->logicActive(), "hidden page stops its loop");
        v3.popScene();                         // 回到 p (常驻, 实例复用)
        check(p->shows == 2, "showing again fires onShow again");
        check(p->logicActive(), "showing again resumes the loop");
        v3.removeScene(p);
    }

    std::printf("scene_stack_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
