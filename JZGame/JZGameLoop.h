#ifndef JZ_GAME_LOOP_H_
#define JZ_GAME_LOOP_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZFixedTimer.h"
#include "JZTimer.h"

#include <chrono>
#include <functional>

// ============================================================================
// JZGameLoop: JZGame 的统一主循环 (固定步逻辑 + 可变帧率渲染)。
//
// 之前这套"两个 timer + 首帧延迟启动 + 落后恢复"写在 JZGameView 里, 而"首帧要等
// 资源初始化完再启动, 否则 JZFixedTimer 会把启动成本当落后补帧"这种坑, 又被每个
// 具体游戏在 showEvent/renderGame 里各修一遍。现在全部收在这里:
//   * JZGameView::showEvent       -> start()
//   * JZGameView::paintEvent 末尾 -> notifyPainted()
//   * 玩法层只提供 step/render/fallBehind 三个回调。
//
// 首帧发布后再用 singleShot(0) 启动: paint 内部直接 start 不行 —— painter 析构/呈现
// 还会占一段时间, 期间 timer 线程已经攒了一堆 tick, 一启动就补帧连发(实测开局卡一下)。
// ============================================================================
class JZGAME_API JZGameLoop
{
public:
    explicit JZGameLoop(JZObject* owner);
    ~JZGameLoop();

    JZ_DISABLE_COPY(JZGameLoop)

    void setStepCallback(std::function<void()> cb) { m_onStep = std::move(cb); }
    void setRenderCallback(std::function<void()> cb) { m_onRender = std::move(cb); }
    void setFallBehindCallback(std::function<void(int)> cb) { m_onFallBehind = std::move(cb); }

    void setLogicInterval(int ms);
    int logicInterval() const { return m_logicMs; }
    void setMaxCatchUp(int frames);
    int maxCatchUp() const { return m_maxCatchUp; }
    void setRenderInterval(int ms);
    int renderInterval() const { return m_renderMs; }

    // showEvent 调: 进入"等首帧"状态, 不立刻启动 timer。
    void start();
    // hide/析构调: 停掉所有 timer, 取消待启动。
    void stop();
    // 手动重开 / 落后恢复: 只重起逻辑 timer (不清渲染 timer)。
    void restartLogic();
    void stopLogic();
    bool logicActive() const;

    // paintEvent 末尾调: 首帧真正提交完成后, 下一轮事件循环再启动 timer。
    void notifyPainted();

    // 动画时钟与帧率 (渲染期推进, 与固定逻辑步解耦)。
    double animTime() const { return m_animT; }
    double animDelta() const { return m_animDt; }
    float fps() const { return m_fps; }
    float peakFps() const { return m_peakFps; }

private:
    void onLogicTick();
    void onRenderTick();
    void onLogicError(int missed);
    void beginTimers();

    JZObject* m_owner = nullptr;
    JZFixedTimer* m_logic = nullptr;
    JZTimer* m_render = nullptr;

    int m_logicMs = 16;
    int m_maxCatchUp = 30;
    int m_renderMs = 0;

    bool m_waitFirstPaint = false;
    bool m_startScheduled = false;

    std::function<void()> m_onStep;
    std::function<void()> m_onRender;
    std::function<void(int)> m_onFallBehind;

    double m_animT = 0.0;
    double m_animDt = 0.0;
    float m_fps = 0.0f;
    float m_peakFps = 0.0f;
    std::chrono::steady_clock::time_point m_lastFpsTick;
    std::chrono::steady_clock::time_point m_animTick;
};

#endif // !JZ_GAME_LOOP_H_
