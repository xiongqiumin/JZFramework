#pragma once
#include <memory>
#include "detail/JZAudioInputImpl.h"

// WASAPI 共享模式采集后端。COM/线程都在 Impl 内，公共头不暴露 Windows 类型。
class JZFRAMEWORK_API JZAudioInputWindows : public JZAudioInputImpl
{
public:
    explicit JZAudioInputWindows(JZAudioInput* parent);
    ~JZAudioInputWindows();

    bool open(const JZAudioDeviceInfo& device) override;
    void close() override;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
