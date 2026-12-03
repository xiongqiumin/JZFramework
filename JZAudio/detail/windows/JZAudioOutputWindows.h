#pragma once
#include <memory>
#include "detail/JZAudioOutputImpl.h"

// WASAPI 共享模式输出后端。COM/线程/环形缓冲全部藏在 Impl 里，
// 公共头文件不暴露任何 Windows/COM 类型。
class JZFRAMEWORK_API JZAudioOutputWindows : public JZAudioOutputImpl
{
public:
    explicit JZAudioOutputWindows(JZAudioOutput* parent);
    ~JZAudioOutputWindows();

    bool open(const JZAudioDeviceInfo& device) override;
    void close() override;
    void reset() override;
    bool write(const JZByteArray& data) override;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
