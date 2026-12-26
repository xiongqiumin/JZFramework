// JZCamera 拍照界面 (Windows 真机摄像头, DirectShow 后端):
//   * 上面大块是**实时预览**: 摄像头帧按 15fps 取, 等比缩放贴到预览区;
//   * 下面一排是**拍照**按钮 + 状态文字;
//   * 点"拍照"把当前这一帧存成 png (落 exe 边的 camera_out/, 文件名带时间戳);
//   * 右下角缩略图显示最近拍的一张, 点预览区任意位置也能拍照。
//
// 窗口程序, 不进 ctest; 手动跑:
//   build/test/bin/Debug/test_camera_gui.exe
#include <cstdio>
#include <string>
#include <vector>

#include "JZApplication.h"
#include "JZWindow.h"
#include "JZWidget.h"
#include "JZLabel.h"
#include "JZPushButton.h"
#include "JZLayout.h"
#include "JZPainter.h"
#include "JZImage.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZTimer.h"
#include "JZDateTime.h"
#include "JZMouseEvent.h"
#include "JZResizeEvent.h"
#include "JZCamera.h"
#include "JZCameraDriver.h"

// 一帧 -> RGBA8888 (只覆盖 DShow 协商得到的未压缩格式, 见 JZCameraDriverDShow::formatOf)。
static bool frameToRgba(const JZCameraFrame &f, std::vector<uint8_t> &out)
{
    const int w = f.width(), h = f.height();
    if (w <= 0 || h <= 0 || !f.data())
        return false;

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
        return true;
    case JZCameraFrame::RGB565:
        for (size_t i = 0; i < n; ++i)
        {
            const uint16_t v = (uint16_t)((uint8_t)src[i * 2] | ((uint16_t)(uint8_t)src[i * 2 + 1] << 8));
            dst[i * 4 + 0] = (uint8_t)(((v >> 11) & 0x1f) * 255 / 31);
            dst[i * 4 + 1] = (uint8_t)(((v >> 5) & 0x3f) * 255 / 63);
            dst[i * 4 + 2] = (uint8_t)((v & 0x1f) * 255 / 31);
            dst[i * 4 + 3] = 255;
        }
        return true;
    case JZCameraFrame::GRAY8:
        for (size_t i = 0; i < n; ++i)
        {
            dst[i * 4 + 0] = dst[i * 4 + 1] = dst[i * 4 + 2] = (uint8_t)src[i];
            dst[i * 4 + 3] = 255;
        }
        return true;
    default:
        return false;
    }
}

static std::string shotDir()
{
    return jzApp->applicationDirPath() + "/camera_out";
}

// 预览控件: 自绘实时帧 (等比居中), 点击即拍照。
class PreviewWidget : public JZWidget
{
    JZ_OBJECT_DECLARE(PreviewWidget)

public:
    explicit PreviewWidget(JZWidget *parent = nullptr)
        : JZWidget(parent)
    {
    }

    void setFrame(const JZImage &img)
    {
        m_frame = img;
        update();
    }

    // 拍照后的缩略图 (右下角小窗, 只是给个"这张拍到了"的反馈)
    void setThumb(const JZImage &img)
    {
        m_thumb = img;
        update();
    }

    std::function<void()> onClick;

    JZSize sizeHint() const override { return JZSize(640, 480); }

protected:
    void paintEvent(JZPainterEvent *event) override
    {
        (void)event;
        JZPainter p(this);
        p.fillRect(0, 0, width(), height(), JZColor(24, 24, 28));

        if (!m_frame.isNull() && m_frame.width() > 0 && m_frame.height() > 0)
        {
            int w = width(), h = height();
            // 等比放进预览区
            if ((long long)m_frame.width() * h > (long long)w * m_frame.height())
                h = m_frame.height() * w / m_frame.width();
            else
                w = m_frame.width() * h / m_frame.height();
            const int x = (width() - w) / 2;
            const int y = (height() - h) / 2;
            p.drawImage(m_frame, x, y, w, h);
        }
        else
        {
            p.setPen(JZPen(JZColor(200, 200, 200), 1));
            const JZRect area(0, 0, width(), height());
            p.drawText(area, JZTextFlag::AlignHCenter | JZTextFlag::AlignVCenter,
                       "\u6b63\u5728\u6253\u5f00\u6444\u50cf\u5934...");
        }

        // 右下角缩略图
        if (!m_thumb.isNull() && m_thumb.width() > 0)
        {
            const int tw = 120;
            const int th = m_thumb.height() * tw / m_thumb.width();
            const int tx = width() - tw - 10;
            const int ty = height() - th - 10;
            p.fillRect(tx - 2, ty - 2, tw + 4, th + 4, JZColor(255, 255, 255));
            p.drawImage(m_thumb, tx, ty, tw, th);
        }

        p.setPen(JZPen(JZColor(90, 90, 100), 1));
        p.drawRect(1, 1, width() - 2, height() - 2);
    }

    void mousePressEvent(JZMouseEvent *event) override
    {
        if (event->button() == JZMouseEvent::LeftButton && onClick)
            onClick();
    }

private:
    JZImage m_frame;
    JZImage m_thumb;
};

JZ_OBJECT_IMPL(PreviewWidget, JZWidget)

class MainWin : public JZWindow
{
    JZ_OBJECT_DECLARE(MainWin)

public:
    MainWin()
        : JZWindow(820, 640, "JZCamera \u62cd\u7167")
    {
        JZVBoxLayout *vbox = new JZVBoxLayout(0, 10);
        vbox->setContentsMargins(12, 12, 12, 12);

        m_preview = new PreviewWidget(this);
        vbox->addWidget(m_preview, 1);

        JZHBoxLayout *bar = new JZHBoxLayout(0, 10);
        m_shot = new JZPushButton("\u62cd\u7167", this);
        m_shot->setWidth(110);
        m_shot->setHeight(38);
        bar->addWidget(m_shot, 0);

        m_status = new JZLabel("\u6444\u50cf\u5934\u672a\u6253\u5f00", this);
        bar->addWidget(m_status, 1);

        JZWidget *barHost = new JZWidget(this);
        barHost->setLayout(bar);
        barHost->setFixedHeight(40);
        vbox->addWidget(barHost, 0);

        setLayout(vbox);

        connect(&m_shot->sigClicked, this, [this] { takePhoto(); });
        m_preview->onClick = [this] { takePhoto(); };

        // 打开摄像头 + 起流 (15fps)
        JZCameraDriver::Config cfg;
        cfg.frameWidth = 1280;
        cfg.frameHeight = 720;
        if (!m_cam.open(cfg))
        {
            m_status->setText("\u6253\u5f00\u6444\u50cf\u5934\u5931\u8d25");
            return;
        }

        connect(&m_cam.sigFrameReady, this, [this](const JZCameraFrame &f) {
            std::vector<uint8_t> rgba;
            if (!frameToRgba(f, rgba))
                return;
            m_preview->setFrame(JZImage::fromRGBA(rgba.data(), f.width(), f.height()));
        });
        connect(&m_cam.sigError, this, [this](const std::string &msg) {
            m_status->setText("err: " + msg);
        });

        m_cam.start(15);
        m_status->setText("\u5c31\u7eea");
    }

    ~MainWin() override
    {
        m_cam.stop();
        m_cam.close();
    }

protected:
    void resizeEvent(JZResizeEvent *event) override
    {
        JZWindow::resizeEvent(event);
    }

private:
    void takePhoto()
    {
        if (!m_cam.isOpen())
            return;

        JZCameraFrame f;
        if (!m_cam.capture(f))
        {
            m_status->setText("\u62cd\u7167\u5931\u8d25: \u62ff\u4e0d\u5230\u5e27");
            return;
        }

        std::vector<uint8_t> rgba;
        if (!frameToRgba(f, rgba))
        {
            m_status->setText("\u62cd\u7167\u5931\u8d25: \u50cf\u7d20\u683c\u5f0f\u4e0d\u652f\u6301");
            return;
        }

        JZImage img = JZImage::fromRGBA(rgba.data(), f.width(), f.height());
        if (img.isNull())
        {
            m_status->setText("\u62cd\u7167\u5931\u8d25: \u56fe\u50cf\u6784\u9020\u5931\u8d25");
            return;
        }

        const std::string dir = shotDir();
        JZDir d;
        d.mkpath(dir);

        const std::string name =
            JZDateTime::currentDateTime().toString("yyyyMMdd_HHmmss") + ".png";
        const std::string path = dir + "/" + name;

        if (!img.save(path))
        {
            m_status->setText("\u62cd\u7167\u5931\u8d25: \u5199\u76d8\u5931\u8d25 " + path);
            return;
        }
        if (!JZFile::exists(path))
        {
            m_status->setText("\u62cd\u7167\u5931\u8d25: \u6587\u4ef6\u672a\u751f\u6210");
            return;
        }

        m_preview->setThumb(img);
        m_status->setText("\u5df2\u62cd\u7167: " + name);
        std::printf("[shot] %s (%dx%d)\n", path.c_str(), img.width(), img.height());
    }

    JZCamera m_cam;
    PreviewWidget *m_preview = nullptr;
    JZPushButton *m_shot = nullptr;
    JZLabel *m_status = nullptr;
};

JZ_OBJECT_IMPL(MainWin, JZWindow)

int app_main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    JZApplication app;
    MainWin win;
    win.show();
    return app.exec();
}

int main(int argc, char *argv[])
{
    return app_main(argc, argv);
}
