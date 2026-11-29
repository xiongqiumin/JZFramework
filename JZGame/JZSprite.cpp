#include "JZSprite.h"
#include "JZPainter.h"
#include "JZPen.h"

#include <algorithm>

JZSprite::~JZSprite() = default;

static const JZPixmap* activeTexture(const JZSprite& s)
{
    auto clip = s.animation();
    if (clip && !clip->texture.isNull())
        return &clip->texture;
    return s.texture.isNull() ? nullptr : &s.texture;
}

void JZSprite::draw(JZPainter* p) const
{
    if (!p || !visible || alpha <= 0.0)
        return;

    double w = width, h = height;
    const JZRect src = currentSourceRect();
    if ((w <= 0 || h <= 0)) {
        if (!src.isEmpty()) {
            w = src.width();
            h = src.height();
        } else if (const JZPixmap* tex = activeTexture(*this)) {
            w = tex->width();
            h = tex->height();
        }
    }
    if (w <= 0 || h <= 0)
        return;

    // 模板方法: 状态与变换的统一管线, 子类只碰 onDraw
    p->save();
    p->translate(x, y);
    if (rotation != 0.0)
        p->rotate(rotation);
    if (scaleX != 1.0 || scaleY != 1.0)
        p->scale(scaleX, scaleY);
    onDraw(p);
    p->restore();
}

void JZSprite::onDraw(JZPainter* p) const
{
    double w = width, h = height;
    const JZRect src = currentSourceRect();
    if ((w <= 0 || h <= 0)) {
        if (!src.isEmpty()) {
            w = src.width();
            h = src.height();
        } else if (const JZPixmap* tex = activeTexture(*this)) {
            w = tex->width();
            h = tex->height();
        }
    }
    if (w <= 0 || h <= 0)
        return;

    // 锚点对齐: 把几何左上角从局部原点挪到锚点处 ((0,0)=左上角 与 Rect 语义一致)
    const int ox = (int)(-anchorX * w);
    const int oy = (int)(-anchorY * h);
    const int iw = (int)w;
    const int ih = (int)h;

    // 贴图路径: 预转 PARGB, 零逐像素开销; 有活动动画时按当前帧从图集取块。
    if (!src.isEmpty() && m_anim && !m_anim->texture.isNull()) {
        p->drawPixmap(m_anim->texture, src, ox, oy, iw, ih);
        return;
    }
    if (const JZPixmap* tex = activeTexture(*this)) {
        p->drawPixmap(*tex, ox, oy, iw, ih);
        return;
    }

    JZColor c = color;
    c.setRgba(c.red(), c.green(), c.blue(), (uint8_t)(c.alpha() * alpha));
    if (shape == Ellipse) {
        p->fillEllipse(ox, oy, iw, ih, c);
        if (borderWidth > 0) {
            JZColor bc = borderColor;
            bc.setRgba(bc.red(), bc.green(), bc.blue(), (uint8_t)(bc.alpha() * alpha));
            p->setPen(JZPen(bc, borderWidth));
            p->drawEllipse(ox, oy, iw, ih);
        }
    } else {
        p->fillRect(ox, oy, iw, ih, c);
        if (borderWidth > 0) {
            JZColor bc = borderColor;
            bc.setRgba(bc.red(), bc.green(), bc.blue(), (uint8_t)(bc.alpha() * alpha));
            p->setPen(JZPen(bc, borderWidth));
            p->drawRect(ox, oy, iw, ih);
        }
    }
}

JZBody JZSprite::body() const
{
    double w = width, h = height;
    const JZRect src = currentSourceRect();
    if (w <= 0 || h <= 0) {
        if (!src.isEmpty()) {
            w = src.width();
            h = src.height();
        } else if (const JZPixmap* tex = activeTexture(*this)) {
            w = tex->width();
            h = tex->height();
        }
    }
    const double sw = w * scaleX;
    const double sh = h * scaleY;
    return JZBody(x - anchorX * sw, y - anchorY * sh, sw, sh);
}

// ---- 序列动画 ----
void JZSprite::setAnimation(std::shared_ptr<const JZAnimClip> clip, bool autoPlay)
{
    m_anim = std::move(clip);
    m_animFrame = 0;
    m_animTime = 0.0;
    m_animFinished = false;
    m_animPlaying = autoPlay && m_anim && !m_anim->isEmpty();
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
    }
}

JZRect JZSprite::currentSourceRect() const
{
    if (m_anim && !m_anim->frames.empty() &&
        m_animFrame >= 0 && m_animFrame < (int)m_anim->frames.size())
        return m_anim->frames[m_animFrame].source;
    return JZRect();
}
