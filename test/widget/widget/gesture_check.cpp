// 手势分发自检 (--gesture-check): 不依赖任何平台识别器, 直接 postEvent 一条
// JZGestureEvent, 验证这条链: 按位置命中控件 -> 回填 localPos -> 未 accept 沿父链
// 冒泡 -> 有人 accept 即止。
//
// 为什么要有它: 手势的真实来源在 Android 的 Java 侧(GestureDetector), 本机没 NDK 验不了;
// 但"识别之后怎么分发"这段是平台无关的, 正好可以在这里钉住。
#include <cstdio>

#include "JZApplication.h"
#include "JZGestureEvent.h"
#include "JZWidget.h"
#include "JZWindow.h"

namespace {

// 记录收到的手势。accept=false 时保持 ignore, 让事件继续沿父链向上。
class GestureSink : public JZWidget
{
public:
    explicit GestureSink(JZWidget* parent) : JZWidget(parent) {}

    int hits = 0;
    JZPoint lastLocal;
    bool accept = false;

protected:
    void gestureEvent(JZGestureEvent* e) override
    {
        hits++;
        lastLocal = e->localPos();
        if (accept)
            e->accept();
    }
};

int g_fail = 0;

void check(bool ok, const char* what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
    if (!ok)
        g_fail++;
}

} // namespace

int runGestureCheck()
{
    JZApplication app;

    JZWindow win(360, 240, "gesture-check");
    win.show();

    // page = 普通容器(自己不 accept), child 在它上面:
    // 用来验"命中 child 后没被接受 -> 继续冒泡到 page"。
    GestureSink page(&win);
    page.setGeometry(20, 20, 300, 180);
    page.show();

    GestureSink child(&page);
    child.setGeometry(30, 40, 120, 80);
    child.show();

    const JZPoint childGlobal = child.mapToGlobal(JZPoint(0, 0));
    const JZPoint target(childGlobal.x() + 10, childGlobal.y() + 12);

    // 1) 命中 child; localPos 相对 child 回填; 未接受则冒泡到 page
    jzApp->postEvent(&win, new JZGestureEvent(JZGestureEvent::Tap, target));
    jzApp->processEvents();
    check(child.hits == 1, "命中的控件收到手势");
    check(child.lastLocal == JZPoint(10, 12), "localPos 回填为相对该控件左上角");
    check(page.hits == 1, "未 accept 时继续沿父链冒泡");

    // 2) 控件 accept 之后不再冒泡
    child.accept = true;
    jzApp->postEvent(&win, new JZGestureEvent(JZGestureEvent::Fling, target));
    jzApp->processEvents();
    check(child.hits == 2, "accept 后控件照常收到");
    check(page.hits == 1, "accept 后不再冒泡到父容器");

    // 3) 点在 child 之外但仍在容器内: 由容器收到
    const JZPoint pageGlobal = page.mapToGlobal(JZPoint(0, 0));
    jzApp->postEvent(&win, new JZGestureEvent(JZGestureEvent::LongPress,
                                             JZPoint(pageGlobal.x() + 250, pageGlobal.y() + 150)));
    jzApp->processEvents();
    check(page.hits == 2 && child.hits == 2, "容器空白处由容器收到, 不落到子控件");

    // 4) 手势不该抢焦点 (与点击区分)
    child.accept = false;
    child.setFocus();
    jzApp->postEvent(&win, new JZGestureEvent(JZGestureEvent::Tap,
                                             JZPoint(pageGlobal.x() + 250, pageGlobal.y() + 150)));
    jzApp->processEvents();
    check(win.focusWidget() == &child, "手势不改窗口焦点");

    if (g_fail == 0)
    {
        printf("gesture-check: PASS\n");
        return 0;
    }
    printf("gesture-check: FAIL (%d)\n", g_fail);
    return 1;
}
