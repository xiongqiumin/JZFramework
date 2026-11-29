#ifndef JZ_GAME_VIEW_H_
#define JZ_GAME_VIEW_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZGameLoop.h"
#include "JZGameScene.h"
#include "JZWidget.h"
#include "JZPainter.h"
#include "JZKeyEvent.h"
#include "JZShowEvent.h"

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

// ============================================================================
// JZGameView: 2D 游戏画布控件 (JZGame 模块的基类)。
//
// 定位: **不带场景图/世界**; 只提供画布 + 钩子, 主循环由 JZGameLoop 统一管:
//   * 固定步长逻辑 (JZFixedTimer, 落后补帧) -> stepGame()
//   * 可变帧率渲染 (JZTimer) -> update() -> paintEvent -> renderGame()
//   * 首帧资源初始化不记入逻辑时间轴; 落后超上限走 onFallBehind()
// 子类只重写 resetGame/stepGame/renderGame, 不碰 timer, 也不再自己写首帧延迟启动。
//
// 用法:
//   class MyGame : public JZGameView {
//   protected:
//       void resetGame() override { ... }
//       void stepGame()  override { ... }              // 输入查 isKeyDown/justPressed
//       void renderGame(JZPainter* p) override { ... }
//   };
// ============================================================================
class JZGAME_API JZGameView : public JZWidget
{
public:
    explicit JZGameView(JZWidget* parent = nullptr);
    ~JZGameView() override;

    // ---- 主循环参数 (转发给 JZGameLoop) ----
    void setLogicInterval(int ms);      // 默认 16ms (~60Hz), 运行中改会重起逻辑 timer
    int  logicInterval() const;
    void setMaxCatchUp(int frames);     // 默认 30; 落后更多 -> onFallBehind
    int  maxCatchUp() const;
    void setRenderInterval(int ms);     // 默认 0 = 尽可能快, 用于压 FPS 上限
    int  renderInterval() const;

    void restartLogic();                // 清掉 errorMessage 并重起逻辑 timer (子类按 R 重开用)
    void stopLogic();
    bool logicActive() const;

    // 逻辑落后过多停止后非空 (onFallBehind 默认会设置); restartLogic 清空
    const std::string& errorMessage() const;

    // ---- 场景栈 (只有栈顶收到 step/render) ----
    void pushScene(std::shared_ptr<JZGameScene> scene);
    void popScene();
    void replaceScene(std::shared_ptr<JZGameScene> scene);
    void clearScenes();
    JZGameScene* currentScene() const;
    size_t sceneCount() const { return m_scenes.size(); }

    // ---- 键盘 (基类维护当前/上一逻辑步的按键集合) ----
    bool isKeyDown(uint32_t key) const;
    const std::set<uint32_t>& keysDown() const;
    bool justPressed(uint32_t key) const;
    bool justReleased(uint32_t key) const;

    // ---- 动画时钟 / 帧率 (由 JZGameLoop 在渲染期推进) ----
    double animTime() const;
    double animDelta() const;
    float fps() const;
    float peakFps() const;

protected:
    virtual void resetGame() {}
    // 默认实现把 step/render 转给当前场景; 子类仍可重写 (不使用场景时照旧)。
    virtual void stepGame();
    virtual void renderGame(JZPainter* p);
    virtual void onFallBehind(int missed);

    void showEvent(JZShowEvent* event) override;
    void paintEvent(JZPainterEvent* event) override;
    void keyPressEvent(JZKeyEvent* event) override;
    void keyReleaseEvent(JZKeyEvent* event) override;
    void focusOutEvent(JZEvent* event) override;   // 失焦清键, 避免按键卡住

private:
    JZGameLoop m_loop;

    std::set<uint32_t> m_keys;      // 当前按下的 JZKey 键码 (数值 = Win32 VK_*)
    std::set<uint32_t> m_prevKeys;  // 上一个逻辑步的按键集合
    std::string m_errMsg;
    std::vector<std::shared_ptr<JZGameScene>> m_scenes;
};

#endif // !JZ_GAME_VIEW_H_
