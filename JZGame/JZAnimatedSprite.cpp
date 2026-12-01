#include "JZAnimatedSprite.h"
#include "JZPainter.h"

#include <algorithm>
#include <utility>

namespace {

// 绘制一帧: 处理 plist 的旋转与裁剪偏移。
void drawFrameImage(JZPainter* p, const JZPixmap& tex, const JZAnimFrame& f,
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

} // namespace

void JZAnimatedSprite::drawFrameAt(JZPainter* p, const JZPixmap& atlas,
                                   const JZAnimFrame& frame) const
{
    double w = 0, h = 0;
    effectiveSize(w, h);
    if (w <= 0 || h <= 0)
        return;
    const int ox = (int)(-anchorX * w);
    const int oy = (int)(-anchorY * h);
    p->setOpacity(alpha);
    drawFrameImage(p, atlas, frame, ox, oy, (int)w, (int)h);
}

void JZAnimatedSprite::setAnimation(const JZAnimClip* clip, bool autoPlay)
{
    m_player.setClip(clip, autoPlay);
    // 直接设 clip 属于旧接口, 清掉命名播放状态 (避免旧动作的事件/完成通知漏出来)
    m_actionName.clear();
    m_firedEvents.clear();
    m_actionFinishedFired = false;
}

void JZAnimatedSprite::play()
{
    const bool wasFinished = m_player.finished();
    m_player.play();
    if (wasFinished) {
        // 播完后再 play() 是重播: 事件与完成通知要能再发一次。
        std::fill(m_firedEvents.begin(), m_firedEvents.end(), 0);
        m_actionFinishedFired = false;
    }
}

void JZAnimatedSprite::stop()
{
    m_player.stop();
}

void JZAnimatedSprite::setFrame(int index)
{
    m_player.setFrame(index);
    std::fill(m_firedEvents.begin(), m_firedEvents.end(), 0);
    m_actionFinishedFired = false;
}

void JZAnimatedSprite::setAnimSpeed(double speed)
{
    m_player.setSpeed(speed);
}

void JZAnimatedSprite::advance(double dt)
{
    m_player.advance(dt, [this](int frame) { fireFrame(frame); });

    const JZSpriteAction* action = m_actions && !m_actionName.empty()
                                 ? m_actions->find(m_actionName) : nullptr;
    if (action && m_player.finished() && !m_actionFinishedFired) {
        m_actionFinishedFired = true;
        if (m_actionFinishedCb)
            m_actionFinishedCb(m_actionName);
    }
}

void JZAnimatedSprite::fireFrame(int frame)
{
    if (m_actionName.empty() || !m_actions)
        return;
    const JZSpriteAction* action = m_actions->find(m_actionName);
    if (!action)
        return;
    // 循环动画每绕回第 0 帧就是新一轮, 事件要能再发 (如每圈的脚步声/命中帧)。
    if (frame == 0 && m_player.clip() && m_player.clip()->loop)
        std::fill(m_firedEvents.begin(), m_firedEvents.end(), 0);
    if (frame < 0 || frame >= (int)m_firedEvents.size() || m_firedEvents[frame])
        return;
    const auto it = action->events.find(frame);
    if (it == action->events.end())
        return;
    m_firedEvents[frame] = 1;
    if (m_actionEventCb)
        m_actionEventCb(it->second, frame);
}

void JZAnimatedSprite::setActionSet(const JZSpriteActionSet* set)
{
    m_actions = set;
}

bool JZAnimatedSprite::playAction(const std::string& name)
{
    const JZSpriteAction* action = m_actions ? m_actions->find(name) : nullptr;
    if (!action || !action->clip || action->clip->isEmpty())
        return false;

    setAnimation(action->clip.get(), true);    // 清掉旧动作状态, 从头播
    m_player.setSpeed(action->speed);
    m_actionName = name;
    m_firedEvents.assign((size_t)action->clip->frameCount(), 0);
    m_actionFinishedFired = false;
    return true;
}

bool JZAnimatedSprite::isActionFinished() const
{
    return !m_actionName.empty() && m_player.finished();
}

void JZAnimatedSprite::setActionFinishedCallback(ActionCallback cb)
{
    m_actionFinishedCb = std::move(cb);
}

void JZAnimatedSprite::setActionEventCallback(EventCallback cb)
{
    m_actionEventCb = std::move(cb);
}

void JZAnimatedSprite::effectiveSize(double& w, double& h) const
{
    w = width;
    h = height;
    if (w > 0 && h > 0)
        return;

    // 优先用当前帧的原始画布尺寸 (plist 的 sourceSize), 其次帧源矩形。
    if (const JZAnimFrame* frame = m_player.frameData()) {
        if (frame->sourceW > 0 && frame->sourceH > 0) {
            w = frame->sourceW;
            h = frame->sourceH;
            return;
        }
        if (!frame->source.isEmpty()) {
            w = frame->source.width();
            h = frame->source.height();
            return;
        }
    }
    JZPixmapSprite::effectiveSize(w, h);
}

void JZAnimatedSprite::onDraw(JZPainter* p) const
{
    const JZAnimFrame* frame = m_player.frameData();
    const JZAnimClip* clip = m_player.clip();
    if (frame && clip && !clip->texture.isNull() && !frame->source.isEmpty()) {
        drawFrameAt(p, clip->texture, *frame);
        return;
    }
    JZPixmapSprite::onDraw(p);
}

JZRect JZAnimatedSprite::currentSourceRect() const
{
    return currentFrameData().source;
}

JZAnimFrame JZAnimatedSprite::currentFrameData() const
{
    if (const JZAnimFrame* frame = m_player.frameData())
        return *frame;
    return JZAnimFrame();
}
