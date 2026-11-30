#include "JZGameView.h"
#include "JZWindow.h"
#include "JZPainter.h"
#include "JZColor.h"
#include "JZFont.h"
#include "JZPen.h"

#include <string>
#include <vector>

namespace {

// View 级调试面板: 一个普通子控件, 靠 raise() 压在场景之上 (见 JZGameView::pushScene),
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
        text += "\nView scenes " + std::to_string(m_view ? (int)m_view->sceneCount() : 0);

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
    // 场景是控件树的子控件, 控件树析构时也会删; 但这里先走一遍 exit() 让场景收尾。
    // 不用 deleteLater: 析构之后没有事件循环再派发它。
    while (!m_scenes.empty()) {
        JZGameScene* s = m_scenes.back();
        m_scenes.pop_back();
        s->pause();          // 停逻辑 + 渲染两个定时器
        s->exit();
        delete s;
    }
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

// ---- 场景栈 ----
void JZGameView::pauseCurrent()
{
    if (m_scenes.empty())
        return;
    JZGameScene* top = m_scenes.back();
    top->pause();             // 先停表: 隐藏的场景不该再 tick (也不会再抢 snapshotKeys)
    top->exit();
    top->setVisible(false);
}

void JZGameView::resumeCurrent()
{
    if (m_scenes.empty())
        return;
    JZGameScene* top = m_scenes.back();
    top->setVisible(true);
    top->enter(this);
    top->resume();            // enter() 里已经 startLoop() 的场景不会被再重启一次
}

JZGameScene* JZGameView::detachTop()
{
    if (m_scenes.empty())
        return nullptr;

    JZGameScene* old = m_scenes.back();
    m_scenes.pop_back();
    old->pause();            // 停逻辑 + 渲染两个定时器
    old->exit();
    old->setVisible(false);
    // 延迟删除: popScene() 常常就在该场景自己的 update()/定时器回调里被调用,
    // 同步 delete 会把它脚下的 this 拆掉 (UAF)。留到事件循环末尾统一销毁。
    old->deleteLater();
    return old;
}

void JZGameView::pushScene(JZGameScene* scene)
{
    if (!scene)
        return;

    pauseCurrent();
    if (scene->parentWidget() != this)
        scene->setParentWidget(this);
    scene->setGeometry(0, 0, width(), height());
    scene->setVisible(true);
    m_scenes.push_back(scene);
    if (m_debugPanel)
        m_debugPanel->raise();   // 新场景追加在末尾(最上层), 面板要重新提到它上面
    scene->enter(this);          // 场景可在 enter() 里把焦点给自己的 HUD

    // 兜底: 旧场景隐藏时焦点已交还父链 (JZWidget::setVisible), 但若整个窗口此刻没有
    // 焦点控件, 就把键盘交给 View —— 否则场景收不到键。
    if (JZWindow* w = window()) {
        if (!w->focusWidget())
            setFocus();
    }
}

void JZGameView::popScene()
{
    if (!detachTop())
        return;
    resumeCurrent();
}

void JZGameView::replaceScene(JZGameScene* scene)
{
    if (!scene)
        return;
    if (!m_scenes.empty() && m_scenes.back() == scene)
        return;   // 别把即将接管的指针先摘掉
    while (detachTop()) {
    }
    pushScene(scene);
}

void JZGameView::clearScenes()
{
    while (detachTop()) {
    }
}

JZGameScene* JZGameView::currentScene() const
{
    return m_scenes.empty() ? nullptr : m_scenes.back();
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
