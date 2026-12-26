// JZCamera 拍照测试 (Windows 真机摄像头, DirectShow 后端)。
//
// 覆盖的东西(都是"编译进去了但没被跑过"的那条链):
//   1) 驱动注册: JZApplication 构造里 JZDriver::init() 装了 DShow 驱动单例;
//   2) open + capture: 打开系统默认摄像头抓一帧, 校验宽高 / 像素字节数 / 格式;
//   3) 拍照落盘: 像素转 RGBA -> JZImage::save(), 存 png/jpg 并回读校验;
//   4) setResolution: 换档重建 Filter Graph 后还能再抓一帧;
//   5) 连续采集: start(10) 走 JZTimer 出帧, sigFrameReady 能收到多帧;
//   6) 关闭态: 未 open 时 capture/setResolution/start 都返回 false, 不崩。
//
// 需要本机有视频采集设备, 所以**不注册 ctest**(同 test/test_ble_win): 手动跑
//   build/test/bin/Debug/test_camera.exe [--test JZCamera.capture_save_photo]
// 退出码非 0 = 有失败项; 照片落在 exe 边的 camera_out/ 供肉眼确认。
#include "JZTest.h"
#include "JZApplication.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZThread.h"
#include "JZImage.h"
#include "JZCamera.h"
#include "JZCameraDriver.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

namespace
{

// 一帧像素 -> RGBA8888。只覆盖 DShow 后端可能协商到的三种未压缩格式
// (见 JZCameraDriverDShow.cpp 的 formatOf); JPEG/YUV422 这里不用, 直接判失败。
std::vector<uint8_t> frameToRgba(const JZCameraFrame &f)
{
    std::vector<uint8_t> out;
    const int w = f.width(), h = f.height();
    if (w <= 0 || h <= 0 || !f.data())
        return out;

    const char *src = f.data();
    const size_t n = (size_t)w * h;
    out.resize(n * 4);
    uint8_t *dst = out.data();

    switch (f.format())
    {
    case JZCameraFrame::RGB888:
        for (size_t i = 0; i < n; ++i)
        {
            dst[i * 4 + 0] = (uint8_t)src[i * 3 + 0];
            dst[i * 4 + 1] = (uint8_t)src[i * 3 + 1];
            dst[i * 4 + 2] = (uint8_t)src[i * 3 + 2];
            dst[i * 4 + 3] = 255;
        }
        break;
    case JZCameraFrame::RGB565:
        for (size_t i = 0; i < n; ++i)
        {
            const uint16_t v = (uint16_t)((uint8_t)src[i * 2] | ((uint16_t)(uint8_t)src[i * 2 + 1] << 8));
            const int r = (v >> 11) & 0x1f, g = (v >> 5) & 0x3f, b = v & 0x1f;
            dst[i * 4 + 0] = (uint8_t)((r * 255 + 15) / 31);
            dst[i * 4 + 1] = (uint8_t)((g * 255 + 31) / 63);
            dst[i * 4 + 2] = (uint8_t)((b * 255 + 15) / 31);
            dst[i * 4 + 3] = 255;
        }
        break;
    case JZCameraFrame::GRAY8:
        for (size_t i = 0; i < n; ++i)
        {
            const uint8_t y = (uint8_t)src[i];
            dst[i * 4 + 0] = dst[i * 4 + 1] = dst[i * 4 + 2] = y;
            dst[i * 4 + 3] = 255;
        }
        break;
    default:
        out.clear();
        break;
    }
    return out;
}

// 起流后头几帧可能还没进 Sample Grabber 的缓冲, 这里小步重试。
bool captureWithRetry(JZCamera &cam, JZCameraFrame &frame, int tries = 30)
{
    for (int i = 0; i < tries; ++i)
    {
        if (cam.capture(frame) && frame.width() > 0 && frame.height() > 0)
            return true;
        JZThread::msleep(50);
    }
    return false;
}

int meanBrightness(const std::vector<uint8_t> &rgba)
{
    if (rgba.empty())
        return 0;
    long long sum = 0;
    const size_t pixels = rgba.size() / 4;
    for (size_t i = 0; i < pixels; ++i)
        sum += rgba[i * 4 + 0] + rgba[i * 4 + 1] + rgba[i * 4 + 2];
    return (int)(sum / (long long)pixels / 3);
}

// ---- 用例 1: 驱动单例已装好 ----
// 只断言"单例非空": JZApplication 构造里的 JZDriver::init() 负责装 (Windows 装 DShow 后端)。
// 不检查 isInit() —— 那个状态取决于有没有用例已经 open 过摄像头, 而 --test 过滤会改执行顺序。
bool driver_installed()
{
    JZCameraDriver *drv = JZCameraDriver::instance();
    JZ_TEST_TRUE(drv != nullptr);
    return true;
}

// ---- 用例 2: 打开默认摄像头抓一帧, 看元数据 ----
bool open_and_capture()
{
    JZCamera cam;
    JZCameraDriver::Config cfg;
    cfg.frameWidth = 640;
    cfg.frameHeight = 480;

    JZ_TEST_TRUE(cam.open(cfg));
    JZ_TEST_TRUE(cam.isOpen());

    JZCameraFrame frame;
    JZ_TEST_TRUE(captureWithRetry(cam, frame));
    JZ_TEST_GT(frame.width(), 0);
    JZ_TEST_GT(frame.height(), 0);
    JZ_TEST_TRUE(frame.data() != nullptr);

    // 未压缩格式: dataSize 应等于 宽*高*每像素字节数
    JZ_TEST_GT(frame.bytesPerPixel(), 0);
    JZ_TEST_EQ(frame.width() * frame.height() * frame.bytesPerPixel(), frame.dataSize());

    const std::vector<uint8_t> rgba = frameToRgba(frame);
    JZ_TEST_FALSE(rgba.empty());
    std::printf("  [info] %dx%d format=%d bpp=%d 平均亮度=%d\n", frame.width(), frame.height(),
                (int)frame.format(), frame.bytesPerPixel(), meanBrightness(rgba));

    cam.close();
    JZ_TEST_FALSE(cam.isOpen());
    JZ_TEST_FALSE(cam.capture(frame));   // 关闭后再抓不该成功
    return true;
}

// ---- 用例 3: 拍一张照存盘, 并回读校验 ----
bool capture_save_photo()
{
    JZCamera cam;
    JZCameraDriver::Config cfg;
    cfg.frameWidth = 640;
    cfg.frameHeight = 480;
    JZ_TEST_TRUE(cam.open(cfg));

    JZCameraFrame frame;
    JZ_TEST_TRUE(captureWithRetry(cam, frame));

    const std::vector<uint8_t> rgba = frameToRgba(frame);
    JZ_TEST_FALSE(rgba.empty());
    JZImage img = JZImage::fromRGBA(rgba.data(), frame.width(), frame.height());
    JZ_TEST_FALSE(img.isNull());
    JZ_TEST_EQ(frame.width(), img.width());
    JZ_TEST_EQ(frame.height(), img.height());

    // 落 exe 边的 camera_out/: 裸文件名是"当前工作目录"(手动跑时常常是仓库根), 会把图丢进仓库。
    const std::string dir = jzApp->applicationDirPath() + "/camera_out";
    JZDir d;
    JZ_TEST_TRUE(d.mkpath(dir));

    const std::string pngPath = dir + "/shot.png";
    const std::string jpgPath = dir + "/shot.jpg";
    JZ_TEST_TRUE(img.save(pngPath));
    JZ_TEST_TRUE(img.save(jpgPath));
    JZ_TEST_TRUE(JZFile::exists(pngPath));
    JZ_TEST_TRUE(JZFile::exists(jpgPath));

    // 回读: 存下来的 png 解出来还是同一尺寸
    JZImage back(pngPath);
    JZ_TEST_FALSE(back.isNull());
    JZ_TEST_EQ(frame.width(), back.width());
    JZ_TEST_EQ(frame.height(), back.height());
    std::printf("  [info] 已保存: %s / %s\n", pngPath.c_str(), jpgPath.c_str());

    cam.close();
    return true;
}

// ---- 用例 4: setResolution 重建 Filter Graph 后还能抓帧 ----
bool set_resolution_rebuilds()
{
    JZCamera cam;
    JZCameraDriver::Config cfg;
    cfg.frameWidth = 640;
    cfg.frameHeight = 480;
    JZ_TEST_TRUE(cam.open(cfg));

    const std::vector<JZCameraDriver::Resolution> list = cam.supportedResolutions();
    JZ_TEST_FALSE(list.empty());

    JZCameraFrame f1;
    JZ_TEST_TRUE(captureWithRetry(cam, f1));

    JZ_TEST_TRUE(cam.setResolution(1280, 720));
    JZCameraFrame f2;
    JZ_TEST_TRUE(captureWithRetry(cam, f2));
    JZ_TEST_GT(f2.width(), 0);
    JZ_TEST_GT(f2.height(), 0);
    // 分辨率只是"协商到最接近的一档", 具体档位取决于摄像头, 所以只打印不断言;
    // 真正要防的是"重建图之后抓不到帧"这条回归。
    std::printf("  [info] 640x480 请求 -> 实得 %dx%d; 1280x720 请求 -> 实得 %dx%d\n",
                f1.width(), f1.height(), f2.width(), f2.height());

    cam.close();
    return true;
}

// ---- 用例 5: 连续采集, sigFrameReady 多帧 ----
bool stream_emits_frames()
{
    JZCamera cam;
    JZCameraDriver::Config cfg;
    cfg.frameWidth = 640;
    cfg.frameHeight = 480;
    JZ_TEST_TRUE(cam.open(cfg));

    std::atomic<int> frames(0);
    int lastW = 0, lastH = 0;
    connect(&cam.sigFrameReady, [&](const JZCameraFrame &f) {
        frames.fetch_add(1);
        lastW = f.width();
        lastH = f.height();
    });

    JZ_TEST_TRUE(cam.start(10));
    JZ_TEST_TRUE(cam.isStreaming());
    JZ_TEST_EQ(cam.fps(), 10);

    JZTest::exec(600);            // 泵主线程事件循环, JZTimer 才会出帧

    cam.stop();
    JZ_TEST_FALSE(cam.isStreaming());
    std::printf("  [info] 600ms @10fps 收到 %d 帧 (%dx%d)\n", frames.load(), lastW, lastH);
    JZ_TEST_GT(frames.load(), 1);
    JZ_TEST_GT(lastW, 0);

    cam.close();
    return true;
}

// ---- 用例 6: 关闭态的调用是安全的 ----
bool closed_camera_is_inert()
{
    JZCamera cam;
    JZ_TEST_FALSE(cam.isOpen());
    JZ_TEST_FALSE(cam.isStreaming());

    JZCameraFrame frame;
    JZ_TEST_FALSE(cam.capture(frame));
    JZ_TEST_FALSE(cam.setResolution(640, 480));
    JZ_TEST_FALSE(cam.start(10));

    cam.close();                  // 幂等: 没 open 也能 close
    JZ_TEST_FALSE(cam.isOpen());
    return true;
}

// ---- 用例 7: swapRedBlue 的 BGR -> RGB 换算 (确定性, 不依赖摄像头画面) ----
// 起因: DirectShow 的 MEDIASUBTYPE_RGB24 是 Windows DIB 命名, 内存里是 B,G,R 字节序,
// 直接当 JZCameraFrame::RGB888 (合同 R,G,B) 交出去会红蓝互换 —— 本机真机复现过。
// 真机画面常常是灰白的, 通道错位在那上面看不出来, 所以这里用**合成像素**直接测换算函数:
// 输入 (B,G,R) = (10,20,30) 必须变成 (30,20,10), G 不动, 且多像素/边界都对。
bool swap_red_blue_converts_bgr_to_rgb()
{
    // 单像素: B=10 G=20 R=30
    {
        char px[3] = { 10, 20, 30 };
        JZCameraFrame::swapRedBlue(px, 1);
        JZ_TEST_EQ(30, (int)px[0]);   // R
        JZ_TEST_EQ(20, (int)px[1]);   // G 不变
        JZ_TEST_EQ(10, (int)px[2]);   // B
    }

    // 多像素: 每像素独立换, 不串位
    {
        char px[9] = { 1, 2, 3,   4, 5, 6,   7, 8, 9 };
        JZCameraFrame::swapRedBlue(px, 3);
        const char expect[9] = { 3, 2, 1,   6, 5, 4,   9, 8, 7 };
        for (int i = 0; i < 9; ++i)
            JZ_TEST_EQ((int)expect[i], (int)px[i]);
    }

    // 幂等性: 换两次回到原样 (这条能抓住"换错偏移/换多余字节"的实现)
    {
        char px[6] = { 11, 22, 33,   44, 55, 66 };
        const char orig[6] = { 11, 22, 33,   44, 55, 66 };
        JZCameraFrame::swapRedBlue(px, 2);
        JZCameraFrame::swapRedBlue(px, 2);
        for (int i = 0; i < 6; ++i)
            JZ_TEST_EQ((int)orig[i], (int)px[i]);
    }

    // 空指针 / 非正宽度: 不该崩
    JZCameraFrame::swapRedBlue(nullptr, 4);
    char px[3] = { 1, 2, 3 };
    JZCameraFrame::swapRedBlue(px, 0);
    JZCameraFrame::swapRedBlue(px, -1);
    JZ_TEST_EQ(1, (int)px[0]);   // 没被改
    return true;
}

// ---- 用例 8: 真机帧的格式/字节数自洽 ----
// 通道顺序本身在用例 7 用合成像素测(确定性); 这里只确认真机交出来的 frame
// 与它的 format 自洽 —— 例如 RGB888 就必须是 3 字节/像素、dataSize 对得上。
bool live_frame_format_is_consistent()
{
    JZCamera cam;
    JZCameraDriver::Config cfg;
    cfg.frameWidth = 640;
    cfg.frameHeight = 480;
    JZ_TEST_TRUE(cam.open(cfg));

    JZCameraFrame frame;
    JZ_TEST_TRUE(captureWithRetry(cam, frame));

    if (frame.format() == JZCameraFrame::RGB888)
        JZ_TEST_EQ(3, frame.bytesPerPixel());
    else if (frame.format() == JZCameraFrame::RGB565)
        JZ_TEST_EQ(2, frame.bytesPerPixel());
    else if (frame.format() == JZCameraFrame::GRAY8)
        JZ_TEST_EQ(1, frame.bytesPerPixel());
    else
        JZ_TEST_TRUE(false);   // DShow 后端不该交出 JPEG/YUV422 未压缩格式

    JZ_TEST_EQ(frame.width() * frame.height() * frame.bytesPerPixel(), frame.dataSize());
    std::printf("  [info] 真机 format=%d bpp=%d (RGB888 合同 = R,G,B 三字节)\n",
                (int)frame.format(), frame.bytesPerPixel());

    cam.close();
    return true;
}

void test_camera(JZTest *test)
{
    auto suite = std::make_shared<JZTestSuite>("JZCamera");
    test->addSuite(suite);
    suite->addTestCase("driver_installed", driver_installed);
    suite->addTestCase("open_and_capture", open_and_capture);
    suite->addTestCase("capture_save_photo", capture_save_photo);
    suite->addTestCase("set_resolution_rebuilds", set_resolution_rebuilds);
    suite->addTestCase("stream_emits_frames", stream_emits_frames);
    suite->addTestCase("closed_camera_is_inert", closed_camera_is_inert);
    suite->addTestCase("swap_red_blue_bgr_to_rgb", swap_red_blue_converts_bgr_to_rgb);
    suite->addTestCase("live_frame_format_consistent", live_frame_format_is_consistent);
}

} // namespace

int main(int argc, char *argv[])
{
    JZApplication app;   // 构造里 JZDriver::init() 会装 DShow 摄像头驱动单例

    JZTest test;
    test_camera(&test);
    return test.run(argc, argv);
}
