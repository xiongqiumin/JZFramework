#include "JZAnimPlayer.h"

#include <algorithm>

void JZAnimPlayer::setClip(const JZAnimClip* clip, bool autoPlay)
{
    m_clip = clip;
    m_frame = 0;
    m_time = 0.0;
    m_finished = false;
    m_playing = autoPlay && m_clip && !m_clip->isEmpty();
}

void JZAnimPlayer::clear()
{
    m_clip = nullptr;
    resetProgress();
}

void JZAnimPlayer::play()
{
    if (!m_clip || m_clip->isEmpty())
        return;
    if (m_finished) {
        m_frame = 0;
        m_time = 0.0;
    }
    m_finished = false;
    m_playing = true;
}

void JZAnimPlayer::stop()
{
    m_playing = false;
}

void JZAnimPlayer::setFrame(int index)
{
    if (!m_clip || m_clip->frames.empty())
        return;
    m_frame = std::max(0, std::min(index, (int)m_clip->frames.size() - 1));
    m_time = 0.0;
    m_finished = false;
}

void JZAnimPlayer::setSpeed(double speed)
{
    m_speed = speed > 0.0 ? speed : 1.0;
}

void JZAnimPlayer::advance(double dt, const FrameFn& onFrameEntered)
{
    if (!m_playing || !m_clip || m_clip->frames.empty() || dt <= 0.0)
        return;

    m_time += dt * m_speed;
    // 限制单步最多切 1000 帧, 避免超大 dt 把逻辑卡死; 剩余时间直接丢弃。
    for (int guard = 0; guard < 1000 && m_playing; ++guard) {
        const double dur = m_clip->frames[m_frame].duration > 0.0
                         ? m_clip->frames[m_frame].duration : 0.1;
        if (m_time < dur)
            break;
        m_time -= dur;
        if (m_frame + 1 < (int)m_clip->frames.size()) {
            ++m_frame;
        } else if (m_clip->loop) {
            m_frame = 0;
        } else {
            m_frame = (int)m_clip->frames.size() - 1;
            m_playing = false;
            m_finished = true;
        }
        // 一帧一帧补发: dt 大到一次跨过好几帧时, 中间那些帧不会漏。
        if (onFrameEntered)
            onFrameEntered(m_frame);
    }

    // 没有跨帧的那一拍也要通知当前帧 (首帧事件 / 单帧动作)。
    if (onFrameEntered)
        onFrameEntered(m_frame);
}

const JZAnimFrame* JZAnimPlayer::frameData() const
{
    if (!m_clip || m_clip->frames.empty())
        return nullptr;
    if (m_frame < 0 || m_frame >= (int)m_clip->frames.size())
        return nullptr;
    return &m_clip->frames[m_frame];
}

void JZAnimPlayer::resetProgress()
{
    m_frame = 0;
    m_time = 0.0;
    m_finished = false;
    m_playing = false;
}
