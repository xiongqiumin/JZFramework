#include "JZAnimPlayer.h"

#include <algorithm>

void JZAnimPlayer::setClip(const JZAnimClip* clip, bool autoPlay)
{
    m_clip = clip;
    m_loop = clip ? clip->loop : false;
    m_frame = 0;
    m_time = 0.0;
    m_finished = false;
    m_playing = autoPlay && m_clip && !m_clip->isEmpty();
}

void JZAnimPlayer::clear()
{
    m_clip = nullptr;
    m_loop = false;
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
    // 逐帧补发: dt 大到一次跨过好几帧时, 中间帧事件不漏。
    // 不设帧数上限: 时间债必须按 clip 时长走完, 否则结束时间会偏晚。
    bool advanced = false;
    while (m_playing) {
        const double dur = m_clip->frames[m_frame].duration > 0.0
                         ? m_clip->frames[m_frame].duration : 0.1;
        if (m_time < dur)
            break;
        m_time -= dur;
        if (m_frame + 1 < (int)m_clip->frames.size()) {
            ++m_frame;
        } else if (m_loop) {
            m_frame = 0;
        } else {
            m_frame = (int)m_clip->frames.size() - 1;
            m_playing = false;
            m_finished = true;
        }
        advanced = true;
        if (onFrameEntered)
            onFrameEntered(m_frame);
    }

    // 没有跨帧的那一拍才通知当前帧 (首帧事件 / 单帧动作); 跨帧时上面已逐帧发过,
    // 再发一次会让同一帧的 hit/音效回调重复执行。
    if (!advanced && onFrameEntered)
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
