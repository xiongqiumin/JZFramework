#include "JZSprite.h"
#include "JZPainter.h"
#include "JZPen.h"

#include <algorithm>
#include <cmath>

JZSprite::~JZSprite() = default;

// 绘制一帧: 处理 plist 的旋转与裁剪偏移。
static void drawFrame(JZPainter* p, const JZPixmap& tex, const JZAnimFrame& f,
                      int ox, int oy, int iw, int ih)
{
    double dx = ox, dy = oy, dw = iw, dh = ih;
    if (!f.sourceColorRect.isEmpty() && f.sourceW > 0 && f.sourceH > 0) {
        const double sx = (double)iw / f.sourceW;
        const double sy = (double)ih / f.sourceH;
        // plist offset = 有效矩形中心 - 原图中心; 反推有效矩形左上角。
        const double left = f.offsetX + f.sourceW * 0.5 - f.sourceColorRect.width() * 0.5;
        const double top = f.offsetY + f.sourceH * 0.5 - f.sourceColorRect.height() * 0.5;
        dx = ox + left * sx;
        dy = oy + top * sy;
        dw = f.sourceColorRect.width() * sx;
        dh = f.sourceColorRect.height() * sy;
    }
    if (!f.rotated) {
        p->drawPixmap(tex, f.source, (int)dx, (int)dy, (int)dw, (int)dh);
        return;
    }
    // 图集里顺时针旋转了 90°, 绘制时反着转回来; 源矩形宽高互换。
    const double cx = dx + dw * 0.5;
    const double cy = dy + dh * 0.5;
    p->save();
    p->translate(cx, cy);
    p->rotate(-90);
    p->drawPixmap(tex, f.source, (int)(-dh * 0.5), (int)(-dw * 0.5),
                  (int)dh, (int)dw);
    p->restore();
}

static const JZPixmap* activeTexture(const JZSprite& s)
{
    auto clip = s.animation();
    if (clip && !clip->texture.isNull())
        return &clip->texture;
    return s.texture.isNull() ? nullptr : &s.texture;
}

void JZSprite::effectiveSize(double& w, double& h) const
{
    w = width;
    h = height;
    if (w > 0 && h > 0)
        return;

    const JZAnimFrame frame = currentFrameData();
    if (frame.sourceW > 0 && frame.sourceH > 0) {
        w = frame.sourceW;
        h = frame.sourceH;
    } else if (!frame.source.isEmpty()) {
        w = frame.source.width();
        h = frame.source.height();
    } else if (const JZPixmap* tex = activeTexture(*this)) {
        w = tex->width();
        h = tex->height();
    }
}

void JZSprite::draw(JZPainter* p) const
{
    if (!p || !visible || alpha <= 0.0)
        return;

    double w = 0, h = 0;
    effectiveSize(w, h);
    if (w <= 0 || h <= 0)
        return;

    // 模板方法: 状态与变换的统一管线, 子类只碰 onDraw
    p->save();
    p->translate(x, y);
    if (rotation != 0.0)
        p->rotate(rotation);
    if (scaleX != 1.0 || scaleY != 1.0)
        p->scale(scaleX, scaleY);
    // 绕锚点水平镜像: 放在缩放之后, 翻转的是"最终外观", 不影响缩放语义。
    if (flipX)
        p->scale(-1.0, 1.0);
    onDraw(p);
    p->restore();
}

void JZSprite::onDraw(JZPainter* p) const
{
    double w = 0, h = 0;
    effectiveSize(w, h);
    if (w <= 0 || h <= 0)
        return;

    const JZAnimFrame frame = currentFrameData();
    const JZRect src = frame.source;

    // 整体不透明度: 贴图/矩形/椭圆/描边统一走 painter 的 opacity 通道
    // (draw() 外层有 save/restore, 这里设的值不会漏到别的精灵上)。
    p->setOpacity(alpha);

    // 锚点对齐: 把几何左上角从局部原点挪到锚点处 ((0,0)=左上角 与 Rect 语义一致)
    const int ox = (int)(-anchorX * w);
    const int oy = (int)(-anchorY * h);
    const int iw = (int)w;
    const int ih = (int)h;

    // 贴图路径: 预转 PARGB, 零逐像素开销; 有活动动画时按当前帧从图集取块。
    if (!src.isEmpty() && m_anim && !m_anim->texture.isNull()) {
        drawFrame(p, m_anim->texture, frame, ox, oy, iw, ih);
        return;
    }
    if (const JZPixmap* tex = activeTexture(*this)) {
        p->drawPixmap(*tex, ox, oy, iw, ih);
        return;
    }

    // 程序化图形: alpha 已由 painter 的 opacity 施加, 颜色自带的 alpha 照常保留。
    if (shape == Ellipse) {
        p->fillEllipse(ox, oy, iw, ih, color);
        if (borderWidth > 0) {
            p->setPen(JZPen(borderColor, borderWidth));
            p->drawEllipse(ox, oy, iw, ih);
        }
    } else {
        p->fillRect(ox, oy, iw, ih, color);
        if (borderWidth > 0) {
            p->setPen(JZPen(borderColor, borderWidth));
            p->drawRect(ox, oy, iw, ih);
        }
    }
}

JZBody JZSprite::body() const
{
    double w = 0, h = 0;
    effectiveSize(w, h);

    // 负缩放按"镜像"处理: 尺寸取绝对值, 方向并进 leftFactor/topFactor ——
    // 否则 w*scaleX 会算出负宽度, intersects() 直接失效。
    const double sw = w * std::fabs(scaleX);
    const double sh = h * std::fabs(scaleY);
    // 两种翻转叠加 = 不翻 (draw(): rotate/scale 之后再 flipX 做 scale(-1,1))。
    const bool mirrorX = (scaleX < 0) != flipX;
    const bool mirrorY = (scaleY < 0);
    const double leftFactor = mirrorX ? (1.0 - anchorX) : anchorX;
    const double topFactor = mirrorY ? (1.0 - anchorY) : anchorY;
    return JZBody(x - leftFactor * sw, y - topFactor * sh, sw, sh);
}

// ---- 序列动画 ----
void JZSprite::setAnimation(std::shared_ptr<const JZAnimClip> clip, bool autoPlay)
{
    m_anim = std::move(clip);
    m_animFrame = 0;
    m_animTime = 0.0;
    m_animFinished = false;
    m_animPlaying = autoPlay && m_anim && !m_anim->isEmpty();
    // 直接设 clip 属于旧接口, 清掉命名播放状态 (避免旧动作的事件/完成通知漏出来)
    m_actionName.clear();
    m_firedEvents.clear();
    m_actionFinishedFired = false;
}

void JZSprite::play()
{
    if (!m_anim || m_anim->isEmpty())
        return;
    if (m_animFinished) {
        m_animFrame = 0;
        m_animTime = 0.0;
    }
    m_animFinished = false;
    m_animPlaying = true;
}

void JZSprite::stop()
{
    m_animPlaying = false;
}

void JZSprite::setFrame(int index)
{
    if (!m_anim || m_anim->frames.empty())
        return;
    m_animFrame = std::max(0, std::min(index, (int)m_anim->frames.size() - 1));
    m_animTime = 0.0;
    m_animFinished = false;
}

void JZSprite::advance(double dt)
{
    if (!m_animPlaying || !m_anim || m_anim->frames.empty() || dt <= 0.0)
        return;

    const bool hasAction = !m_actionName.empty() && m_actions;
    const JZSpriteAction* action = hasAction ? m_actions->find(m_actionName) : nullptr;
    // 发某一帧的事件 (每帧只发一次; playAction 换动作时 m_firedEvents 会重置,
    // 所以旧动作没触发的事件不会再发出来 —— 例如"尸体继续命中")。
    auto fireFrame = [this, action](int frame) {
        if (!action || frame < 0 || frame >= (int)m_firedEvents.size() || m_firedEvents[frame])
            return;
        const auto it = action->events.find(frame);
        if (it == action->events.end())
            return;
        m_firedEvents[frame] = 1;
        if (m_actionEventCb)
            m_actionEventCb(it->second, frame);
    };

    m_animTime += dt * m_animSpeed;
    // 限制单步最多切 1000 帧, 避免超大 dt 把逻辑卡死; 剩余时间直接丢弃。
    for (int guard = 0; guard < 1000 && m_animPlaying; guard++) {
        const double dur = m_anim->frames[m_animFrame].duration > 0
                         ? m_anim->frames[m_animFrame].duration : 0.1;
        if (m_animTime < dur)
            break;
        m_animTime -= dur;
        if (m_animFrame + 1 < (int)m_anim->frames.size()) {
            m_animFrame++;
        } else if (m_anim->loop) {
            m_animFrame = 0;
        } else {
            m_animFrame = (int)m_anim->frames.size() - 1;
            m_animPlaying = false;
            m_animFinished = true;
        }
        // 一帧一帧补发: dt 大到一次跨过好几帧时, 中间那些帧的事件不会丢。
        fireFrame(m_animFrame);
    }

    // 没有跨帧的那一拍也要发当前帧的事件 (首帧事件 / 单帧动作)。
    fireFrame(m_animFrame);

    if (action && m_animFinished && !m_actionFinishedFired) {
        m_actionFinishedFired = true;
        if (m_actionFinishedCb)
            m_actionFinishedCb(m_actionName);
    }
}

void JZSprite::setActionSet(std::shared_ptr<const JZSpriteActionSet> set)
{
    m_actions = std::move(set);
}

bool JZSprite::playAction(const std::string& name)
{
    const JZSpriteAction* action = m_actions ? m_actions->find(name) : nullptr;
    if (!action || !action->clip || action->clip->isEmpty())
        return false;

    setAnimation(action->clip, true);          // 清掉旧动作状态, 从头播
    setAnimSpeed(action->speed);
    m_actionName = name;
    m_firedEvents.assign((size_t)action->clip->frameCount(), 0);
    m_actionFinishedFired = false;
    return true;
}

void JZSprite::setActionFinishedCallback(ActionCallback cb)
{
    m_actionFinishedCb = std::move(cb);
}

void JZSprite::setActionEventCallback(EventCallback cb)
{
    m_actionEventCb = std::move(cb);
}

JZAnimFrame JZSprite::currentFrameData() const
{
    if (m_anim && !m_anim->frames.empty() &&
        m_animFrame >= 0 && m_animFrame < (int)m_anim->frames.size())
        return m_anim->frames[m_animFrame];
    return JZAnimFrame();
}

JZRect JZSprite::currentSourceRect() const
{
    return currentFrameData().source;
}
