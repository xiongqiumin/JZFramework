#include "JZGameScene.h"
#include "JZGameView.h"
#include "JZFixedTimer.h"
#include "JZPhysics.h"
#include "JZTimer.h"
#include "JZPainter.h"
#include "JZDebug.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {

void hashU64(uint64_t& hash, uint64_t value)
{
    hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
}

} // namespace

JZGameScene::JZGameScene(JZWidget* parent)
    : JZWidget(parent), sigError(this)
{
    // 每个场景自己持有循环; timer 挂给场景控件, 析构只负责停表。
    m_logic = new JZFixedTimer(this);
    m_render = new JZTimer(this);
    connect(&m_logic->sigTimeout, this, [this]() { onLogicTick(); });
    connect(&m_logic->sigError,   this, [this](int missed) { onLogicError(missed); });
    connect(&m_render->sigTimeout, this, [this]() { onRenderTick(); });

    m_layers.emplace_back(new JZSpriteLayer());   // 默认层
}

JZGameScene::~JZGameScene()
{
    stopLoop();
}

// ---- 主循环 ----
void JZGameScene::setLogicInterval(int ms)
{
    m_logicMs = ms > 0 ? ms : 16;
    if (m_logic && m_logic->isActive()) {
        m_logic->stop();
        m_logic->start(m_logicMs, m_maxCatchUp);
    }
}

void JZGameScene::setMaxCatchUp(int frames)
{
    m_maxCatchUp = frames > 0 ? frames : 1;
}

void JZGameScene::setLogicFastMode(bool on)
{
    if (m_logic)
        m_logic->setFastMode(on);
}

bool JZGameScene::logicFastMode() const
{
    return m_logic && m_logic->fastMode();
}

void JZGameScene::setMaxFramesPerWake(int frames)
{
    if (m_logic)
        m_logic->setMaxFramesPerWake(frames);
}

int JZGameScene::maxFramesPerWake() const
{
    return m_logic ? m_logic->maxFramesPerWake() : 4;
}

void JZGameScene::setRenderInterval(int ms)
{
    m_renderMs = ms >= 0 ? ms : 0;
    // 运行期改间隔必须 stop -> start: JZTimer::start() 在已启动时只会告警后返回。
    if (m_render && m_render->isActive()) {
        m_render->stop();
        m_render->start(m_renderMs);
    }
}

void JZGameScene::startLoop()
{
    m_resumeLogic = m_resumeRender = false;   // 显式启动: 出栈再入栈不重复恢复
    m_paused = false;                          // 同上: 显式启动 = 已不在暂停态
    stopLoop();
    if (!m_logic || !m_render)
        return;
    m_animTick = m_lastFpsTick = std::chrono::steady_clock::now();
    m_fps = m_peakFps = 0.0f;   // 重新计时: 不让上一次运行的峰值跟着走到这一次
    m_logic->start(m_logicMs, m_maxCatchUp);
    m_render->start(m_renderMs);
}

void JZGameScene::pause()
{
    if (m_paused)
        return;              // 同一页会被 pause 两次 (hideScene 一次 + dropStackTop 一次)
    m_paused = true;
    m_resumeLogic = logicActive();
    m_resumeRender = m_render && m_render->isActive();
    stopLoop();
}

void JZGameScene::resume()
{
    if (!m_paused)
        return;              // 没被 pause 过 (例如 addScene 后直接显示)
    m_paused = false;

    const bool logic = m_resumeLogic;
    const bool render = m_resumeRender;
    m_resumeLogic = m_resumeRender = false;
    m_animTick = m_lastFpsTick = std::chrono::steady_clock::now();

    if (!logic && !render)
        return;              // pause 时本来就没在跑: 不擅自开循环
    if (logic && render) {
        startLoop();
        return;
    }
    // 只恢复 pause() 前真正在跑的那一个: 用户 stopLogic()/落后停机不该被出栈复活。
    if (logic && m_logic)
        m_logic->start(logicInterval(), maxCatchUp());
    if (render && m_render)
        m_render->start(renderInterval());
}

JZGameView* JZGameScene::view() const
{
    // 父控件就是宿主视图 (addScene/showScene 保证)。dynamic_cast 兜住"挂错地方"的误用,
    // 返回 nullptr 而不是野指针。
    return dynamic_cast<JZGameView*>(parentWidget());
}

void JZGameScene::stopLoop()
{
    if (m_logic)  m_logic->stop();
    if (m_render) m_render->stop();
}

void JZGameScene::restartLogic()
{
    m_errMsg.clear();
    if (!m_logic)
        return;
    m_logic->stop();
    m_logic->start(m_logicMs, m_maxCatchUp);
}

void JZGameScene::stopLogic()
{
    if (m_logic)
        m_logic->stop();
}

bool JZGameScene::logicActive() const
{
    return m_logic && m_logic->isActive();
}

JZPhysicsWorld* JZGameScene::physics()
{
    if (!m_physics)
        m_physics.reset(new JZPhysicsWorld());
    return m_physics.get();
}

void JZGameScene::onLogicTick()
{
    // 外部帧驱动 (JZFrameSync::setTarget): JZFixedTimer 继续作本地时钟, 逻辑只由回包推进。
    if (m_frameDriven)
        return;

    const double dt = logicInterval() / 1000.0;
    update(dt);
    // 物理在玩法之后推进: 玩法在 update 里给速度/意图, 物理负责把它们变成位移。
    if (m_physics && m_physicsAuto) {
        m_physics->step(dt);
        onPhysicsStep(dt);
    }
    // 输入边沿在逻辑步末快照: 场景自己那份 (查询用) + View 的镜像 (宿主查询用)。
    snapshotKeys();
    if (JZGameView* v = view())
        v->snapshotKeys();
    m_mousePrevButtons = m_mouseButtons;
}

void JZGameScene::onRenderTick()
{
    const auto now = std::chrono::steady_clock::now();
    m_animDt = std::chrono::duration<double>(now - m_animTick).count();
    m_animTick = now;
    m_animT += m_animDt;

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastFpsTick).count();
    m_lastFpsTick = now;
    // 太短的间隔 (启动/恢复循环后的头几拍, 或 0ms 渲染间隔) 会算出 1000fps 的假峰值, 丢掉。
    if (ms >= 4) {
        const float f = 1000.0f / (float)ms;
        m_fps = m_fps == 0 ? f : (m_fps * 0.9f + f * 0.1f);
        if (f > m_peakFps)
            m_peakFps = f;
    }

    update();   // JZWidget::update() 刷新请求
}

void JZGameScene::onLogicError(int missed)
{
    onFallBehind(missed);
}

// ---- JZFrameTarget: 场景只应用输入 + 推进一帧; 帧号/RNG/摘要在 JZFrameSync ----
void JZGameScene::onFrameStart(uint64_t frame, const std::vector<JZFrameCommand>& commands)
{
    onFrameBegin(frame, commands);
}

void JZGameScene::applyFrameCommand(const JZFrameCommand& cmd)
{
    onFrameCommand(cmd);   // 键鼠是本地事件, 不进回包; 这里只处理玩法命令
}

void JZGameScene::advanceFrame()
{
    const double dt = logicInterval() / 1000.0;
    update(dt);
    if (m_physics && m_physicsAuto) {
        m_physics->step(dt);
        onPhysicsStep(dt);
    }
    snapshotKeys();
    if (JZGameView* v = view())
        v->snapshotKeys();
    m_mousePrevButtons = m_mouseButtons;
    JZWidget::update();             // 无渲染定时器时也能看到新帧
}

void JZGameScene::onFrameFinish(uint64_t frame)
{
    onFrameEnd(frame);
}

uint64_t JZGameScene::frameStateHash(uint64_t seed) const
{
    uint64_t hash = seed;
    hashU64(hash, m_keys.size());
    for (uint32_t key : m_keys)
        hashU64(hash, key);
    hashU64(hash, m_mouseButtons);
    hashU64(hash, m_mouseScene.x());
    hashU64(hash, m_mouseScene.y());
    hashU64(hash, m_wheelDelta);
    hashU64(hash, m_layers.size());
    for (const auto& layer : m_layers)
        hashU64(hash, layer->size());
    collectStateHash(hash);
    return hash;
}

void JZGameScene::setFrameDriven(bool on)
{
    m_frameDriven = on;
}

void JZGameScene::onFallBehind(int missed)
{
    jzWarning() << "JZGameScene logic fell too far behind (" << missed
                << " frames missed), stopping game";
    stopLogic();
    m_errMsg = "逻辑落后过多, 已停止 (落后 " + std::to_string(missed) + " 帧)";
    update();
    // 上报给宿主 (JZGameView 默认压一个报错页到栈顶, 倒计时后退出)。
    // 先停表再发: 槽里可能立刻显示别的页, 不能让这条已经跑崩的循环还活着。
    sigError.emit(m_errMsg);
}

std::string JZGameScene::debugText() const
{
    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "FPS %.0f  peak %.0f\nLogic %dms  catchUp %d\nLayers %zu",
                  m_fps, m_peakFps, m_logicMs, m_maxCatchUp, m_layers.size());
    return buf;
}

// ---- 输入 (键盘: 本场景自己记, 见头文件说明) ----
bool JZGameScene::isKeyDown(uint32_t key) const
{
    return m_keys.count(key) > 0;
}

void JZGameScene::keyPressEvent(JZKeyEvent* event)
{
    m_keys.insert(event->key());
    m_pressed.insert(event->key());      // 锁存: 下一步 update() 里 justPressed 必为真
    JZWidget::keyPressEvent(event);      // 基类不 accept -> 继续冒泡给 View/宿主
}

void JZGameScene::keyReleaseEvent(JZKeyEvent* event)
{
    m_keys.erase(event->key());
    m_released.insert(event->key());
    JZWidget::keyReleaseEvent(event);
}

void JZGameScene::focusOutEvent(JZEvent* event)
{
    JZWidget::focusOutEvent(event);
    // 失焦 = 收不到松开事件, 不清就会永远显示"按着"
    m_keys.clear();
    m_pressed.clear();
    m_released.clear();
}

// ---- 精灵层 ----
JZSpriteLayer& JZGameScene::addLayer()
{
    m_layers.emplace_back(new JZSpriteLayer());
    return *m_layers.back();
}

// ---- 相机 ----
void JZGameScene::followCamera(double targetX, double targetY)
{
    if (JZGameView* v = view())
        m_camera.follow(targetX, targetY, v->logicInterval() / 1000.0);
    else
        m_camera.snapTo(targetX, targetY);
}

JZRectF JZGameScene::visibleWorld() const
{
    return m_camera.visibleRect();
}

bool JZGameScene::isWorldVisible(const JZRectF& worldBody, double pad) const
{
    return m_camera.isVisible(worldBody, pad);
}

// ---- 鼠标 (场景坐标) ----
JZSceneMouseEvent JZGameScene::buildSceneMouseEvent(JZMouseEvent* event)
{
    JZSceneMouseEvent se;
    if (!event)
        return se;

    se.screenPos = event->localPos();
    se.scenePos = screenToScene(se.screenPos);
    se.lastScreenPos = m_mouseScreen;
    se.lastScenePos = m_mouseScene;
    se.button = (int)event->button();
    se.wheelDelta = event->wheelDelta();
    se.modifiers = event->modifiers();
    se.source = event;

    m_mouseScreen = se.screenPos;
    m_mouseScene = se.scenePos;

    const int btn = se.button;
    const uint32_t bit = (btn > 0 && btn <= 3) ? (1u << btn) : 0u;
    switch (event->mouseType()) {
    case JZMouseEvent::Press:   m_mouseButtons |= bit; break;
    case JZMouseEvent::Release: m_mouseButtons &= ~bit; break;
    case JZMouseEvent::Wheel:   m_wheelDelta += se.wheelDelta; break;
    default: break;
    }
    se.buttons = m_mouseButtons;
    return se;
}

void JZGameScene::sceneMousePressEvent(JZSceneMouseEvent*) {}
void JZGameScene::sceneMouseMoveEvent(JZSceneMouseEvent*) {}
void JZGameScene::sceneMouseReleaseEvent(JZSceneMouseEvent*) {}
void JZGameScene::sceneWheelEvent(JZSceneMouseEvent*) {}

void JZGameScene::mousePressEvent(JZMouseEvent* event)
{
    JZSceneMouseEvent se = buildSceneMouseEvent(event);
    sceneMousePressEvent(&se);
}

void JZGameScene::mouseMoveEvent(JZMouseEvent* event)
{
    JZSceneMouseEvent se = buildSceneMouseEvent(event);
    sceneMouseMoveEvent(&se);
}

void JZGameScene::mouseReleaseEvent(JZMouseEvent* event)
{
    JZSceneMouseEvent se = buildSceneMouseEvent(event);
    sceneMouseReleaseEvent(&se);
}

void JZGameScene::wheelEvent(JZMouseEvent* event)
{
    JZSceneMouseEvent se = buildSceneMouseEvent(event);
    sceneWheelEvent(&se);
}

bool JZGameScene::mouseDown(int button) const
{
    if (button <= 0 || button > 3)
        return false;
    return (m_mouseButtons & (1u << button)) != 0;
}

bool JZGameScene::mouseJustPressed(int button) const
{
    if (button <= 0 || button > 3)
        return false;
    const uint32_t bit = 1u << button;
    return (m_mouseButtons & bit) != 0 && (m_mousePrevButtons & bit) == 0;
}

bool JZGameScene::mouseJustReleased(int button) const
{
    if (button <= 0 || button > 3)
        return false;
    const uint32_t bit = 1u << button;
    return (m_mouseButtons & bit) == 0 && (m_mousePrevButtons & bit) != 0;
}

int JZGameScene::takeWheelDelta()
{
    const int d = m_wheelDelta;
    m_wheelDelta = 0;
    return d;
}

JZPoint JZGameScene::screenToScene(const JZPoint& p) const
{
    double wx = 0, wy = 0;
    m_camera.screenToWorld(p.x(), p.y(), wx, wy);
    return JZPoint(wx, wy);
}

JZPoint JZGameScene::sceneToScreen(const JZPoint& p) const
{
    double sx = 0, sy = 0;
    m_camera.worldToScreen(p.x(), p.y(), sx, sy);
    return JZPoint(sx, sy);
}

void JZGameScene::render(JZPainter* p)
{
    if (!p)
        return;

    // 视口用场景自己的客户区 (pushScene/resizeEvent 时已与 View 同步; 独立使用场景也成立)。
    const int vw = width();
    const int vh = height();
    if (vw > 0 && vh > 0)
        m_camera.setViewportSize(vw, vh);

    renderBackground(p);     // 屏幕坐标 (视差/天空/平铺地砖)

    // JZPainter 的 save/restore 不保存裁剪; 背景层若设过裁剪, 不重置会裁掉世界和 HUD。
    if (vw > 0 && vh > 0)
        p->setClip(JZRect(0, 0, vw, vh));

    // 相机常驻: 没显式定位过时它是恒等变换 (世界==屏幕), 所以这里无条件施加。
    p->save();
    m_camera.applyTo(p);
    renderWorld(p);          // 世界坐标 (默认按层顺序画)
    p->restore();

    if (vw > 0 && vh > 0)
        p->setClip(JZRect(0, 0, vw, vh));

    renderHud(p);            // 屏幕坐标
}

void JZGameScene::paintEvent(JZPainterEvent*)
{
    JZPainter p(this);
    render(&p);
}

void JZGameScene::resizeEvent(JZResizeEvent* event)
{
    JZWidget::resizeEvent(event);
    // 相机视口跟着尺寸走: render() 里也会同步一次, 但鼠标坐标换算发生在绘制之前
    // (或根本没绘制过), 所以这里必须先喂。
    if (width() > 0 && height() > 0)
        m_camera.setViewportSize(width(), height());
}
