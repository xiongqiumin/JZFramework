#ifndef JZ_CAMERA_DRIVER_DSHOW_H_
#define JZ_CAMERA_DRIVER_DSHOW_H_
#include <memory>
#include "JZCameraDriver.h"

// Windows DirectShow 摄像头驱动。Filter Graph:
//   Capture Device -> Sample Grabber -> Null Renderer
// 用 ISampleGrabber::GetCurrentBuffer 轮询取帧，正好对上 JZCameraDriver::capture()
// 的同步抓取语义（上层 JZCamera::start 已经在定时器线程里按 fps 调 capture）。
//
// 公共头不暴露 Windows/COM 类型，全部实现藏在 Impl 里（同 JZAudioInputWindows）。
// 注意：DirectShow 是 COM 套间模型，init/capture/deinit 应在同一线程调用；
// JZTimer 跑在 JZApplication 主线程，与 JZDriver::init() 同线程，满足此约束。
class JZFRAMEWORK_API JZCameraDriverDShow : public JZCameraDriver
{
public:
    JZCameraDriverDShow();
    ~JZCameraDriverDShow() override;

    bool init(const Config &cfg) override;
    void deinit() override;
    bool isInit() const override;

    bool setResolution(int width, int height) override;
    std::vector<Resolution> supportedResolutions() override;

    bool capture(JZCameraFrame &out) override;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

#endif // !JZ_CAMERA_DRIVER_DSHOW_H_
