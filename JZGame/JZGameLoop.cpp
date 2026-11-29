#include "JZGameLoop.h"

JZGameLoop::JZGameLoop(JZObject* owner)
    : m_owner(owner)
{
    // timer 挂给 owner (JZGameView): 生命周期跟着窗口走, 本类析构只负责停表。
    m_logic = new JZFixedTimer(owner);
    m_render = new JZTimer(owner);

    connect(&m_logic->sigTimeout, owner, [this]() { onLogicTick(); });
    connect(&m_logic->sigError,   owner, [this](int missed) { onLogicError(missed); });
    connect(&m_render->sigTimeout, owner, [this]() { onRenderTick(); });
}

JZGameLoop::~JZGameLoop()
{
    stop();
}

void JZGameLoop::setLogicInterval(int ms)
{
    m_logicMs = ms > 0 ? ms : 16;
    if (m_logic && m_logic->isActive()) {
        m_logic->stop();
        m_logic->start(m_logicMs, m_maxCatchUp);
    }
}

void JZGameLoop::setMaxCatchUp(int frames)
{
    m_maxCatchUp = frames > 0 ? frames : 1;
}

void JZGameLoop::setRenderInterval(int ms)
{
    m_renderMs = ms >= 0 ? ms : 0;
    if (m_render && m_render->isActive())
        m_render->start(m_renderMs);
}

void JZGameLoop::start()
{
    stop();
    m_waitFirstPaint = true;
}

void JZGameLoop::stop()
{
    m_waitFirstPaint = false;
    m_startScheduled = false;
    if (m_logic)  m_logic->stop();
    if (m_render) m_render->stop();
}

void JZGameLoop::restartLogic()
{
    if (!m_logic)
        return;
    m_logic->stop();
    m_logic->start(m_logicMs, m_maxCatchUp);
}

void JZGameLoop::stopLogic()
{
    if (m_logic)
        m_logic->stop();
}

bool JZGameLoop::logicActive() const
{
    return m_logic && m_logic->isActive();
}

void JZGameLoop::notifyPainted()
{
    if (!m_waitFirstPaint || m_startScheduled || !m_owner)
        return;
    m_startScheduled = true;
    // 必须等 paint 完全结束 (painter 析构/呈现) 再启动, 否则这段耗时会被 JZFixedTimer
    // 当成落后, 一启动就补帧连发。singleShot 带 owner, owner 没了就不会回调。
    JZTimer::singleShot(0, m_owner, [this]() {
        m_startScheduled = false;
        if (!m_waitFirstPaint)
            return;
        m_waitFirstPaint = false;
        m_animTick = m_lastFpsTick = std::chrono::steady_clock::now();
        m_logic->start(m_logicMs, m_maxCatchUp);
        m_render->start(m_renderMs);
    });
}

void JZGameLoop::onLogicTick()
{
    if (m_onStep)
        m_onStep();
}

void JZGameLoop::onRenderTick()
{
    const auto now = std::chrono::steady_clock::now();
    m_animDt = std::chrono::duration<double>(now - m_animTick).count();
    m_animTick = now;
    m_animT += m_animDt;

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastFpsTick).count();
    m_lastFpsTick = now;
    if (ms > 0) {
        const float f = 1000.0f / (float)ms;
        m_fps = m_fps == 0 ? f : (m_fps * 0.9f + f * 0.1f);
        if (f > m_peakFps)
            m_peakFps = f;
    }

    if (m_onRender)
        m_onRender();
}

void JZGameLoop::onLogicError(int missed)
{
    if (m_onFallBehind)
        m_onFallBehind(missed);
}
