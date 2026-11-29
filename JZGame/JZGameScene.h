#ifndef JZ_GAME_SCENE_BASE_H_
#define JZ_GAME_SCENE_BASE_H_
#pragma once

#include "JZGameGlobal.h"

#include <functional>
#include <memory>

class JZGameView;
class JZPainter;

// ============================================================================
// JZGameScene: 一个可切换的游戏场景 (菜单 / 关卡 / 暂停...)。
//
// 场景由 JZGameView 以栈管理 (pushScene/popScene), 只有栈顶收到 step/render。
// 场景不拥有窗口, 只通过 view() 访问画布/相机/输入; 子控件(菜单按钮等)由场景
// 自己挂在 view 上, exit() 里隐藏, enter() 里恢复。
//
// 与 JZScene 的区别: JZScene 是"这一帧画什么"的精灵容器; JZGameScene 是
// "哪一屏玩法在跑"的状态。名字不同, 各管一层。
// ============================================================================
class JZGAME_API JZGameScene
{
public:
    virtual ~JZGameScene() = default;

    JZGameView* view() const { return m_view; }

    virtual void enter(JZGameView* view) { m_view = view; }
    virtual void exit() {}
    virtual void step(double dt) { (void)dt; }

    // 2D 三层钩子 (与 JZGameView2D 对应)。不分层也可以直接重写 render()。
    virtual void renderBackground(JZPainter* p) { (void)p; }
    virtual void renderWorld(JZPainter* p) { (void)p; }
    virtual void renderHud(JZPainter* p) { (void)p; }
    virtual void render(JZPainter* p)
    {
        renderBackground(p);
        renderWorld(p);
        renderHud(p);
    }

private:
    JZGameView* m_view = nullptr;
};

// 便捷场景: 用 lambda 拼一个场景, 适合 demo / 简单状态切换。
class JZGAME_API JZGameDelegateScene : public JZGameScene
{
public:
    std::function<void(JZGameView*)> onEnter;
    std::function<void()> onExit;
    std::function<void(double)> onStep;
    std::function<void(JZPainter*)> onRender;
    std::function<void(JZPainter*)> onRenderBackground;
    std::function<void(JZPainter*)> onRenderWorld;
    std::function<void(JZPainter*)> onRenderHud;

    void enter(JZGameView* view) override
    {
        JZGameScene::enter(view);
        if (onEnter) onEnter(view);
    }
    void exit() override { if (onExit) onExit(); }
    void step(double dt) override { if (onStep) onStep(dt); }
    void render(JZPainter* p) override
    {
        if (onRender) { onRender(p); return; }
        JZGameScene::render(p);
    }
    void renderBackground(JZPainter* p) override
    {
        if (onRenderBackground) onRenderBackground(p);
    }
    void renderWorld(JZPainter* p) override
    {
        if (onRenderWorld) onRenderWorld(p);
    }
    void renderHud(JZPainter* p) override
    {
        if (onRenderHud) onRenderHud(p);
    }
};

#endif // !JZ_GAME_SCENE_BASE_H_
