#ifndef JZ_GAME_PHYSICS_H_
#define JZ_GAME_PHYSICS_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZRectF.h"
#include "JZShape2D.h"
#include "JZSpatialIndex.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

class JZPainter;
class JZTileMap;
class JZSpriteLayer;
class JZSprite;

// ============================================================================
// JZPhysicsWorld: 2D 运动学物理 (不是刚体引擎)。
//
// 定位: "平台跳跃 + 战棋局部避让 + 弹幕判定" 这一档。
//   * 有: 重力/阻尼/限速积分、轴分离移动 + 最小位移分离、瓦片地形碰撞、射线查询、
//         接触/触发回调、碰撞调试绘制。
//   * 没有 (也不打算有): 质量/冲量/摩擦/弹性/旋转动力学/堆叠/关节/CCD。
//     真需要这些请嵌 Box2D, 不要在这里长出来。
//
// 坐标系与 JZRectF 一致 (世界坐标 = 场景坐标, double)。物理必须在固定逻辑步里跑
// (JZGameScene::onLogicTick), 不要用渲染帧的墙钟 dt。
//
// 形状: 复用 JZShape2D (Rect / Circle / Capsule), 都是轴对齐的。
//   * Rect/Circle 的分离是精确的;
//   * Capsule 按外接框分离 (斜胶囊撞角会有方块感, 接受);
//   * 旋转只属于精灵表现, 不参与碰撞。
// ============================================================================

// 一次移动的结果 (相对本次调用前的位置)。
struct JZGAME_API JZMoveResult
{
    double appliedDx = 0.0;     // 实际位移 (被挡住时会小于请求值)
    double appliedDy = 0.0;
    bool blockedX = false;
    bool blockedY = false;
    bool onGround = false;      // 向下被挡 (踩到地面/平台)
    bool onCeiling = false;     // 向上被挡
    double nx = 0.0;            // 最近一次阻挡的法线 (指向移动体, 归一化)
    double ny = 0.0;

    bool anyBlocked() const { return blockedX || blockedY; }
};

// 运动学体 (无质量)。自己持有的形状是**世界坐标**, 移动即改 shape。
class JZGAME_API JZPhysicsBody
{
public:
    JZShape2D shape;
    double vx = 0.0;
    double vy = 0.0;
    double gravityScale = 1.0;  // 0 = 不受重力 (飞行单位/子弹)
    double drag = 0.0;          // 线性阻尼 (1/s), 0 = 无
    double maxSpeed = 0.0;      // 0 = 不限
    bool isStatic = false;      // 静态障碍: 别人撞它, 自己不 step
    bool isTrigger = false;     // 触发器: 只回调, 不阻挡移动
    bool enabled = true;
    // 碰撞过滤: (a.layer & b.mask) && (b.layer & a.mask)。默认全通。
    uint32_t layer = 1;
    uint32_t mask = 0xFFFFFFFFu;
    void* user = nullptr;       // 调用方任意载荷 (通常是宿主精灵)

    JZMoveResult lastMove;      // 上一次 moveAndSlide 的结果 (调试/落地判断)
    int lastTileId = -1;        // 上一次被哪类瓦片挡住 (>=0 有效)

    double centerX() const { return shape.cx; }
    double centerY() const { return shape.cy; }

    void setRect(double cx, double cy, double hw, double hh) { shape = JZShape2D::rect(cx, cy, hw, hh); }
    void setCircle(double cx, double cy, double r) { shape = JZShape2D::circle(cx, cy, r); }
    void setCapsule(double ax, double ay, double bx, double by, double r)
    {
        shape = JZShape2D::capsule(ax, ay, bx, by, r);
    }
    // 把整个形状平移到新位置 (保持尺寸)。
    void setCenter(double cx, double cy) { shape.translate(cx - shape.cx, cy - shape.cy); }
};

// 射线命中结果。t 是沿射线的归一化参数 (0..1), 不是像素长度。
struct JZGAME_API JZRayHit
{
    bool hit = false;
    double t = 1.0;
    double x = 0.0, y = 0.0;    // 命中点 (世界坐标)
    double nx = 0.0, ny = 0.0;  // 表面法线 (指向射线源)
    const JZPhysicsBody* body = nullptr;
    const JZSprite* sprite = nullptr;
    int tileId = -1;            // >= 0 表示命中瓦片
};

class JZGAME_API JZPhysicsWorld
{
public:
    JZPhysicsWorld();
    ~JZPhysicsWorld();
    JZ_DISABLE_COPY(JZPhysicsWorld)

    // 静态地形 (可为空)。碰撞用 forEachSolid, 移动按轴对齐 AABB 分离。
    void setTileMap(const JZTileMap* map) { m_map = map; }
    const JZTileMap* tileMap() const { return m_map; }

    // 可选: 让 raycast 也能打到精灵 (视线遮挡/点选)。不参与移动阻挡。
    void setLayer(const JZSpriteLayer* layer) { m_layer = layer; }

    void setGravity(double gx, double gy)
    {
        m_gx = gx;
        m_gy = gy;
    }
    double gravityX() const { return m_gx; }
    double gravityY() const { return m_gy; }

    // ---- 体 (不拥有; 调用方保证生命周期) ----
    JZPhysicsBody* addBody(JZPhysicsBody* body);
    void removeBody(JZPhysicsBody* body);
    void clearBodies();
    size_t bodyCount() const { return m_bodies.size(); }

    // 推进一个固定逻辑步: 积分 -> moveAndSlide -> 接触/触发。
    // 体是位置真源: step 之后调用方要把精灵 x/y 从 shape 同步回来
    // (JZGameScene::onPhysicsStep 就是干这个的钩子)。
    void step(double dt);

    // ---- 移动 (轴分离 + 扫掠) ----
    // 先 X 后 Y, 每轴用"整段位移的包围盒"扫掠求最大可行位移, 所以任意速度都不会
    // 穿模 (不需要子步)。只和瓦片地形 + isStatic 的体碰撞; 动态体之间的推挤在
    // step() 里做。静态形状一律按外接框参与 (圆形障碍会有方块感)。
    JZMoveResult moveAndSlide(JZShape2D& moving, double dx, double dy,
                              uint32_t layer = 1, uint32_t mask = 0xFFFFFFFFu);
    // 便捷重载: 传入中心/半径 (或半宽半高), 结果写回 cx/cy。
    JZMoveResult moveRect(double& cx, double& cy, double hw, double hh,
                          double dx, double dy,
                          uint32_t layer = 1, uint32_t mask = 0xFFFFFFFFu);
    JZMoveResult moveCircle(double& cx, double& cy, double r,
                            double dx, double dy,
                            uint32_t layer = 1, uint32_t mask = 0xFFFFFFFFu);

    // ---- 射线 ----
    // 命中最近的瓦片 / 体 / 精灵 (t 越小越近)。mask 过滤体与瓦片 (瓦片恒为 layer 1)。
    // 起点在形状内部时 t = 0。Capsule 走采样 + 二分, 是近似解。
    JZRayHit raycast(double x0, double y0, double x1, double y1,
                     uint32_t mask = 0xFFFFFFFFu,
                     const void* ignore = nullptr) const;
    // 最近一次 raycast 的结果 (调试绘制用)。
    const JZRayHit& lastRay() const { return m_lastRay; }

    // ---- 事件 (step 末尾统一派发; 回调里不要增删体) ----
    std::function<void(JZPhysicsBody&, JZPhysicsBody&)> onContact;
    std::function<void(JZPhysicsBody&, JZPhysicsBody&)> onTrigger;

    // ---- 调试 ----
    // 画所有体的轮廓 + 最近一次射线 (用当前 painter 的变换, 一般已在相机下)。
    void debugDraw(JZPainter* painter) const;

private:
    const JZTileMap* m_map = nullptr;
    const JZSpriteLayer* m_layer = nullptr;
    double m_gx = 0.0;
    double m_gy = 0.0;
    std::vector<JZPhysicsBody*> m_bodies;

    // step 内复用的宽相, 避免每次新建哈希表。
    JZSpatialIndex m_index;
    std::vector<const void*> m_hits;

    mutable JZRayHit m_lastRay;
};

#endif // !JZ_GAME_PHYSICS_H_
