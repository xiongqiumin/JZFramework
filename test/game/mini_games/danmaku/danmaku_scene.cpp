#include "danmaku_scene.h"
#include "JZKeyEvent.h"
#include "JZImage.h"
#include "JZFont.h"
#include "JZSpriteItems.h"
#include "../particle_art.h"

#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <algorithm>

static constexpr double kPi = 3.14159265358979323846;

// ---- 纹理生成: 离屏画进 JZImage, 再转成显示用 JZPixmap (预转 PARGB) ----
// 弹幕里同一张图一帧要贴几百次, 必须走 pixmap 路径 (drawPixmap 零逐像素开销)。
static JZPixmap makeGlowTexture(const JZColor& core, const JZColor& halo, int size)
{
    JZImage img = JZImage::create(size, size);
    {
        JZPainter p(img);
        const int r = size / 2;
        for (int i = 3; i >= 1; --i) {          // 三层递减 alpha 的柔光
            const double t = (double)i / 3.0;   // 1.0 = 最外圈
            const int rr = (int)(r * t);
            JZColor c = halo;
            c.setRgba(c.red(), c.green(), c.blue(), (uint8_t)(30 + 60 * (1.0 - t)));
            p.fillEllipse(r - rr, r - rr, rr * 2, rr * 2, c);
        }
        const int cr = size / 5;                // 亮核
        p.fillEllipse(r - cr, r - cr, cr * 2, cr * 2, core);
    }
    return JZPixmap::fromImage(img);
}

// 速度由场景侧的 JZMotionLayer 并行数组持有 (见 danmaku_scene.h), 精灵本身不带。

// ============================================================================
// StarBullet: 继承示范 —— 旋转星形玉。
//   * 只重写虚钩子 onDraw 换外观 (save/变换/restore 仍归基类 draw 统一管);
//   * 自带两个玩法字段 (spin/spinSpd): 这就是"继承带派生状态", 也是
//     JZGameScene 必须持指针而不能按值存 vector<JZSprite> 的原因 (按值会切片)。
// ============================================================================
class StarBullet : public JZEllipseSprite
{
public:
    double spin = 0;      // 自转角 (度; 玩法层每逻辑步推进)
    double spinSpd = 6;   // 度/逻辑步

protected:
    void onDraw(JZPainter* p) const override
    {
        // 进入时局部原点已落在锚点处 (本类用中心锚 (0.5,0.5) => 直接以 (0,0) 为中心)
        const double r = width * 0.5;
        const double ri = r * 0.38;
        p->save();
        p->rotate(spin);
        p->setPen(JZPen(color, 2));
        for (int i = 0; i < 4; i++) {
            const double a = i * 90.0 * kPi / 180.0;
            p->drawLine((int)(std::cos(a) * ri), (int)(std::sin(a) * ri),
                        (int)(std::cos(a) * r), (int)(std::sin(a) * r));
        }
        p->fillEllipse((int)(-ri), (int)(-ri), (int)(ri * 2), (int)(ri * 2), color);
        p->restore();
    }
};

DanmakuScene::DanmakuScene()
    : JZGameScene()
{
    makeTextures();
    buildBossTree();
    std::srand((unsigned)::time(nullptr));
}

void DanmakuScene::enter(JZGameView* view)
{
    JZGameScene::enter(view);
    startLoop();                          // 场景自己管循环
}

void DanmakuScene::makeTextures()
{
    // 光弹: 青蓝柔光 + 白核 (环形弹共用 => 几百个精灵共享一张 pixmap)
    m_texGlow = makeGlowTexture(JZColor(220, 250, 255), JZColor(60, 140, 255), 22);

    // 玩家弹: 细长白梭
    {
        JZImage img = JZImage::create(6, 18);
        {
            JZPainter p(img);
            p.fillEllipse(0, 0, 6, 18, JZColor(160, 230, 255));
            p.fillEllipse(1, 5, 4, 8, JZColor::White);
        }
        m_texShot = JZPixmap::fromImage(img);
    }

    // 玩家座机 (朝上): 三角机身 + 后翼 + 尾焰 + 座舱
    {
        JZImage img = JZImage::create(48, 48);
        {
            JZPainter p(img);
            p.setPen(JZPen(JZColor(120, 220, 255), 2));
            p.drawLine(24, 4, 12, 40);
            p.drawLine(24, 4, 36, 40);
            p.drawLine(12, 40, 36, 40);
            p.drawLine(12, 40, 4, 30);
            p.drawLine(36, 40, 44, 30);
            p.setPen(JZPen(JZColor::Orange, 2));
            p.drawLine(20, 40, 20, 45);
            p.drawLine(28, 40, 28, 45);
            p.fillEllipse(21, 16, 6, 10, JZColor::Cyan);
        }
        m_texPlayer = JZPixmap::fromImage(img);
    }

    // Boss: 紫红圆角身躯 + 白眼 + 红瞳 + 嘴线
    {
        JZImage img = JZImage::create(128, 96);
        {
            JZPainter p(img);
            p.fillRoundRect(4, 4, 120, 88, 28, JZColor(90, 40, 110));
            p.setPen(JZPen(JZColor(220, 120, 255), 3));
            p.drawRoundRect(4, 4, 120, 88, 28);
            p.fillEllipse(28, 30, 24, 24, JZColor::White);
            p.fillEllipse(76, 30, 24, 24, JZColor::White);
            p.fillEllipse(36, 38, 8, 8, JZColor::Red);
            p.fillEllipse(84, 38, 8, 8, JZColor::Red);
            p.setPen(JZPen(JZColor(255, 180, 60), 2));
            p.drawLine(40, 72, 88, 72);
        }
        m_texBoss = JZPixmap::fromImage(img);
    }

    // 粒子图集: 4x2 柔光圆点, 不同颜色由 frame 选择。
    const MiniParticleArt& art = miniParticleArt();
    m_fx.setTexture(art.atlas, art.frames);
    m_fx.setCapacity(768);
}

// ---------------------------------------------------------------------------
// 钩子: 重新开始
// ---------------------------------------------------------------------------
void DanmakuScene::resetGame()
{
    int w = width(), h = height();
    m_px = w / 2.0;
    m_my = h - 80.0;
    m_bx = w / 2.0;
    m_by = 90.0;
    m_bossLevel = 0;
    m_bossMaxHp = 40;
    m_bossHp = m_bossMaxHp;
    m_score = 0;
    m_lives = 3;
    m_invuln = 0;
    m_fireCd = 0;
    m_spiralA = 0;
    m_bossT = 0;
    m_over = false;
    m_focus = false;
    // AI: 清黑板 (血量/节拍/冷却) 并让下一帧从根重新决策
    m_bossTree.blackboard().clear();
    m_bossTree.interrupt();
    m_enemyBullets.clear();
    m_playerShots.clear();
    m_fx.clear();
    m_actors.clear();
    m_lastReportScore = -1;
    m_lastReportLives = -1;
}

// ---------------------------------------------------------------------------
// 玩法: 固定步 update(dt) (弹幕密度与帧率解耦)
// ---------------------------------------------------------------------------
void DanmakuScene::update(double dt)
{
    JZGameScene::update(dt);   // 默认推进精灵层动画

    // 首帧尺寸就绪后初始化 (构造时 View 还没有尺寸)
    if (!m_initialized) {
        if (width() <= 0 || height() <= 0)
            return;
        m_initialized = true;
        resetGame();
    }

    // 输入改成逻辑步轮询 (场景不是焦点控件, 收不到 key 事件)
    m_focus = isKeyDown(JZKey::Key_Shift);
    if (justPressed(JZKey::Key_R) || justPressed(JZKey::Key_Return)) {
        if (m_over || !logicActive()) {
            resetGame();
            restartLogic();
        }
    }

    int w = width(), h = height();

    // ---- 特效 (game over 也继续放完) ----
    m_fx.update(dt);

    if (m_over) {
        reportState();
        return;
    }

    // ---- 玩家 ----
    const double spd = m_focus ? 2.4 : 5.5;   // 精准模式减速 (判定点更值钱)
    if (isKeyDown(JZKey::Key_Left)  || isKeyDown(JZKey::Key_A)) m_px -= spd;
    if (isKeyDown(JZKey::Key_Right) || isKeyDown(JZKey::Key_D)) m_px += spd;
    if (isKeyDown(JZKey::Key_Up)    || isKeyDown(JZKey::Key_W)) m_my -= spd;
    if (isKeyDown(JZKey::Key_Down)  || isKeyDown(JZKey::Key_S)) m_my += spd;
    m_px = std::max(20.0, std::min(w - 20.0, m_px));
    m_my = std::max(30.0, std::min(h - 20.0, m_my));

    if (m_invuln > 0) m_invuln--;
    if (m_fireCd > 0) m_fireCd--;
    if (isKeyDown(JZKey::Key_Space) && m_fireCd == 0) {
        firePlayer();
        m_fireCd = 5;
    }

    // ---- Boss 走位 (横向正弦 + 轻微浮动) ----
    m_bossT++;
    m_bx = w / 2.0 + std::sin(m_bossT * 0.012) * (w * 0.30);
    m_by = 90.0 + std::sin(m_bossT * 0.007) * 24.0;

    // ---- Boss 决策: 用 JZBehaviorUtility 挑一种弹幕打一轮 (见 buildBossTree) ----
    // 血量比例与冷却都进黑板, 每个逻辑步推进一次; 一轮打满后自动重新评分。
    m_bossTree.blackboard().setDouble(
        "hp01", (double)m_bossHp / (double)(m_bossMaxHp > 0 ? m_bossMaxHp : 1));
    tickPatternCooldowns();
    m_bossTree.tick(dt);

    // ---- 敌弹移动 + 出界清理 ----
    // 速度在层的并行数组里 (m_enemyBullets.motion[i] 属于 m_enemyBullets[i])。
    for (size_t i = 0; i < m_enemyBullets.size(); ++i) {
        JZSprite* s = m_enemyBullets[i];
        const JZMotion& mo = m_enemyBullets.motion[i];
        s->x += mo.vx;
        s->y += mo.vy;
        if (StarBullet* st = dynamic_cast<StarBullet*>(s))
            st->spin += st->spinSpd;
    }
    m_enemyBullets.removeIf([&](const JZSprite& s) {
        return s.alpha <= 0.0 || s.x < -40 || s.x > w + 40 || s.y < -40 || s.y > h + 40;
    });

    // ---- 玩家弹移动 ----
    m_playerShots.step();
    m_playerShots.removeIf([](const JZSprite& s) { return s.alpha <= 0.0 || s.y < -30; });

    // ---- 碰撞: 玩家弹 vs Boss (AABB) ----
    JZBody bossBody = JZBody::fromCenter(m_bx, m_by, 110, 80);
    m_playerShots.forEachOverlap(bossBody, [&](JZSprite& s) {
        s.alpha = 0;                       // 标记删除 (循环结束后统一清)
        m_bossHp--;
        explode(s.x, s.y, JZColor(255, 200, 120), 2);
    });
    m_playerShots.removeIf([](const JZSprite& s) { return s.alpha <= 0.0; });
    if (m_bossHp <= 0) {
        m_score += 500;
        explode(m_bx, m_by, JZColor(255, 120, 220), 18);
        m_bossLevel++;
        m_bossMaxHp = 40 + m_bossLevel * 25;
        m_bossHp = m_bossMaxHp;
        std::printf("[danmaku] BOSS DOWN level=%d score=%d\n", m_bossLevel, m_score);
        std::fflush(stdout);
        // interrupt() 只重置节点、不清黑板; 当前 pattern 的 session 必须在这里收掉,
        // 否则下一阶段会继承旧 patternTicks/fireCd, 节拍与冷却都乱。
        {
            JZBehaviorBoard& bb = m_bossTree.blackboard();
            bb.setBool("sessionOpen", false);
            bb.setInt("pattern", -1);
            bb.setDouble("patternTicks", 0.0);
            bb.setDouble("fireCd", 0.0);
        }
        m_bossTree.interrupt();          // 进入下一阶段: 立刻重新评估弹幕
    }

    // ---- 碰撞: 敌弹 vs 玩家 (小判定点; 无敌帧内只清弹不扣血) ----
    JZBody playerBody = JZBody::fromCenter(m_px, m_my, 7, 7);
    if (m_invuln == 0) {
        m_enemyBullets.forEachOverlap(playerBody, [&](JZSprite& s) {
            s.alpha = 0;
            if (m_invuln == 0)              // 一批弹同时命中只算一次
                hitPlayer();
        });
        m_enemyBullets.removeIf([](const JZSprite& s) { return s.alpha <= 0.0; });
    }

    reportState();
}

// ---------------------------------------------------------------------------
// 发射 / 弹幕 pattern
// ---------------------------------------------------------------------------
void DanmakuScene::firePlayer()
{
    auto& s = m_playerShots.create<JZPixmapSprite>();
    s.texture = m_texShot;
    s.width = 6;
    s.height = 18;
    s.hitRadius = 5.0;
    s.anchorX = 0.5;
    s.anchorY = 0.5;
    s.z = 1;
    s.x = m_px - 10;
    s.y = m_my - 16;
    m_playerShots.motion.back().vy = -13;

    auto& s2 = m_playerShots.create<JZPixmapSprite>();
    s2 = s;                                 // 同一份配置, 只改 x
    s2.x = m_px + 10;
    m_playerShots.motion.back().vy = -13;

    JZParticleDesc muzzle;
    muzzle.frame = miniParticleArt().cyan;
    muzzle.lifeMin = 0.08;
    muzzle.lifeMax = 0.16;
    muzzle.speedMin = 30;
    muzzle.speedMax = 90;
    muzzle.spread = 120;
    muzzle.angle = -90;
    muzzle.size0 = 4;
    muzzle.size1 = 0;
    muzzle.alpha0 = 220;
    muzzle.alpha1 = 0;
    m_fx.burst(3, m_px, m_my - 18, muzzle);
}

// 环形弹: 从 Boss 中心整圈扩散 (纹理玉)
void DanmakuScene::spawnRing(int count, double speed)
{
    if ((int)m_enemyBullets.size() >= kMaxBullets)
        return;
    const double base = (double)(std::rand() % 3600) / 10.0;
    for (int i = 0; i < count; i++) {
        const double a = (base + 360.0 * i / count) * kPi / 180.0;
        auto& s = m_enemyBullets.create<JZPixmapSprite>();
        JZMotion& mo = m_enemyBullets.motion.back();
        s.texture = m_texGlow;
        s.width = 22;
        s.height = 22;
        s.hitRadius = 10.0;     // 精确判定: 圆形弹 (AABB 只是粗筛)
        s.anchorX = 0.5;
        s.anchorY = 0.5;
        s.z = 0;
        s.x = m_bx + std::cos(a) * 30.0;
        s.y = m_by + std::sin(a) * 30.0;
        mo.vx = std::cos(a) * speed;
        mo.vy = std::sin(a) * speed;
    }
}

// 瞄准弹: 朝玩家方向的扇形 (程序化椭圆玉 + 描边)
void DanmakuScene::spawnAimed(int count, double speed)
{
    if ((int)m_enemyBullets.size() >= kMaxBullets)
        return;
    const double base = std::atan2(m_my - m_by, m_px - m_bx);
    for (int i = 0; i < count; i++) {
        const double a = base + (i - (count - 1) / 2.0) * 0.13;
        auto& s = m_enemyBullets.create<JZEllipseSprite>();
        JZMotion& mo = m_enemyBullets.motion.back();
        s.width = 14;
        s.height = 14;
        s.hitRadius = 7.0;
        s.anchorX = 0.5;
        s.anchorY = 0.5;
        s.color = JZColor(255, 90, 180);
        s.borderColor = JZColor(255, 210, 245);
        s.borderWidth = 1;
        s.z = 0;
        s.x = m_bx;
        s.y = m_by;
        mo.vx = std::cos(a) * speed;
        mo.vy = std::sin(a) * speed;
    }
}

// 螺旋弹: 双臂匀速旋转 (派生类 StarBullet: 自转星形玉)
void DanmakuScene::spawnSpiral()
{
    if ((int)m_enemyBullets.size() >= kMaxBullets)
        return;
    for (int k = 0; k < 2; k++) {
        const double a = (m_spiralA + k * 180) * kPi / 180.0;
        auto& s = m_enemyBullets.create<StarBullet>();
        JZMotion& mo = m_enemyBullets.motion.back();
        s.width = 18;
        s.height = 18;
        s.hitRadius = 9.0;
        s.anchorX = 0.5;
        s.anchorY = 0.5;
        s.color = JZColor(140, 220, 255);
        s.borderColor = JZColor::White;
        s.borderWidth = 1;
        s.z = 0;
        s.x = m_bx + std::cos(a) * 26.0;
        s.y = m_by + std::sin(a) * 26.0;
        mo.vx = std::cos(a) * 2.6;
        mo.vy = std::sin(a) * 2.6;
        s.spin = (double)m_spiralA;
        s.spinSpd = 7;
    }
    m_spiralA += 23;
    if (m_spiralA >= 360) m_spiralA -= 360;
}

// ---------------------------------------------------------------------------
// Boss 决策: 用 JZBehaviorUtility 在三种弹幕里选一种, 打满 kPatternTicks 个逻辑步后
// 重新评分。评分 = 基础分 + 残血加权 - 冷却惩罚 + 小幅随机:
//   * 残血时螺旋/瞄准分高, 满血时环形略占优 ⇒ "阶段变化"不需要额外状态机;
//   * 刚用过的模式有冷却, 避免连续重复 (等价于旧的固定轮换, 但不会死板);
//   * 随机项只在小范围内扰动, 盖不过阶段加权。
// 为什么不用决策树: 三支是平权的, Selector 只会固定轮换; utility 才能把
// "血量/冷却"这些东西连续地折进同一个选择里。
// ---------------------------------------------------------------------------
const char* DanmakuScene::patternName(int pattern)
{
    static const char* const kNames[PatCount] = { "ring", "aimed", "spiral" };
    return (pattern >= 0 && pattern < PatCount) ? kNames[pattern] : "?";
}

std::string DanmakuScene::cooldownKey(int pattern)
{
    return std::string("cd.") + patternName(pattern);
}

void DanmakuScene::buildBossTree()
{
    auto* plan = new JZBehaviorUtility("bossPattern");
    plan->setMinScore(-1e9);       // 评分含冷却惩罚可能为负, 但永远得选出一个
    for (int i = 0; i < PatCount; ++i) {
        plan->add(patternName(i),
                  [this, i](JZBehaviorTree& tree) { return scorePattern(tree, i); },
                  [this, i](JZBehaviorTree& tree, double) { return tickPattern(tree, i); });
    }
    m_bossTree.setRoot(plan);
}

double DanmakuScene::scorePattern(JZBehaviorTree& tree, int pattern) const
{
    const JZBehaviorBoard& bb = tree.blackboard();
    const double hp = bb.doubleValue("hp01", 1.0);     // 1 = 满血, 0 = 濒死
    double score = 1.0;
    if (pattern == PatRing)
        score = 1.00 + 0.15 * hp;                     // 满血时的主力
    else if (pattern == PatAimed)
        score = 1.00 + 0.60 * (1.0 - hp);             // 越残血越想点名
    else
        score = 0.95 + 1.30 * (1.0 - hp);             // 螺旋: 后期最凶
    score -= bb.doubleValue(cooldownKey(pattern), 0.0) * 0.01;
    score += (std::rand() % 100) * 0.006;             // 0 ~ 0.6 的小扰动
    return score;
}

// 打一轮当前弹幕。第一次进入本轮时清节拍 (utility 选中后连续调用本回调,
// 靠黑板的 sessionOpen 分辨"新一轮"和"继续")。
JZBehaviorStatus DanmakuScene::tickPattern(JZBehaviorTree& tree, int pattern)
{
    JZBehaviorBoard& bb = tree.blackboard();
    if (!bb.boolValue("sessionOpen", false)) {
        bb.setBool("sessionOpen", true);
        bb.setInt("pattern", pattern);
        bb.setDouble("patternTicks", 0.0);
        bb.setDouble("fireCd", 0.0);
        std::printf("[danmaku] boss pattern=%s\n", patternName(pattern));
        std::fflush(stdout);
    }

    bb.addDouble("patternTicks", 1.0);
    if (bb.doubleValue("fireCd", 0.0) > 0.0)
        bb.addDouble("fireCd", -1.0);

    if (bb.doubleValue("fireCd", 0.0) <= 0.0) {
        if (pattern == PatRing) { spawnRing(18, 2.3); bb.setDouble("fireCd", 26.0); }
        else if (pattern == PatAimed) { spawnAimed(5, 3.0); bb.setDouble("fireCd", 14.0); }
        else { spawnSpiral(); bb.setDouble("fireCd", 2.0); }
    }

    if (bb.doubleValue("patternTicks", 0.0) >= (double)kPatternTicks) {
        bb.setBool("sessionOpen", false);             // 本轮结束, 下次重开节拍
        bb.setDouble(cooldownKey(pattern), (double)kPatternCooldown);
        return JZBehaviorStatus::Success;                   // utility 下一帧重新评分
    }
    return JZBehaviorStatus::Running;                       // 还没打完, 下一帧继续
}

void DanmakuScene::tickPatternCooldowns()
{
    JZBehaviorBoard& bb = m_bossTree.blackboard();
    for (int i = 0; i < PatCount; ++i) {
        const std::string key = cooldownKey(i);
        const double left = bb.doubleValue(key, 0.0);
        if (left > 0.0)
            bb.setDouble(key, left > 1.0 ? left - 1.0 : 0.0);
    }
}

// 爆炸火花: 粒子池, 扩散 + 淡出 (不再逐火花建 JZSprite)
void DanmakuScene::explode(double x, double y, const JZColor& c, int n)
{
    const MiniParticleArt& art = miniParticleArt();
    int frame = art.orange;
    if (c.blue() > 180 && c.red() < 180)
        frame = art.cyan;
    else if (c.red() > 220 && c.blue() > 160)
        frame = art.magenta;
    else if (c.red() > 220 && c.green() > 170)
        frame = art.yellow;

    JZParticleDesc d;
    d.frame = frame;
    d.lifeMin = 0.28;
    d.lifeMax = 0.58;
    d.speedMin = 40;
    d.speedMax = 150;
    d.spread = 360;
    d.gravity = 40;
    d.drag = 1.8;
    d.size0 = 5;
    d.size1 = 0;
    d.alpha0 = 235;
    d.alpha1 = 0;
    m_fx.burst(n, x, y, d);
}

void DanmakuScene::hitPlayer()
{
    m_lives--;
    m_invuln = 120;   // ~2s 无敌
    explode(m_px, m_my, JZColor(120, 220, 255), 12);
    if (m_lives <= 0) {
        m_lives = 0;
        m_over = true;
    }
}

// ---------------------------------------------------------------------------
// 裁判输出 (与 shooter 同一套风格: 分数/命数一变一行)
// ---------------------------------------------------------------------------
void DanmakuScene::reportState()
{
    auto now = std::chrono::steady_clock::now();
    if (m_score != m_lastReportScore || m_lives != m_lastReportLives) {
        std::printf("[danmaku] score=%d lives=%d\n", m_score, m_lives);
        m_lastReportScore = m_score;
        m_lastReportLives = m_lives;
        m_lastReportAt = now;
    } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastReportAt).count() >= 2000) {
        std::printf("[danmaku] alive score=%d lives=%d over=%d\n", m_score, m_lives, m_over ? 1 : 0);
        m_lastReportAt = now;
    }
    if (m_over) {
        std::printf("[danmaku] GAME OVER score=%d\n", m_score);
    }
    std::fflush(stdout);
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// 渲染: 场景 paintEvent 调用
// ---------------------------------------------------------------------------
void DanmakuScene::render(JZPainter* p)
{
    const int w = width(), h = height();
    p->fillRect(0, 0, w, h, JZColor(8, 10, 24));

    // 简易星野 (纯装饰, 位置随手撒)
    for (int i = 0; i < 60; i++) {
        const int sx = (i * 137 + 29) % w;
        const int sy = (i * 89 + 13) % h;
        p->fillRect(sx, sy, 1, 1, JZColor(70, 80, 120));
    }

    // 四层 scene 依次画 (z 在各自 scene 内排)
    m_enemyBullets.draw(p);
    m_playerShots.draw(p);

    // actors 每帧重建 (绘制队列用法): Boss + 玩家
    m_actors.clear();
    {
        auto& boss = m_actors.create<JZPixmapSprite>();
        boss.texture = m_texBoss;
        boss.width = 128;
        boss.height = 96;
        boss.anchorX = 0.5;
        boss.anchorY = 0.5;
        boss.x = m_bx;
        boss.y = m_by;
        boss.z = 1;
    }
    if (!m_over) {
        auto& pl = m_actors.create<JZPixmapSprite>();
        pl.texture = m_texPlayer;
        pl.width = 48;
        pl.height = 48;
        pl.anchorX = 0.5;
        pl.anchorY = 0.5;
        pl.x = m_px;
        pl.y = m_my;
        pl.z = 1;
        // 受击无敌时隐藏式闪烁 (整帧隐藏)
        pl.visible = !(m_invuln > 0 && ((m_invuln / 5) % 2 == 0));
    }
    m_actors.draw(p);

    m_fx.draw(p, JZBody(0, 0, w, h));

    // 判定点 (精准模式下显示: 弹幕游戏的"真正的你")
    if (m_focus && !m_over) {
        p->fillEllipse((int)m_px - 3, (int)m_my - 3, 6, 6, JZColor::Cyan);
        p->setPen(JZPen(JZColor(255, 255, 255, 160), 1));
        p->drawEllipse((int)m_px - 7, (int)m_my - 7, 14, 14);
    }

    drawHud(p);
    if (m_over) drawOverlay(p);
    else if (!errorMessage().empty()) drawErrorOverlay(p);
}

std::string DanmakuScene::debugText() const
{
    const int pat = (int)m_bossTree.blackboard().intValue("pattern", -1);
    char buf[160];
    std::snprintf(buf, sizeof(buf), "\nBullets %zu  Shots %zu  FX %zu  BossBT %s",
                  m_enemyBullets.size(), m_playerShots.size(), m_fx.activeCount(),
                  pat >= 0 ? patternName(pat) : "-");
    return JZGameScene::debugText() + buf;
}

void DanmakuScene::drawHud(JZPainter* p)
{
    char buf[128];

    std::snprintf(buf, sizeof(buf), "SCORE:%d  LIVES:%d  BOSS LV:%d",
                  m_score, m_lives, m_bossLevel);
    p->setPen(JZPen(JZColor::White));
    p->drawText(12, 14, buf);

    // Boss 血条 (顶部居中)
    const int bw = 240, bh = 10;
    const int bx = (width() - bw) / 2, by = 12;
    p->fillRect(bx, by, bw, bh, JZColor(40, 20, 50));
    const int fw = (int)((double)bw * m_bossHp / (m_bossMaxHp > 0 ? m_bossMaxHp : 1));
    p->fillRect(bx, by, fw, bh, JZColor(230, 80, 200));
    p->setPen(JZPen(JZColor(220, 120, 255), 1));
    p->drawRect(bx, by, bw, bh);

    p->setPen(JZPen(JZColor(150, 150, 170)));
    p->drawText(12, height() - 24,
        "Arrows/WASD move  Space fire  Shift focus(slow+hitbox)  R restart");
}

void DanmakuScene::drawOverlay(JZPainter* p)
{
    const int w = width(), h = height();
    p->fillRect(0, 0, w, h, JZColor(0, 0, 0, 150));
    p->setPen(JZPen(JZColor::Red, 3));
    p->setFont(JZFont(48));
    p->drawText(w / 2 - 150, h / 2 - 30, "GAME OVER");
    p->setPen(JZPen(JZColor::White));
    p->setFont(JZFont(20));
    p->drawText(w / 2 - 110, h / 2 + 20, ("score: " + std::to_string(m_score)).c_str());
    p->drawText(w / 2 - 110, h / 2 + 50, "press R / Enter to restart");
}

void DanmakuScene::drawErrorOverlay(JZPainter* p)
{
    const int w = width(), h = height();
    p->fillRect(0, 0, w, h, JZColor(0, 0, 0, 170));
    p->setPen(JZPen(JZColor::Red, 3));
    p->setFont(JZFont(40));
    p->drawText(w / 2 - 150, h / 2 - 40, "GAME STOPPED");
    p->setPen(JZPen(JZColor(255, 180, 180)));
    p->setFont(JZFont(18));
    p->drawText(w / 2 - 180, h / 2 + 10, errorMessage().c_str());
    p->setPen(JZPen(JZColor::White));
    p->setFont(JZFont(18));
    p->drawText(w / 2 - 130, h / 2 + 50, "press R / Enter to restart");
}
