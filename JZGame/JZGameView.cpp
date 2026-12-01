#include "JZGameView.h"
#include "JZWindow.h"
#include "JZDisplayDevice.h"
#include "JZPainter.h"
#include "JZColor.h"
#include "JZFont.h"
#include "JZPen.h"

#include <algorithm>
#include <string>
#include <vector>

namespace {

// View 级调试面板: 一个普通子控件, 靠 raise() 压在场景之上 (见 JZGameView::showScene),
// 位置交给 JZSelfLayout 的九宫格锚点 (父控件 resize 时自动跟随),
// 半透明 + passThrough 免得挡住鼠标和身后的控件。
class DebugPanel : public JZWidget
{
public:
    DebugPanel(JZGameView* view, JZWidget* parent)
        : JZWidget(parent), m_view(view)
    {
        setPassThrough(true);   // 不吃鼠标: 点击照常落到场景
        setOpaque(0);           // 覆盖层: 不向身后的兄弟控件贡献"不透明覆盖"(否则会把场景剔除掉)
        resize(kWidth, kPad * 2 + kLineH * 4);   // 自布局按"当前尺寸"摆放, 先给个初值
        setSelfLayout(new JZSelfLayout(JZSelfLayout::TopRight, 12, 10));
        setVisible(false);
    }

protected:
    void paintEvent(JZPainterEvent*) override
    {
        JZGameScene* scene = m_view ? m_view->currentScene() : nullptr;
        std::string text = scene ? scene->debugText() : std::string("no scene");
        text += "\nView scenes " + std::to_string(m_view ? (int)m_view->sceneCount() : 0)
              + " stack " + std::to_string(m_view ? (int)m_view->stackCount() : 0);

        std::vector<std::string> lines;
        std::string::size_type from = 0;
        for (;;) {
            const auto pos = text.find('\n', from);
            lines.push_back(text.substr(from, pos == std::string::npos ? pos : pos - from));
            if (pos == std::string::npos)
                break;
            from = pos + 1;
        }

        // 行数变了就改自身尺寸, 再按锚点重新贴边 (自布局只在**父**尺寸变化时被框架代劳)。
        const int h = kPad * 2 + (int)lines.size() * kLineH;
        if (width() != kWidth || height() != h) {
            resize(kWidth, h);
            if (JZSelfLayout* sl = selfLayout())
                sl->update();
        }

        JZPainter p(this);
        p.fillRect(0, 0, kWidth, h, JZColor(6, 10, 18, 190));
        p.setPen(JZPen(JZColor(70, 110, 160), 1));
        p.drawRect(0, 0, kWidth, h);
        JZFont font(13);
        p.setFont(font);
        p.setPen(JZPen(JZColor(190, 225, 255)));
        for (size_t i = 0; i < lines.size(); ++i)
            p.drawText(kPad, kPad + (int)i * kLineH, lines[i].c_str());
    }

private:
    static const int kWidth = 270;
    static const int kPad = 10;
    static const int kLineH = 18;

    JZGameView* m_view = nullptr;
};

} // namespace

JZGameView::JZGameView(JZWidget* parent)
    : JZWidget(parent)
{
    m_debugPanel = new DebugPanel(this, this);
}

JZGameView::~JZGameView()
{
    // 页面是控件树的子控件, 控件树析构时也会删; 但这里先走一遍 exit() 让场景收尾。
    // 不用 deleteLater: 析构之后没有事件循环再派发它。
    for (JZGameScene* s : m_scenes) {
        s->pause();          // 停逻辑 + 渲染两个定时器
        delete s;
    }
    m_scenes.clear();
    m_stack.clear();
    m_shown.clear();
    m_current = -1;
    m_debugPanel = nullptr;   // 随控件树一起回收
}

// ---- 转发到当前场景 ----
void JZGameView::startLoop()
{
    if (JZGameScene* s = currentScene())
        s->startLoop();
}

void JZGameView::setLogicInterval(int ms)
{
    if (JZGameScene* s = currentScene())
        s->setLogicInterval(ms);
}

int JZGameView::logicInterval() const
{
    return currentScene() ? currentScene()->logicInterval() : 16;
}

void JZGameView::setMaxCatchUp(int frames)
{
    if (JZGameScene* s = currentScene())
        s->setMaxCatchUp(frames);
}

int JZGameView::maxCatchUp() const
{
    return currentScene() ? currentScene()->maxCatchUp() : 30;
}

void JZGameView::setMaxFramesPerWake(int frames)
{
    if (JZGameScene* s = currentScene())
        s->setMaxFramesPerWake(frames);
}

int JZGameView::maxFramesPerWake() const
{
    return currentScene() ? currentScene()->maxFramesPerWake() : 4;
}

void JZGameView::setRenderInterval(int ms)
{
    if (JZGameScene* s = currentScene())
        s->setRenderInterval(ms);
}

int JZGameView::renderInterval() const
{
    return currentScene() ? currentScene()->renderInterval() : 0;
}

void JZGameView::setVSyncEnabled(bool enabled)
{
    if (JZWindow* w = window())
        if (JZDisplayDevice* dev = w->device())
            dev->setVSyncEnabled(enabled);
}

void JZGameView::restartLogic()
{
    if (JZGameScene* s = currentScene())
        s->restartLogic();
}

void JZGameView::stopLogic()
{
    if (JZGameScene* s = currentScene())
        s->stopLogic();
}

bool JZGameView::logicActive() const
{
    JZGameScene* s = currentScene();
    return s && s->logicActive();
}

const std::string& JZGameView::errorMessage() const
{
    static const std::string empty;
    JZGameScene* s = currentScene();
    return s ? s->errorMessage() : empty;
}

double JZGameView::animTime() const
{
    return currentScene() ? currentScene()->animTime() : 0.0;
}

double JZGameView::animDelta() const
{
    return currentScene() ? currentScene()->animDelta() : 0.0;
}

float JZGameView::fps() const
{
    return currentScene() ? currentScene()->fps() : 0.0f;
}

float JZGameView::peakFps() const
{
    return currentScene() ? currentScene()->peakFps() : 0.0f;
}

// ---- Debug overlay ----
void JZGameView::setDebugOverlayEnabled(bool on)
{
    if (!m_debugPanel)
        return;
    if (on)
        m_debugPanel->raise();      // 面板必须压在场景之上 (新场景入栈后顺序会变)
    m_debugPanel->setVisible(on);
    m_debugPanel->update();
}

bool JZGameView::debugOverlayEnabled() const
{
    return m_debugPanel && m_debugPanel->isVisible();
}

void JZGameView::setDebugOverlayAnchor(JZSelfLayout::Anchor anchor, int dx, int dy)
{
    if (!m_debugPanel)
        return;
    if (JZSelfLayout* sl = m_debugPanel->selfLayout())
        sl->setAnchor(anchor, dx, dy);   // 内部会 update() 立即重摆
}

// ---- 场景页 ----
void JZGameView::showScene(JZGameScene* scene)
{
    if (!scene)
        return;
    if (scene->parentWidget() != this)
        scene->setParentWidget(this);     // view() 就是从这里拿的
    scene->setGeometry(0, 0, width(), height());
    scene->setVisible(true);

    const bool first = m_shown.insert(scene).second;
    scene->onShow();                  // 每次显示都通知 (先让场景准备, 再开表)
    if (first)
        scene->startLoop();           // 首次显示: 直接开跑
    else
        scene->resume();              // 再次显示: 恢复 pause 前的循环状态

    if (m_debugPanel)
        m_debugPanel->raise();        // 新页面可能盖住面板, 重新提上来
    if (JZWindow* w = window()) {
        if (!w->focusWidget())
            setFocus();
    }
}

void JZGameView::hideScene(JZGameScene* scene)
{
    if (!scene)
        return;
    const bool wasVisible = scene->isVisible();
    scene->pause();                   // 记住循环状态, 不销毁
    scene->setVisible(false);
    if (wasVisible)
        scene->onHide();              // 只在"可见 -> 隐藏"时通知, 重复 hide 不重发
}

void JZGameView::removeFromStack(JZGameScene* scene)
{
    m_stack.erase(std::remove(m_stack.begin(), m_stack.end(), scene), m_stack.end());
}

void JZGameView::addScene(JZGameScene* scene)
{
    if (!scene || indexOfScene(scene) >= 0)
        return;                   // 空指针 / 重复注册: 失败, 不复制

    if (scene->parentWidget() != this)
        scene->setParentWidget(this);
    scene->setGeometry(0, 0, width(), height());
    scene->setVisible(false);     // 只登记, 不自动显示
    m_scenes.push_back(scene);
    update();
}

int JZGameView::stackIndexOf(JZGameScene* scene) const
{
    for (size_t i = 0; i < m_stack.size(); ++i) {
        if (m_stack[i] == scene)
            return (int)i;
    }
    return -1;
}

void JZGameView::dropStackTop(bool force)
{
    if (m_stack.empty() || (!force && m_stack.size() <= 1))
        return;

    JZGameScene* top = m_stack.back();
    m_stack.pop_back();

    if (top == currentScene()) {
        hideScene(top);           // 停表 + 隐藏 + onHide
        m_current = -1;
    } else if (top->isVisible()) {
        hideScene(top);           // 防御: 不在显示位置却还可见, 也按正常隐藏处理
    }

    top->pause();                 // 幂等: 保证被弹掉的页一定停表
    if (top->retainOnPop())
        return;                   // 常驻: 留在页表, 等 removeScene/View 析构

    const int index = indexOfScene(top);
    if (index >= 0) {
        m_scenes.erase(m_scenes.begin() + index);
        if (m_current > index)
            --m_current;
    }
    m_shown.erase(top);
    top->deleteLater();
}

void JZGameView::pushScene(JZGameScene* scene)
{
    if (!scene)
        return;
    if (indexOfScene(scene) < 0)
        addScene(scene);          // 先 new 后 push 也接住
    if (indexOfScene(scene) < 0)
        return;

    // 已在返回栈里: 不允许 push (不复制、不重排); 用 switchTo 回到它。
    if (stackIndexOf(scene) >= 0)
        return;

    m_stack.push_back(scene);

    JZGameScene* cur = currentScene();
    if (cur == scene) {           // 已注册但不在栈, 且刚好是当前页: 只补栈
        if (m_debugPanel)
            m_debugPanel->raise();
        update();
        return;
    }

    if (cur)
        hideScene(cur);
    m_current = indexOfScene(scene);
    showScene(scene);
    update();
}

void JZGameView::popScene()
{
    if (m_stack.size() <= 1)
        return;                   // 栈底: 没有上一页可回

    dropStackTop(false);          // 按 retainOnPop 决定保留/销毁
    while (!m_stack.empty() && indexOfScene(m_stack.back()) < 0)
        m_stack.pop_back();       // 防御: 清掉页表里已不存在的残留

    if (m_stack.empty()) {
        m_current = -1;
        update();
        return;
    }

    JZGameScene* next = m_stack.back();
    JZGameScene* cur = currentScene();
    if (cur && cur != next)
        hideScene(cur);
    m_current = indexOfScene(next);
    showScene(next);
    update();
}

void JZGameView::switchTo(int index)
{
    if (index < 0 || index >= (int)m_scenes.size())
        return;
    switchTo(m_scenes[index]);
}

void JZGameView::switchTo(JZGameScene* scene)
{
    if (!scene)
        return;
    if (indexOfScene(scene) < 0)
        addScene(scene);          // 不存在: 先登记, 后面再 push
    if (indexOfScene(scene) < 0)
        return;

    const int stackIndex = stackIndexOf(scene);
    if (stackIndex >= 0) {
        // 已在返回栈: 连续 pop 到它 (中间页按 retainOnPop 规则处理)
        while ((int)m_stack.size() > stackIndex + 1)
            dropStackTop(true);

        if (currentScene() != scene) {
            JZGameScene* cur = currentScene();
            if (cur)
                hideScene(cur);
            m_current = indexOfScene(scene);
            showScene(scene);
        }
        update();
        return;
    }

    // 不在返回栈: 先 pop 当前栈顶, 再 push 目标。
    // 目标若刚好是当前页 (历史状态), 直接补栈, 不能先把它删掉。
    if (currentScene() == scene) {
        pushScene(scene);
        return;
    }
    if (!m_stack.empty())
        dropStackTop(true);       // switchTo 是替换语义, 栈底也要能弹
    pushScene(scene);
}

void JZGameView::removeScene(JZGameScene* scene)
{
    const int index = indexOfScene(scene);
    if (index >= 0)
        removeScene(index);
}

void JZGameView::removeScene(int index)
{
    if (index < 0 || index >= (int)m_scenes.size())
        return;

    JZGameScene* old = m_scenes[index];
    const bool wasCurrent = (index == m_current);

    m_scenes.erase(m_scenes.begin() + index);
    removeFromStack(old);
    m_shown.erase(old);

    if (old->isVisible())
        old->onHide();
    old->pause();
    old->setVisible(false);

    if (wasCurrent) {
        m_current = -1;
        JZGameScene* next = nullptr;
        // 返回栈顶可能已被删, 清掉残留后取最近的存活页
        while (!m_stack.empty()) {
            JZGameScene* top = m_stack.back();
            if (indexOfScene(top) >= 0) {
                next = top;
                break;
            }
            m_stack.pop_back();
        }
        if (!next && !m_scenes.empty()) {
            const int ni = std::min(index, (int)m_scenes.size() - 1);
            next = m_scenes[ni];
            m_stack.push_back(next);
        }
        if (next) {
            m_current = indexOfScene(next);
            showScene(next);
        }
    } else if (index < m_current) {
        --m_current;
    }

    // 延迟删除: removeScene 可能在场景自己的 update/定时器回调里被调用。
    old->deleteLater();
    update();
}

void JZGameView::replaceScene(JZGameScene* scene)
{
    if (!scene || scene == currentScene())
        return;

    addScene(scene);              // 已注册则忽略
    if (indexOfScene(scene) < 0)
        return;

    JZGameScene* old = currentScene();

    // 目标已经在返回栈里: 等价于 popTo(目标), 不重复压栈。
    if (stackIndexOf(scene) >= 0) {
        switchTo(scene);
        // replace 语义要求旧当前页真正销毁 (常驻页可能只是被 switchTo 隐藏)。
        if (old && old != scene && indexOfScene(old) >= 0)
            removeScene(old);
        return;
    }

    if (!m_stack.empty())
        dropStackTop(true);       // 替换当前页: 连栈底也允许弹
    pushScene(scene);

    // old 若是常驻页, dropStackTop 只隐藏; replace 语义要求真正销毁它。
    if (old && old != scene && indexOfScene(old) >= 0)
        removeScene(old);
}

void JZGameView::clearScenes()
{
    for (JZGameScene* s : m_scenes) {
        if (s->isVisible())
            s->onHide();
        s->pause();
        s->setVisible(false);
        s->deleteLater();
    }
    m_scenes.clear();
    m_stack.clear();
    m_shown.clear();
    m_current = -1;
    update();
}

JZGameScene* JZGameView::currentScene() const
{
    if (m_current < 0 || m_current >= (int)m_scenes.size())
        return nullptr;
    return m_scenes[m_current];
}

JZGameScene* JZGameView::scene(int index) const
{
    if (index < 0 || index >= (int)m_scenes.size())
        return nullptr;
    return m_scenes[index];
}

int JZGameView::indexOfScene(JZGameScene* scene) const
{
    for (size_t i = 0; i < m_scenes.size(); ++i) {
        if (m_scenes[i] == scene)
            return (int)i;
    }
    return -1;
}

// ---- 输入 ----
bool JZGameView::isKeyDown(uint32_t key) const
{
    return m_keys.count(key) > 0;
}

bool JZGameView::justPressed(uint32_t key) const
{
    return m_keys.count(key) > 0 && m_prevKeys.count(key) == 0;
}

bool JZGameView::justReleased(uint32_t key) const
{
    return m_keys.count(key) == 0 && m_prevKeys.count(key) > 0;
}

// ---- 事件 ----
void JZGameView::showEvent(JZShowEvent* event)
{
    JZWidget::showEvent(event);
    resetGame();          // 此时 width()/height() 已就绪
    setFocus();
    // 循环由场景自己显式 startLoop() 启动。
}

void JZGameView::resizeEvent(JZResizeEvent* event)
{
    JZWidget::resizeEvent(event);
    for (JZGameScene* s : m_scenes)
        s->setGeometry(0, 0, width(), height());
    update();
}

void JZGameView::keyPressEvent(JZKeyEvent* event)
{
    m_keys.insert(event->key());
    event->accept();
}

void JZGameView::keyReleaseEvent(JZKeyEvent* event)
{
    m_keys.erase(event->key());
    event->accept();
}

void JZGameView::focusOutEvent(JZEvent* event)
{
    m_keys.clear();
    m_prevKeys.clear();
    JZWidget::focusOutEvent(event);
}
