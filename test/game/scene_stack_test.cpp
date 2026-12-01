// JZGameView 场景页/返回栈语义自检。
// 规则: add 只注册; push 只能压不在栈里的页; pop 按 retainOnPop 决定去留;
// switchTo(已在栈)=连续 pop, switchTo(不在栈)=pop 当前再 push。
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
    int enters = 0;
    int exits = 0;

    TestScene() = default;

    void enter(JZGameView* view) override
    {
        ++enters;
        JZGameScene::enter(view);
    }

    void exit() override
    {
        ++exits;
    }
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
    check(a->enters == 0 && !a->JZWidget::isVisible(), "added page is hidden and not entered");

    view.addScene(a);
    check(view.sceneCount() == 1, "duplicate addScene is ignored");

    view.addScene(b);
    check(view.sceneCount() == 2 && view.currentScene() == nullptr, "multiple pages stay hidden");

    view.pushScene(a);
    check(view.currentScene() == a && a->JZWidget::isVisible(), "first push displays target");
    check(view.stackCount() == 1 && !view.canPopScene(), "first push creates stack bottom");
    check(a->enters == 1, "first push enters target once");

    view.pushScene(b);
    check(view.currentScene() == b && b->JZWidget::isVisible(), "push shows target");
    check(!a->JZWidget::isVisible(), "push hides previous page");
    check(view.stackCount() == 2 && view.canPopScene(), "push grows back stack");
    check(b->enters == 1, "push enters target once");

    view.pushScene(b);
    check(view.stackCount() == 2 && view.currentScene() == b, "duplicate push is rejected");

    view.pushScene(a);   // 已在栈里: 不允许
    check(view.stackCount() == 2 && view.currentScene() == b, "push page already in stack is rejected");

    view.switchTo(a);    // 已在栈: 连续 pop 到 a (b 非驻留 -> 销毁)
    check(view.currentScene() == a && a->JZWidget::isVisible(), "switchTo pops back to existing target");
    check(view.stackCount() == 1 && view.sceneCount() == 1, "switchTo drops pages above target");
    check(b->exits == 1, "switchTo destroys non-retained popped page");

    view.addScene(c);
    check(view.sceneCount() == 2 && view.currentScene() == a, "add while current does not steal display");
    c->setRetainOnPop(true);
    view.pushScene(c);
    check(view.currentScene() == c && view.stackCount() == 2, "push registered page not in stack");

    view.popScene();
    check(view.currentScene() == a, "pop shows previous page");
    check(view.sceneCount() == 2 && c->exits == 0, "retained page survives pop");
    check(!c->JZWidget::isVisible(), "retained page is hidden after pop");

    view.pushScene(c);   // 被 pop 的常驻页可重新 push
    check(view.currentScene() == c && view.stackCount() == 2, "retained page can be pushed again");
    check(c->enters == 1, "re-push retained page reuses instance");
    view.popScene();
    check(view.currentScene() == a && view.sceneCount() == 2, "retained page survives second pop");

    // 不在栈里: 先 pop 当前 (a 非驻留 -> 销毁), 再 push c。
    view.switchTo(c);
    check(view.currentScene() == c && view.stackCount() == 1, "switchTo absent target replaces current");
    check(view.sceneCount() == 1 && a->exits == 1, "switchTo absent target destroys non-retained current");

    view.addScene(d);
    check(view.sceneCount() == 2 && view.currentScene() == c, "add d keeps current c");

    view.removeScene(c);   // 删当前: 返回栈空, 回页表相邻页 d
    check(view.currentScene() == d && d->JZWidget::isVisible(), "removing current falls back to neighbor");
    check(view.sceneCount() == 1 && view.stackCount() == 1, "remove current rebuilds a stack bottom");
    check(c->exits == 1, "removeScene exits removed page");

    view.removeScene(d);
    check(view.currentScene() == nullptr, "removing last page clears current");
    check(view.sceneCount() == 0 && view.stackCount() == 0, "removeScene leaves empty view");
    check(d->exits == 1, "removeScene exits last page");

    std::printf("scene_stack_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
