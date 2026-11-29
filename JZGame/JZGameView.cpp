#include "JZGameView.h"
#include "JZDebug.h"

JZGameView::JZGameView(JZWidget* parent)
    : JZWidget(parent), m_loop(this)
{
    // 主循环统一在 JZGameLoop; 这里只把三个时点接到玩法钩子。
    m_loop.setStepCallback([this]() {
        stepGame();
        // 边界快照放在逻辑步末尾: 一步内连按/连放只产生一次边沿; 补帧时后续步不重复触发。
        m_prevKeys = m_keys;
    });
    m_loop.setRenderCallback([this]() { update(); });
    m_loop.setFallBehindCallback([this](int missed) { onFallBehind(missed); });
}

JZGameView::~JZGameView() = default;

// ---- 主循环参数转发 ----
void JZGameView::setLogicInterval(int ms) { m_loop.setLogicInterval(ms); }
int  JZGameView::logicInterval() const { return m_loop.logicInterval(); }
void JZGameView::setMaxCatchUp(int frames) { m_loop.setMaxCatchUp(frames); }
int  JZGameView::maxCatchUp() const { return m_loop.maxCatchUp(); }
void JZGameView::setRenderInterval(int ms) { m_loop.setRenderInterval(ms); }
int  JZGameView::renderInterval() const { return m_loop.renderInterval(); }

void JZGameView::restartLogic()
{
    m_errMsg.clear();
    m_loop.restartLogic();
}

void JZGameView::stopLogic()
{
    m_loop.stopLogic();
}

bool JZGameView::logicActive() const
{
    return m_loop.logicActive();
}

const std::string& JZGameView::errorMessage() const
{
    return m_errMsg;
}

// ---- 场景栈 ----
void JZGameView::pushScene(std::shared_ptr<JZGameScene> scene)
{
    if (!scene)
        return;
    if (!m_scenes.empty())
        m_scenes.back()->exit();
    m_scenes.push_back(scene);
    scene->enter(this);
}

void JZGameView::popScene()
{
    if (m_scenes.empty())
        return;
    m_scenes.back()->exit();
    m_scenes.pop_back();
    if (!m_scenes.empty())
        m_scenes.back()->enter(this);
}

void JZGameView::replaceScene(std::shared_ptr<JZGameScene> scene)
{
    if (!scene)
        return;
    while (!m_scenes.empty())
        popScene();
    pushScene(scene);
}

void JZGameView::clearScenes()
{
    while (!m_scenes.empty())
        popScene();
}

JZGameScene* JZGameView::currentScene() const
{
    return m_scenes.empty() ? nullptr : m_scenes.back().get();
}

void JZGameView::stepGame()
{
    if (JZGameScene* s = currentScene())
        s->step(logicInterval() / 1000.0);
}

void JZGameView::renderGame(JZPainter* p)
{
    if (JZGameScene* s = currentScene())
        s->render(p);
}

double JZGameView::animTime() const { return m_loop.animTime(); }
double JZGameView::animDelta() const { return m_loop.animDelta(); }
float JZGameView::fps() const { return m_loop.fps(); }
float JZGameView::peakFps() const { return m_loop.peakFps(); }

// ---- 键盘 ----
bool JZGameView::isKeyDown(uint32_t key) const
{
    return m_keys.count(key) > 0;
}

const std::set<uint32_t>& JZGameView::keysDown() const
{
    return m_keys;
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
    m_loop.start();       // 首帧画完再真正启动 timer, 由 JZGameLoop 负责
}

void JZGameView::paintEvent(JZPainterEvent* event)
{
    (void)event;
    {
        JZPainter painter(this);
        renderGame(&painter);
    }
    // painter 析构后再通知: 首帧呈现的开销不会变成 JZFixedTimer 的"落后"。
    m_loop.notifyPainted();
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
    // 按住键切走窗口时收不到 keyRelease, 不清就会"卡住" (尤其方向键/跳)。
    m_keys.clear();
    m_prevKeys.clear();
    JZWidget::focusOutEvent(event);
}

// ---- 落后过多 ----
void JZGameView::onFallBehind(int missed)
{
    jzWarning() << "JZGameView logic fell too far behind (" << missed
                << " frames missed), stopping game";
    stopLogic();
    m_errMsg = "logic fell too far behind (" + std::to_string(missed) + " frames missed)";
    update();
}
