#ifndef JZ_CAMERA_FRAME_H_
#define JZ_CAMERA_FRAME_H_
#include "JZSharedBuffer.h"

// 一帧图像数据(与平台无关)。像素数据存于 JZSharedBuffer(引用计数, 拷贝成本低)。
class JZFRAMEWORK_API JZCameraFrame
{
public:
    // 像素格式
    //
    // ⚠ 通道字节序是**契约**, 不是"随便"的:
    //   RGB888: 每像素 3 字节, 顺序 **R,G,B** (和 JPEG/PNG 编解码器的直觉一致)。
    //           ⚠ 注意 DirectShow 的 MEDIASUBTYPE_RGB24 是 Windows DIB 命名, 内存里其实是
    //           **B,G,R** —— 那是 DShow 后端自己的事, 由它在 capture() 里掰成 R,G,B 再交出来
    //           (见 JZCameraDriverDShow.cpp 的 swapRedBlue)。不掰就会红蓝互换。
    //   RGB565: 每像素 2 字节, 16 位小端, 位布局 RGB565 (bit15..11 = R, 10..5 = G, 4..0 = B)。
    //   GRAY8 : 每像素 1 字节灰度。
    //   JPEG  : 压缩流, bytesPerPixel() 返回 0。
    //   YUV422: 每像素 2 字节 (JPEG 采样风格, 暂未由任何驱动产出)。
    enum Format {
        RGB565 = 0,
        RGB888,
        GRAY8,
        JPEG,
        YUV422
    };

    JZCameraFrame();
    ~JZCameraFrame();

    // 分配指定尺寸/格式的缓冲区
    void alloc(int width, int height, Format format);

    int    width()  const { return m_width; }
    int    height() const { return m_height; }
    Format format() const { return m_format; }
    int    dataSize() const { return m_buffer.size(); }

    char       *data()       { return m_buffer.data(); }
    const char *data() const { return m_buffer.data(); }

    // 每像素字节数(压缩格式 JPEG 返回 0)
    int bytesPerPixel() const;

    // 把一行 RGB888 像素的 B,G,R 字节序**就地**换成合同的 R,G,B。
    // 供各平台驱动在"拿到的原始数据是 DIB/Windows 那种 BGR 序"时用(Windows DShow 就是这个:
    // MEDIASUBTYPE_RGB24 = B,G,R)。width 是这一行的像素数, line 至少要 width*3 字节。
    // 单独抽出来是为了能被测试直接调: 通道错位这种 bug 只能在"有确定颜色输入"时才暴露,
    // 真机画面常常是灰白的, 靠摄像头内容是测不出来的。
    static void swapRedBlue(char *line, int width);

protected:
    int           m_width = 0;
    int           m_height = 0;
    Format        m_format = RGB565;
    JZSharedBuffer m_buffer;
};

#endif // !JZ_CAMERA_FRAME_H_
