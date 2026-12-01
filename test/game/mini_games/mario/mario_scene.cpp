#include "mario_scene.h"

#include "JZApplication.h"
#include "JZBrush.h"
#include "JZColor.h"
#include "JZImage.h"
#include "JZKeyEvent.h"
#include "JZPainter.h"
#include "JZPen.h"
#include "JZWindow.h"
#include "../particle_art.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
// 敌人巡逻速度是玩法数据 (不进 JZSprite): 只放在 demo 的派生类上。
struct MovingEnemy : JZAnimatedSprite
{
    double vx = 60;
};

// ---- 角色运动参数 (像素/秒, 按 32px 砖块缩放) ----
// 原版马力欧的走法就是"加速度 + 摩擦滑行": 按住方向逐渐加速, 松手还会滑一段,
// 反向时先急刹再反向。这属于**运动学/角色控制**(给 vx 做积分), 不是刚体物理:
// 碰撞、贴地仍然由 JZPhysicsWorld 的扫掠负责, 这里只决定"速度怎么变"。
const double kMaxRun = 300.0;       // 跑动最高速度
const double kAccel = 900.0;        // 地面加速度 (0 -> 满速约 0.33s)
const double kDecel = 1500.0;       // 松手摩擦 (满速 -> 停约 0.2s, 滑行约 30px)
const double kTurnDecel = 2600.0;   // 反向急刹 (比松手更狠, 转身不拖泥带水)
const double kAirControl = 0.6;     // 空中加速度系数 (跳起来后改向更难)
const double kAirDrag = 0.15;       // 空中松手几乎不减速 (原版空中保持惯性)
} // namespace

MarioScene::MarioScene()
    : JZGameScene()
{
    buildAtlas();
    buildLevel();
    m_world.setTileMap(&m_map);
    setRenderInterval(16);
    setMaxCatchUp(60);
}

void MarioScene::enter(JZGameView* view)
{
    JZGameScene::enter(view);
    startLoop();
}

void MarioScene::enterAutoPlay()
{
    m_auto = true;
    if (m_initialized)
        startPlay();
}

void MarioScene::buildAtlas()
{
    // 8x4 张 32x32 帧: 1..5 瓦片, 8..10 玩家, 11..12 金币, 13..15 敌人。
    JZImage img = JZImage::create(8 * kTile, 4 * kTile);
    const auto X = [](int id) { return (id % 8) * 32; };
    const auto Y = [](int id) { return (id / 8) * 32; };
    {
    JZPainter p(img);
    p.fillRect(0, 0, 8 * kTile, 4 * kTile, JZColor(0, 0, 0, 0));

    // 1: 地面砖
    p.fillRect(X(1), Y(1), 32, 32, JZColor(104, 68, 36));
    p.setPen(JZPen(JZColor(78, 48, 24), 2));
    p.drawLine(X(1), Y(1) + 16, X(1) + 32, Y(1) + 16);
    p.drawLine(X(1) + 16, Y(1), X(1) + 16, Y(1) + 16);
    p.drawLine(X(1) + 8, Y(1) + 16, X(1) + 8, Y(1) + 32);
    p.drawLine(X(1) + 24, Y(1) + 16, X(1) + 24, Y(1) + 32);

    // 2: 问号砖
    p.fillRect(X(2), Y(2), 32, 32, JZColor(232, 180, 48));
    p.setPen(JZPen(JZColor(150, 100, 20), 2));
    p.drawRect(X(2) + 2, Y(2) + 2, 28, 28);
    p.fillRect(X(2) + 13, Y(2) + 7, 7, 6, JZColor(120, 70, 10));
    p.fillRect(X(2) + 18, Y(2) + 12, 5, 6, JZColor(120, 70, 10));
    p.fillRect(X(2) + 14, Y(2) + 18, 7, 5, JZColor(120, 70, 10));
    p.fillRect(X(2) + 14, Y(2) + 25, 7, 4, JZColor(120, 70, 10));

    // 3: 用过的砖
    p.fillRect(X(3), Y(3), 32, 32, JZColor(132, 126, 112));
    p.setPen(JZPen(JZColor(96, 90, 78), 2));
    p.drawRect(X(3) + 2, Y(3) + 2, 28, 28);

    // 4: 管道
    p.fillRect(X(4), Y(4), 32, 32, JZColor(42, 148, 72));
    p.fillRect(X(4) + 5, Y(4), 8, 32, JZColor(92, 202, 116));
    p.setPen(JZPen(JZColor(20, 92, 40), 2));
    p.drawRect(X(4) + 1, Y(4) + 1, 30, 30);

    // 5: 悬空平台
    p.fillRect(X(5), Y(5), 32, 32, JZColor(88, 158, 220));
    p.setPen(JZPen(JZColor(52, 110, 166), 2));
    p.drawLine(X(5), Y(5) + 4, X(5) + 32, Y(5) + 4);

    // 8/9: 走路两帧; 10: 跳跃
    const auto drawPlayer = [&](int id, bool stepLeft, bool jump) {
        const int x = X(id), y = Y(id);
        p.fillRect(x + 9, y + 2, 15, 6, JZColor(214, 58, 48));            // 帽
        p.fillRect(x + 10, y + 9, 13, 8, JZColor(246, 198, 156));         // 脸
        p.fillRect(x + 8, y + 17, 17, 8, JZColor(214, 58, 48));           // 上衣
        p.fillRect(x + 9, y + 24, 15, 6, JZColor(38, 92, 182));           // 背带裤
        if (jump) {
            p.fillRect(x + 4, y + 14, 5, 6, JZColor(246, 198, 156));
            p.fillRect(x + 24, y + 12, 5, 6, JZColor(246, 198, 156));
            p.fillRect(x + 9, y + 29, 6, 3, JZColor(38, 60, 110));
            p.fillRect(x + 18, y + 28, 6, 3, JZColor(38, 60, 110));
        } else {
            p.fillRect(x + (stepLeft ? 8 : 12), y + 29, 6, 3, JZColor(38, 60, 110));
            p.fillRect(x + (stepLeft ? 19 : 16), y + 29, 6, 3, JZColor(38, 60, 110));
        }
        p.fillRect(x + 19, y + 12, 3, 3, JZColor(30, 30, 40));            // 眼
    };
    drawPlayer(8, false, false);
    drawPlayer(9, true, false);
    drawPlayer(10, false, true);

    // 11/12: 金币两帧 (转动的宽窄变化)
    p.fillEllipse(X(11) + 10, Y(11) + 4, 12, 24, JZColor(250, 210, 60));
    p.fillEllipse(X(12) + 13, Y(12) + 4, 6, 24, JZColor(250, 220, 90));

    // 13/14: 敌人两帧; 15: 被踩扁
    const auto drawEnemy = [&](int id, int eyeDx) {
        const int x = X(id), y = Y(id);
        p.fillEllipse(x + 5, y + 6, 22, 18, JZColor(150, 86, 52));
        p.fillRect(x + 7, y + 18, 18, 10, JZColor(232, 196, 156));
        p.fillRect(x + 8 + eyeDx, y + 20, 4, 4, JZColor(30, 30, 40));
        p.fillRect(x + 20 + eyeDx, y + 20, 4, 4, JZColor(30, 30, 40));
    };
    drawEnemy(13, 0);
    drawEnemy(14, 1);
    p.fillEllipse(X(15) + 3, Y(15) + 20, 26, 8, JZColor(150, 86, 52));
    }   // painter 析构: 把绘制任务提交进 img, 之后才能 fromImage

    m_atlas = JZPixmap::fromImage(img);

    const MiniParticleArt& art = miniParticleArt();
    m_particles.setTexture(art.atlas, art.frames);
    m_particles.setCapacity(256);

    // 角色/金币/敌人都要缩放 (32 -> 20/26/28), LINEAR 采样会从源矩形边缘蹭到相邻帧
    // (金币上方一格正好是灰色的"已用砖", 所以头顶会出现横线)。源矩形内缩 1px 即可,
    // 这些帧四周本来就是透明留白, 不会削掉内容。
    m_playerWalk = JZAnimClip::fromGrid(m_atlas, kTile, kTile, 2, 0.18);
    m_playerWalk.frames[0].source = JZRect(X(8) + 1, Y(8) + 1, 30, 30);
    m_playerWalk.frames[1].source = JZRect(X(9) + 1, Y(9) + 1, 30, 30);
    m_playerJump = JZAnimClip::fromGrid(m_atlas, kTile, kTile, 1, 1.0);
    m_playerJump.frames[0].source = JZRect(X(10) + 1, Y(10) + 1, 30, 30);
    m_coinAnim = JZAnimClip::fromGrid(m_atlas, kTile, kTile, 2, 0.22);
    m_coinAnim.frames[0].source = JZRect(X(11) + 1, Y(11) + 1, 30, 30);
    m_coinAnim.frames[1].source = JZRect(X(12) + 1, Y(12) + 1, 30, 30);
    m_enemyWalk = JZAnimClip::fromGrid(m_atlas, kTile, kTile, 2, 0.3);
    m_enemyWalk.frames[0].source = JZRect(X(13) + 1, Y(13) + 1, 30, 30);
    m_enemyWalk.frames[1].source = JZRect(X(14) + 1, Y(14) + 1, 30, 30);

    m_walkClip = std::make_shared<JZAnimClip>(m_playerWalk);
    m_jumpClip = std::make_shared<JZAnimClip>(m_playerJump);
    m_coinClip = std::make_shared<JZAnimClip>(m_coinAnim);
    m_enemyClip = std::make_shared<JZAnimClip>(m_enemyWalk);
}

void MarioScene::buildLevel()
{
    m_tileset = JZTileset(m_atlas, kTile, kTile);
    m_map.setTileset(m_tileset);

    std::vector<int> tiles((size_t)kMapCols * kMapRows, -1);
    const auto put = [&](int c, int r, int id) {
        if (c >= 0 && c < kMapCols && r >= 0 && r < kMapRows)
            tiles[(size_t)r * kMapCols + c] = id;
    };

    for (int c = 0; c < kMapCols; c++)
        for (int r = 14; r < kMapRows; r++)
            put(c, r, 1);

    // 一个缺口, 逼出"跳过坑"的动作
    for (int c = 20; c <= 22; c++)
        for (int r = 14; r < kMapRows; r++)
            put(c, r, -1);

    for (int c = 6; c <= 9; c++)   put(c, 11, 5);
    for (int c = 12; c <= 14; c++) put(c, 9, 5);
    for (int c = 28; c <= 31; c++) put(c, 10, 2);
    put(29, 8, 2);
    put(30, 8, 3);
    for (int r = 12; r <= 13; r++)
        for (int c = 38; c <= 39; c++)
            put(c, r, 4);
    for (int c = 48; c <= 52; c++) put(c, 11, 5);
    for (int c = 58; c <= 61; c++) put(c, 10, 2);

    m_map.setTiles(kMapCols, kMapRows, tiles);
}

void MarioScene::resetPlayer()
{
    m_player.x = 60;
    m_player.y = 14 * kTile - 15;   // 站在地面上方 (角色中心)
    m_player.width = 26;
    m_player.height = 30;
    m_player.anchorX = m_player.anchorY = 0.5;
    m_player.z = 5;
    m_player.setAnimation(m_walkClip.get(), true);
    m_vx = m_vy = 0;
    m_onGround = true;
    m_prevBottom = m_player.y + 15;
}

void MarioScene::startPlay()
{
    camera().setWorldSize(kMapCols * kTile, kMapRows * kTile);
    camera().setZoom(1.0);
    camera().setFollowRate(9.0);

    m_coins.clear();
    m_enemies.clear();
    m_particles.clear();
    for (int i = 0; i < 26; i++) {
        const int c = 4 + i * 3;
        if (c >= kMapCols - 3)
            break;
        const int r = (i % 3 == 0) ? 12 : 10;
        JZAnimatedSprite& s = m_coins.create<JZAnimatedSprite>();
        s.x = c * kTile + 16;
        s.y = r * kTile + 16;
        s.width = s.height = 20;
        s.anchorX = s.anchorY = 0.5;
        s.z = 2;
        s.setAnimation(m_coinClip.get(), true);
    }
    const int enemyCols[] = { 17, 35, 46, 66, 72 };
    for (int c : enemyCols) {
        MovingEnemy& e = m_enemies.create<MovingEnemy>();
        e.x = c * kTile + 16;
        e.y = 14 * kTile - 14;
        e.width = e.height = 28;
        e.anchorX = e.anchorY = 0.5;
        e.z = 4;
        e.vx = 60;
        e.setAnimation(m_enemyClip.get(), true);
    }

    m_score = m_collected = 0;
    m_lives = 3;
    m_step = 0;
    m_nextReport = 60;
    m_done = false;
    m_shotDone = false;
    resetPlayer();
    camera().snapTo(m_player.x + 140, m_player.y - 40);
    report();
}

void MarioScene::burstAt(double x, double y, int count, int frame,
                         double size, double gravity)
{
    JZParticleDesc d;
    d.frame = frame;
    d.lifeMin = 0.25;
    d.lifeMax = 0.55;
    d.speedMin = 35;
    d.speedMax = 120;
    d.spread = 360;
    d.gravity = gravity;
    d.drag = 1.8;
    d.size0 = size;
    d.size1 = 0;
    d.alpha0 = 235;
    d.alpha1 = 0;
    m_particles.burst(count, x, y, d);
}

void MarioScene::loseLife()
{
    m_lives--;
    burstAt(m_player.x, m_player.y, 14, miniParticleArt().red, 7, -25);
    if (m_lives <= 0) {
        m_done = true;
        std::printf("[mario] GAME OVER score=%d coins=%d\n", m_score, m_collected);
        std::fflush(stdout);
        if (JZWindow* w = window()) w->close();
        else if (jzApp) jzApp->quit();
        return;
    }
    resetPlayer();
}

void MarioScene::update(double dt)
{
    JZGameScene::update(dt);
    if (!m_initialized) {
        if (width() <= 0 || height() <= 0)
            return;
        m_initialized = true;
        startPlay();
    }
    if (justPressed(JZKey::Key_R) && !m_done)
        startPlay();

    if (m_done)
        return;

    const double worldW = kMapCols * kTile;
    m_step++;
    m_prevBottom = m_player.y + 15;

    // ---- 输入 / 水平移动 (加速度 + 惯性) ----
    int dir = 0;
    if (m_auto) {
        dir = 1;
    } else {
        if (isKeyDown(JZKey::Key_Left))  dir--;
        if (isKeyDown(JZKey::Key_Right)) dir++;
    }

    // 速度不是"按键 → 立刻 200": 有输入就朝 ±kMaxRun 加速, 没输入靠摩擦滑停。
    if (dir != 0) {
        const double target = dir * kMaxRun;
        const bool turning = (m_vx != 0.0) && ((m_vx > 0.0) != (dir > 0));
        const double accel = (turning ? kTurnDecel : kAccel) * (m_onGround ? 1.0 : kAirControl);
        if (m_vx < target)
            m_vx = std::min(target, m_vx + accel * dt);
        else
            m_vx = std::max(target, m_vx - accel * dt);
    } else {
        const double dec = kDecel * (m_onGround ? 1.0 : kAirDrag) * dt;
        if (std::fabs(m_vx) <= dec)
            m_vx = 0.0;
        else
            m_vx += (m_vx > 0.0) ? -dec : dec;
    }

    // 水平: 通用物理的轴分离扫掠, 撞墙自动停在墙外侧 (不会嵌进去)。
    const JZMoveResult mx = m_world.moveRect(m_player.x, m_player.y, 11.0, 14.0, m_vx * dt, 0.0);
    if (mx.blockedX)
        m_vx = 0;                       // 撞墙就是硬停, 惯性不会把你推穿墙
    m_player.x = std::max(16.0, std::min(worldW - 16.0, m_player.x));

    // ---- 跳跃 (边沿触发, 自动模式按坑/墙决定是否跳) ----
    bool jump = false;
    if (m_auto) {
        // 提前量跟着速度走: 跑起来一帧更远, 固定 34px 会"看见坑时已经踩空"。
        const double look = 24.0 + std::fabs(m_vx) * 0.06;      // 300px/s 时约 42px
        const int ahead = m_map.columnAtWorld(m_player.x + look);
        const int groundRow = 14;
        const bool gapAhead = m_map.tileAt(ahead, groundRow) < 0 &&
                              m_map.tileAt(ahead, groundRow + 1) < 0;
        const int tc = m_map.columnAtWorld(m_player.x + 24);
        const int tr = m_map.rowAtWorld(m_player.y);
        const int tid = m_map.tileAt(tc, tr);
        const bool wallAhead = tid >= 0 && m_map.isSolidId(tid);
        // 踩怪要求"落点正好压在怪身上": 起跳后滞空约 0.45s, 所以目标距离要
        // 随速度放大, 否则跑快了会在最高点横撞过去 (掉血而不是踩死)。
        const double stompReach = std::max(96.0, std::fabs(m_vx) * 0.45 + 20.0);
        bool enemyAhead = false;
        for (size_t i = 0; i < m_enemies.size(); i++) {
            JZSprite* e = m_enemies[i];
            if (e->visible && e->x > m_player.x + 8 && e->x < m_player.x + stompReach &&
                std::fabs(e->y - m_player.y) < 64) {
                enemyAhead = true;
                break;
            }
        }
        jump = m_onGround && (gapAhead || wallAhead || enemyAhead || m_step % 48 == 0);
    } else {
        jump = m_onGround && (justPressed(JZKey::Key_Space) || justPressed(JZKey::Key_Up));
    }
    if (jump && m_onGround) {
        m_vy = -520;
        m_onGround = false;
        m_player.setAnimation(m_jumpClip.get(), true);
    }

    // ---- 垂直移动 / 落地 ----
    m_vy += 1500.0 * dt;
    const JZMoveResult my = m_world.moveRect(m_player.x, m_player.y, 11.0, 14.0, 0.0, m_vy * dt);
    m_onGround = my.blockedY && m_vy > 0.0;
    if (my.blockedY)
        m_vy = 0;
    if (m_onGround && m_player.animation() != m_walkClip.get())
        m_player.setAnimation(m_walkClip.get(), true);

    // ---- 动画推进 (固定逻辑步) ----
    m_coins.advanceAnimations(dt);
    m_enemies.advanceAnimations(dt);
    m_player.advance(dt);
    m_particles.update(dt);

    // ---- 金币 ----
    const JZBody pb = m_player.centeredBody(22, 28);
    for (size_t i = 0; i < m_coins.size(); i++) {
        JZSprite* c = m_coins[i];
        if (c->visible && c->body().intersects(pb)) {
            c->visible = false;
            burstAt(c->x, c->y, 8, miniParticleArt().yellow, 4, -40);
            m_collected++;
            m_score += 100;
        }
    }

    // ---- 敌人: 巡逻 + 踩踏/受伤 ----
    for (size_t i = 0; i < m_enemies.size(); i++) {
        MovingEnemy* e = static_cast<MovingEnemy*>(m_enemies[i]);
        if (!e->visible)
            continue;
        const double nx = e->x + e->vx * dt;
        const int c = m_map.columnAtWorld(nx + (e->vx > 0 ? 16 : -16));
        // 墙看身体中部, 地面看脚下: 原来探 e->y+14 正好落在 row14 的地面上,
        // 把脚下的砖当成墙, 敌人每帧反向、原地不动。
        const int tid = m_map.tileAt(c, m_map.rowAtWorld(e->y - 2));
        const int gr = m_map.rowAtWorld(e->y + 14);
        const bool gapAhead = m_map.tileAt(c, gr) < 0 && m_map.tileAt(c, gr + 1) < 0;
        if (nx < 16 || nx > worldW - 16 || gapAhead || (tid >= 0 && m_map.isSolidId(tid)))
            e->vx = -e->vx;
        else
            e->x = nx;

        const JZBody eb = e->body();
        if (pb.intersects(eb)) {
            if (m_vy > 0 && m_prevBottom <= eb.y + 20) {
                e->visible = false;
                burstAt(e->x, e->y, 8, miniParticleArt().gray, 5, 20);
                m_score += 200;
                m_vy = -360;
                m_onGround = false;
            } else {
                loseLife();
                return;
            }
        }
    }

    if (m_player.y > kMapRows * kTile + 80) {
        loseLife();
        return;
    }

    followCamera(m_player.x + 140, m_player.y - 40);

    if (m_step >= m_nextReport) {
        report();
        m_nextReport += 60;
    }
    if (!m_shotPath.empty() && !m_shotDone && m_step >= 120) {
        JZImage img = grab();
        const bool ok = !img.isNull() && img.save(m_shotPath);
        std::printf("[mario] shot %s -> %s (%dx%d)\n", ok ? "ok" : "FAIL",
                    m_shotPath.c_str(), img.width(), img.height());
        std::fflush(stdout);
        m_shotDone = true;
    }
    if (m_auto && m_player.x > kMapCols * kTile - 200)
        finish();
}

void MarioScene::report()
{
    std::printf("[mario] step=%d x=%.0f y=%.0f coins=%d score=%d lives=%d %s\n",
                m_step, m_player.x, m_player.y, m_collected, m_score, m_lives,
                m_onGround ? "ground" : "air");
    std::fflush(stdout);
}

void MarioScene::finish()
{
    m_done = true;
    std::printf("[mario] DONE x=%.0f coins=%d score=%d lives=%d\n",
                m_player.x, m_collected, m_score, m_lives);
    std::fflush(stdout);
    stopLogic();
    if (JZWindow* w = window()) w->close();
    else if (jzApp) jzApp->quit();
}

void MarioScene::renderBackground(JZPainter* p)
{
    p->fillRect(0, 0, width(), height(), JZColor(108, 176, 236));
    // 远山: 视差 0.25, 程序化画几座椭圆山
    const double off = std::fmod(camera().left() * 0.25, 320.0);
    for (int i = -1; i < width() / 320 + 2; i++) {
        const int x = (int)(i * 320 - off);
        p->fillEllipse(x, 330, 260, 200, JZColor(120, 168, 118));
        p->fillEllipse(x + 130, 370, 220, 160, JZColor(96, 146, 102));
    }
}

void MarioScene::renderWorld(JZPainter* p)
{
    m_map.draw(p, visibleWorld());
    m_coins.drawVisible(p, visibleWorld());
    m_enemies.drawVisible(p, visibleWorld());

    // 终点旗
    const int fx = kMapCols * kTile - 120;
    const int fy = 14 * kTile;
    p->setPen(JZPen(JZColor(230, 230, 240), 4));
    p->drawLine(fx, fy - 180, fx, fy);
    p->setBrush(JZBrush(JZColor(240, 80, 80)));
    p->fillRect(fx + 3, fy - 170, 60, 38, JZColor(240, 80, 80));

    m_player.draw(p);
    m_particles.draw(p, visibleWorld());
}

std::string MarioScene::debugText() const
{
    char buf[128];
    std::snprintf(buf, sizeof(buf), "\nStep %d  %s", m_step, m_auto ? "AUTO" : "Manual");
    return JZGameScene::debugText() + buf;
}

void MarioScene::renderHud(JZPainter* p)
{
    char buf[192];
    std::snprintf(buf, sizeof(buf), "SCORE %06d   COINS %02d   LIVES %d", m_score, m_collected, m_lives);
    p->setPen(JZPen(JZColor::White));
    p->drawText(12, 14, buf);

    p->setPen(JZPen(JZColor(20, 40, 60)));
    p->drawText(12, 34, m_auto ? "AUTO" : "Left/Right move, Space/Up jump, R restart");

    const int barX = 12, barY = 58, barW = 320, barH = 6;
    p->fillRect(barX, barY, barW, barH, JZColor(30, 60, 90));
    const double t = std::max(0.0, std::min(1.0, m_player.x / (kMapCols * kTile - 200.0)));
    p->fillRect(barX, barY, (int)(barW * t), barH, JZColor(250, 210, 60));
}
