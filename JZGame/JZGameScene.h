#ifndef JZ_GAME_SCENE_UNIFIED_H_
#define JZ_GAME_SCENE_UNIFIED_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZFrameSync.h"
#include "JZWidget.h"
#include "JZAnimClip.h"
#include "JZCamera2D.h"
#include "JZSpriteLayer.h"
#include "JZSceneMouseEvent.h"
#include "JZRectF.h"
#include "JZColor.h"
#include "JZPixmap.h"
#include "JZRect.h"
#include "JZSignal.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

class JZFixedTimer;
class JZTimer;
class JZGameView;
class JZPainter;
class JZPhysicsWorld;

// ============================================================================
// JZGameScene: 一个可切换的游戏场景 = 自己的主循环 + 相机 + 精灵层 + HUD 控件。
//
// 每个场景自己管循环 (逻辑 JZFixedTimer + 渲染 JZTimer), JZGameView 只负责场景栈
// 切换与输入路由。玩法写在 update(dt) 里 (Cocos2d-x 风格, dt = 逻辑步长秒数);
// 默认实现推进所有精灵层的序列动画。
//
// 精灵用 JZSpriteLayer 装: 场景内建默认层 (layer(0)), 需要时 addLayer() 加层;
// 旧的单队列 API (create/forEach/draw/...) 全部转发到默认层。
// 相机是场景成员: render() 按 背景(屏幕) -> 施加相机 -> 世界 -> 还原 -> HUD(屏幕) 绘制;
// HUD 可直接挂 JZWidget 子控件 (绘制在场景之后, 不吃相机变换)。
// ============================================================================
class JZGAME_API JZGameScene : public JZWidget, public JZFrameTarget
{
public:
    explicit JZGameScene(JZWidget* parent = nullptr);
    ~JZGameScene() override;

    JZ_DISABLE_COPY(JZGameScene)

    // JZWidget::update() = 刷新请求; update(dt) = 玩法逻辑回调。
    using JZWidget::update;

    // ---- 场景生命周期 ----
    // 宿主视图 = 父控件: addScene/pushScene 时已经 setParentWidget, 所以不需要传参。
    // 拿不到 (场景被挂在别的控件上) 时返回 nullptr。
    JZGameView* view() const;

    // 页面显示/隐藏钩子: **每次**显示/隐藏都会调 (首次和再次都有), 与循环是否在跑无关。
    //   * 一次性初始化 (加载资源/建图集) 放构造函数;
    //   * 清理放析构函数;
    //   * "每局重开/复位"放 onShow()。
    // 循环由框架管: 显示时首次 startLoop()/再次 resume(), 隐藏时先停表再调 onHide()。
    virtual void onShow() {}
    virtual void onHide() {}
    // pop 时是否保留本页: false = 销毁 (下次 push 必须新建); true = 只 pause/hide,
    // 状态留到 removeScene 或 JZGameView 析构。pop 之外的 switchTo/removeScene 语义不变。
    void setRetainOnPop(bool on) { m_retainOnPop = on; }
    bool retainOnPop() const { return m_retainOnPop; }
    // 固定步玩法回调。子类重写后若要保留精灵动画, 调 JZGameScene::update(dt)。
    virtual void update(double dt) { advanceAnimations(dt); }
    virtual void onFallBehind(int missed);

    // 场景级致命错误: 参数是可读原因 (目前唯一来源是"逻辑落后太多", 见 onFallBehind)。
    // JZGameView 默认接这个信号: 收到就把内置报错页 push 到栈顶 (本场景原样留在栈里),
    // 报错页显示原因 + 倒计时, 5 秒后 jzApp->exit() 退出。
    // 不想被接管 (例如自己弹错误界面) 就 JZGameView::setErrorSceneEnabled(false),
    // 或者直接 override onFallBehind 自己处理。
    JZSigString sigError;

    // ---- 自己的主循环 ----
    void setLogicInterval(int ms);
    int  logicInterval() const { return m_logicMs; }
    void setMaxCatchUp(int frames);
    int  maxCatchUp() const { return m_maxCatchUp; }
    // 逻辑快跑: 定时器每轮消息循环发一帧, 不按墙钟节流 (后台无渲染时用)。
    // dt 仍按 logicInterval()/1000 算 (默认 16ms) —— 墙钟上跑得快, 玩法步长不变。
    void setLogicFastMode(bool on);
    bool logicFastMode() const;
    // 补帧分批: 单次唤醒最多补几帧 (默认 8; 设 >= maxCatchUp 等于不分批)。
    void setMaxFramesPerWake(int frames);
    int  maxFramesPerWake() const;
    void setRenderInterval(int ms);
    int  renderInterval() const { return m_renderMs; }
    void startLoop();                   // 显式启动 (资源就绪后由调用方调用)
    // 场景栈挂起/恢复 (JZGameView 压栈/出栈时调用): pause 停表并记住之前是否在跑,
    // resume 按原参数重启。startLoop() 视为显式请求, 会清掉这个记忆。
    // 钩子请用 onShow()/onHide() (页面可见性) —— 这两个是内部状态机, 不要重写。
    void pause();
    void resume();
    void restartLogic();
    void stopLogic();
    bool logicActive() const;
    const std::string& errorMessage() const { return m_errMsg; }

    // ---- 键盘 ----
    // 焦点在**当前场景**上 (JZGameView::showScene 切页时把焦点交给新场景), 所以按键事件
    // 先到场景: 场景在这里自己记一份状态, 查询直接读它 —— 按键/边沿都"跟随场景":
    //   · 切页时各场景互不污染 (新页从空集合开始);
    //   · 按住某键切页, 新页不会凭空收到一个 justPressed;
    //   · 场景没处理的键 (不 accept) 继续冒泡给 JZGameView, 它那份 m_keys 是镜像, 供宿主查询。
    bool isKeyDown(uint32_t key) const;
    const std::set<uint32_t>& keysDown() const { return m_keys; }
    // 边沿是**锁存**的: 两次逻辑步之间"按下过 / 松开过"就为真 —— 快速点一下也不丢
    // (按帧差比较的话, 同一步内按下又松开会整个丢掉)。
    bool justPressed(uint32_t key) const { return m_pressed.count(key) > 0; }
    bool justReleased(uint32_t key) const { return m_released.count(key) > 0; }
    // 逻辑步末清掉边沿锁存 (onLogicTick 里已调); 切页时由 View 调 resetKeys 清干净。
    void snapshotKeys()
    {
        m_pressed.clear();
        m_released.clear();
    }
    void resetKeys()
    {
        m_keys.clear();
        m_pressed.clear();
        m_released.clear();
    }

    // ---- 鼠标 ----
    // 坐标有两套:
    //   * **屏幕坐标** = 控件本地坐标 (事件里的 localPos / 屏幕像素), HUD 命中用它;
    //   * **场景坐标** = 世界坐标 (经相机换算), 玩法命中用它 (等价 QGraphicsScene 的 scenePos)。
    // 四个 scene 钩子收到的是换算好的场景事件; 控件级的 mouseXxxEvent(JZMouseEvent*) 照旧可用
    // (加 scene 前缀是因为同名重载会**隐藏** JZWidget 的虚函数, 把控件级鼠标派发打断)。
    virtual void sceneMousePressEvent(JZSceneMouseEvent* event);
    virtual void sceneMouseMoveEvent(JZSceneMouseEvent* event);
    virtual void sceneMouseReleaseEvent(JZSceneMouseEvent* event);
    virtual void sceneWheelEvent(JZSceneMouseEvent* event);

    JZPoint mousePos() const { return m_mouseScene; }         // 最近一次事件的场景坐标
    JZPoint mouseScreenPos() const { return m_mouseScreen; }  // 最近一次事件的屏幕坐标
    bool mouseDown(int button) const;                          // button 取 JZMouseEvent::Button
    bool mouseJustPressed(int button) const;                   // 与键盘同样的逻辑步边沿语义
    bool mouseJustReleased(int button) const;
    int  wheelDelta() const { return m_wheelDelta; }           // 累积滚轮量 (120 = 一格)
    int  takeWheelDelta();                                     // 取走并清零

    // 场景 <-> 屏幕 换算 (zoom 已计入)
    JZPoint screenToScene(const JZPoint& p) const;
    JZPoint sceneToScreen(const JZPoint& p) const;

    // ---- 动画时钟 / 帧率 (渲染期推进) ----
    double animTime() const { return m_animT; }
    double animDelta() const { return m_animDt; }
    float fps() const { return m_fps; }
    float peakFps() const { return m_peakFps; }

    // Debug overlay 文本 (由 JZGameView 在右上角绘制); 场景可追加自己的统计行。
    virtual std::string debugText() const;

    // ---- 内置相机 (常驻: 每个场景一台, render() 永远施加变换) ----
    // 没显式定位过 setPosition/move/follow 时是恒等变换 (世界坐标 == 屏幕坐标),
    // 只画固定画面、不做滚屏的场景什么都不用配。走 renderWorld 钩子的场景吃相机;
    // 整体重写 render() 的场景等于自管坐标, 相机不参与 (见 danmaku/shooter)。
    JZCamera2D& camera() { return m_camera; }
    const JZCamera2D& camera() const { return m_camera; }
    void followCamera(double targetX, double targetY);
    JZRectF visibleWorld() const;    // 相机当前覆盖的世界矩形 (可直接喂 drawVisible)
    // 世界 AABB 是否落在相机可见区内 (剔除用)。
    // ⚠ 名字不能叫 isVisible: 那会遮蔽 JZWidget::isVisible() (控件可见性),
    //   于是 scene->isVisible() 就没法调了。
    bool isWorldVisible(const JZRectF& worldBody, double pad = 0.0) const;

    // ---- 物理 (可选) ----
    // 第一次 physics() 时惰性创建; 逻辑步里 update(dt) 之后自动 step(dt)。
    // 场景不拥有物理体: 玩法自己持有 JZPhysicsBody 并 addBody, 销毁前 removeBody。
    // 地形默认不绑定 —— 自己 physics()->setTileMap(&map)。
    JZPhysicsWorld* physics();
    const JZPhysicsWorld* physics() const { return m_physics.get(); }
    // 关掉自动 step: 需要精确控制"先 step 再结算"的顺序时用。
    void setPhysicsAutoStep(bool on) { m_physicsAuto = on; }
    bool physicsAutoStep() const { return m_physicsAuto; }
    // 自动 step 之后立刻回调: 在这里把精灵 x/y 从体同步回来 (否则渲染会慢一拍)。
    virtual void onPhysicsStep(double dt) { (void)dt; }

    // ---- 精灵层 (index 越界退回默认层, 不崩) ----
    JZSpriteLayer& layer(size_t index = 0)
    {
        return *m_layers[index < m_layers.size() ? index : 0];
    }
    const JZSpriteLayer& layer(size_t index = 0) const
    {
        return *m_layers[index < m_layers.size() ? index : 0];
    }
    size_t layerCount() const { return m_layers.size(); }
    JZSpriteLayer& addLayer();

    // 旧单队列 API: 转发到默认层 layer(0)
    template <class T = JZSprite, class... A>
    T& create(A&&... a) { return layer().create<T>(std::forward<A>(a)...); }
    void adopt(std::unique_ptr<JZSprite> s) { layer().adopt(std::move(s)); }
    void removeAt(size_t index) { layer().removeAt(index); }
    template <class Pred>
    void removeIf(Pred pred) { layer().removeIf(std::forward<Pred>(pred)); }
    void clear() { layer().clear(); }
    size_t size() const { return layer().size(); }
    bool empty() const { return layer().empty(); }
    JZSprite* at(size_t i) { return layer().at(i); }
    const JZSprite* at(size_t i) const { return layer().at(i); }
    JZSprite* operator[](size_t i) { return layer()[i]; }
    const JZSprite* operator[](size_t i) const { return layer()[i]; }
    template <class F>
    void forEach(F&& f) { layer().forEach(std::forward<F>(f)); }
    template <class F>
    void forEach(F&& f) const { layer().forEach(std::forward<F>(f)); }
    void advanceAnimations(double dt) { for (auto& l : m_layers) l->advanceAnimations(dt); }
    void draw(JZPainter* p) const { layer().draw(p); }
    void drawVisible(JZPainter* p, const JZRectF& v) const { layer().drawVisible(p, v); }
    size_t countVisible(const JZRectF& v) const { return layer().countVisible(v); }
    template <class F>
    void forEachOverlap(const JZRectF& b, F&& f) { layer().forEachOverlap(b, std::forward<F>(f)); }
    template <class F>
    void forEachOverlap(const JZShape2D& s, F&& f) { layer().forEachOverlap(s, std::forward<F>(f)); }

    // ---- 三层渲染钩子 ----
    virtual void renderBackground(JZPainter* p) { (void)p; }
    virtual void renderWorld(JZPainter* p) { for (auto& l : m_layers) l->draw(p); }
    virtual void renderHud(JZPainter* p) { (void)p; }
    virtual void render(JZPainter* p);

protected:
    // 帧同步钩子: 一帧的完整顺序 = onFrameBegin -> 应用输入状态/onFrameCommand
    //   -> update(dt) -> physics->step(dt) -> onPhysicsStep -> onFrameEnd。
    virtual void onFrameBegin(uint64_t frame, const std::vector<JZFrameCommand>& commands)
    { (void)frame; (void)commands; }
    virtual void onFrameCommand(const JZFrameCommand& cmd) { (void)cmd; }
    virtual void onFrameEnd(uint64_t frame) { (void)frame; }
    // 追加玩法状态到 hash (位模式, 不序列化浮点文本)。
    virtual void collectStateHash(uint64_t& hash) const { (void)hash; }

    void paintEvent(JZPainterEvent* event) override;
    void resizeEvent(JZResizeEvent* event) override;   // 同步相机视口 (鼠标换算要用)
    // 键盘只记状态, **不 accept**: 没被场景处理掉的键继续冒泡给 JZGameView / 宿主。
    void keyPressEvent(JZKeyEvent* event) override;
    void keyReleaseEvent(JZKeyEvent* event) override;
    void focusOutEvent(JZEvent* event) override;       // 失焦清键, 免得以为还按着
    void mousePressEvent(JZMouseEvent* event) override;
    void mouseMoveEvent(JZMouseEvent* event) override;
    void mouseReleaseEvent(JZMouseEvent* event) override;
    void wheelEvent(JZMouseEvent* event) override;

private:
    void stopLoop();
    // 刷新场景/屏幕坐标 + 按钮 + 滚轮, 并填好交给 sceneMouseXxxEvent 的快照。
    JZSceneMouseEvent buildSceneMouseEvent(JZMouseEvent* event);
    void onLogicTick();
    void onRenderTick();
    void onLogicError(int missed);

    // JZFrameTarget: 由 JZFrameSync::stepFrame 调用, 场景自己不持有帧号/RNG/摘要
    void onFrameStart(uint64_t frame, const std::vector<JZFrameCommand>& commands) override;
    void applyFrameCommand(const JZFrameCommand& cmd) override;
    void advanceFrame() override;
    void onFrameFinish(uint64_t frame) override;
    uint64_t frameStateHash(uint64_t seed) const override;
    void setFrameDriven(bool on) override;   // JZFrameSync::setTarget 时关掉本地定时器推逻辑

    JZFixedTimer* m_logic = nullptr;
    JZTimer* m_render = nullptr;
    int m_logicMs = 16;
    int m_maxCatchUp = 30;
    int m_renderMs = 0;

    double m_animT = 0.0;
    double m_animDt = 0.0;
    float m_fps = 0.0f;
    float m_peakFps = 0.0f;
    std::chrono::steady_clock::time_point m_lastFpsTick;
    std::chrono::steady_clock::time_point m_animTick;
    std::string m_errMsg;

    JZCamera2D m_camera;
    std::unique_ptr<JZPhysicsWorld> m_physics;   // 惰性创建, 不用则为空
    bool m_physicsAuto = true;
    bool m_paused = false;       // pause() 幂等: dropStackTop 会对同一页 pause 两次
    bool m_resumeLogic = false;    // pause() 时逻辑/渲染各自在跑, 出栈后只恢复原本在跑的那部分
    bool m_resumeRender = false;
    bool m_retainOnPop = false;    // pop 时保留实例 (默认销毁重建)

    // 键盘状态 (本场景自己的): 当前按下 + 本逻辑步内"按下过/松开过"的锁存
    std::set<uint32_t> m_keys;
    std::set<uint32_t> m_pressed;
    std::set<uint32_t> m_released;

    // 鼠标状态 (场景自己维护; 边沿按逻辑步比较, 与键盘同一套语义)
    JZPoint  m_mouseScene;         // 场景(世界)坐标
    JZPoint  m_mouseScreen;        // 屏幕(控件本地)坐标
    uint32_t m_mouseButtons = 0;   // 1 << JZMouseEvent::Button
    uint32_t m_mousePrevButtons = 0;
    int      m_wheelDelta = 0;
    std::vector<std::unique_ptr<JZSpriteLayer>> m_layers;

    // 帧同步: 只保留一个"逻辑由外部推进"标志; 帧状态全在 JZFrameSync 里
    bool m_frameDriven = false;
};

#endif // !JZ_GAME_SCENE_UNIFIED_H_
