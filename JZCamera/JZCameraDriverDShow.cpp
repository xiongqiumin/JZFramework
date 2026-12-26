#include "JZCameraDriverDShow.h"

#ifdef _WIN32

#include <Windows.h>
#include <dshow.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

#include "JZDebug.h"

// qedit.h 已从现代 Windows SDK 移除，这里就地声明 ISampleGrabber。
// 方法顺序必须与 qedit.h 的 vtable 完全一致，否则调用会错位。
struct ISampleGrabberCB;

MIDL_INTERFACE("6B652FFF-11FE-4FCE-92AD-0266B5D7C78F")
ISampleGrabber : public IUnknown
{
public:
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL OneShot) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE *pType) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE *pType) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL BufferThem) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(LONG *pBufferSize, LONG *pBuffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample **ppSample) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(ISampleGrabberCB *pCallback, LONG WhichMethodToCallback) = 0;
};

namespace
{
using Microsoft::WRL::ComPtr;

// 当前 SDK 配置下 dshow.h 不带出 VIDEOINFOHEADER2，按 wingdi.h 的等价布局自备一份
// （FORMAT_VideoInfo2 的 pbFormat 就是它，这里只用 bmiHeader 字段）。
struct JZVideoInfoHeader2
{
    RECT rcSource;
    RECT rcTarget;
    DWORD dwBitRate;
    DWORD dwBitErrorRate;
    REFERENCE_TIME AvgTimePerFrame;
    DWORD dwInterlaceFlags;
    DWORD dwCopyProtectFlags;
    DWORD dwPictAspectRatioX;
    DWORD dwPictAspectRatioY;
    DWORD dwControlFlags;
    DWORD dwReserved2;
    BITMAPINFOHEADER bmiHeader;
};

// strmiids.lib 只导出 dshow.h 里 extern 声明的那批 GUID；Sample Grabber / Null
// Renderer 的 CLSID 随 qedit.h 一起被移除了，就地给出字面值（与 initguid 写法一致）。
inline const GUID &sampleGrabberClsid()
{
    static const GUID g = { 0xc1f400a0, 0x3f08, 0x11d3, { 0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37 } };
    return g;
}
inline const GUID &nullRendererClsid()
{
    static const GUID g = { 0xc1f400a4, 0x3f08, 0x11d3, { 0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37 } };
    return g;
}

// IAMStreamConfig::GetStreamCaps 返回的 AM_MEDIA_TYPE 由 CoTaskMemAlloc 分配。
void freeMediaType(AM_MEDIA_TYPE &mt)
{
    if (mt.cbFormat > 0 && mt.pbFormat)
        CoTaskMemFree(mt.pbFormat);
    mt.cbFormat = 0;
    mt.pbFormat = nullptr;
    if (mt.pUnk)
    {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

ComPtr<IPin> findPin(IBaseFilter *filter, PIN_DIRECTION dir)
{
    ComPtr<IEnumPins> en;
    if (FAILED(filter->EnumPins(&en)) || !en)
        return nullptr;

    ComPtr<IPin> pin;
    while (en->Next(1, &pin, nullptr) == S_OK)
    {
        PIN_DIRECTION d = PINDIR_OUTPUT;
        if (SUCCEEDED(pin->QueryDirection(&d)) && d == dir)
            return pin;
        pin.Reset();
    }
    return nullptr;
}

// 从已连接媒体类型读宽高 / 行字节数 / 是否 top-down。
bool videoInfoOf(const AM_MEDIA_TYPE &mt, int &width, int &height, int &stride, bool &topDown)
{
    if (mt.majortype != MEDIATYPE_Video)
        return false;

    const BITMAPINFOHEADER *bmi = nullptr;
    if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER))
        bmi = &reinterpret_cast<const VIDEOINFOHEADER *>(mt.pbFormat)->bmiHeader;
    else if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(JZVideoInfoHeader2))
        bmi = &reinterpret_cast<const JZVideoInfoHeader2 *>(mt.pbFormat)->bmiHeader;
    if (!bmi)
        return false;

    width = std::abs(bmi->biWidth);
    height = std::abs(bmi->biHeight);
    topDown = bmi->biHeight < 0;
    if (width <= 0 || height <= 0)
        return false;

    int bpp = bmi->biBitCount;
    if (bpp <= 0)
        return false;
    stride = ((width * bpp / 8 + 3) / 4) * 4;   // DIB 行按 4 字节对齐
    return true;
}

// 直接按 bpp 拷贝，不做颜色空间转换。摄像头几乎都支持 RGB24，建图时优先选它；
// 若协商到 RGB565 / GRAY8 也能原样落到 JZCameraFrame 对应格式。
//
// ⚠ MEDIASUBTYPE_RGB24 的"RGB24"是 Windows DIB 命名: 内存布局是 **B,G,R** 字节序
//   (见 BITMAPINFOHEADER + BI_RGB, 和 OpenCV 的 BGR 一样)。而 JZCameraFrame::RGB888
//   约定的是 **R,G,B** 字节序(JPEG/PNG 编解码器、ESP32 那路的直觉都是这个)。
//   所以这里标 RGB888 是"语义换算后的结果": capture() 里会把每像素的首尾字节交换。
//   不换的话红色物体会出成蓝色(曾在本机 Integrated Camera 上实测复现)。
JZCameraFrame::Format formatOf(const GUID &subtype, int bpp, bool &supported)
{
    supported = true;
    if (IsEqualGUID(subtype, MEDIASUBTYPE_RGB24) && bpp == 24)
        return JZCameraFrame::RGB888;
    if (IsEqualGUID(subtype, MEDIASUBTYPE_RGB565) && bpp == 16)
        return JZCameraFrame::RGB565;
    if (bpp == 8)
        return JZCameraFrame::GRAY8;
    supported = false;
    return JZCameraFrame::RGB888;
}

int diffResolution(int w, int h, int wantW, int wantH)
{
    // 宽高差之外轻微偏好横屏接近 4:3 的常见档位，避免挑到 176x144 这种“数值更近”的怪档。
    return std::abs(w - wantW) + std::abs(h - wantH);
}
} // namespace

struct JZCameraDriverDShow::Impl
{
    Config cfg;
    HRESULT comHr = E_FAIL;                 // SUCCEEDED = 我们持有这次 CoInitialize
    std::thread::id ownerThread;

    ComPtr<IGraphBuilder> graph;
    ComPtr<IMediaControl> control;
    ComPtr<ISampleGrabber> grabber;
    ComPtr<IBaseFilter> captureFilter;

    int width = 0;
    int height = 0;
    int stride = 0;
    bool topDown = false;
    JZCameraFrame::Format format = JZCameraFrame::RGB888;
    std::vector<char> scratch;

    bool comOk() const { return SUCCEEDED(comHr) || comHr == RPC_E_CHANGED_MODE; }
    bool ownsCom() const { return SUCCEEDED(comHr); }

    void releaseGraph()
    {
        if (control)
            control->Stop();
        grabber.Reset();
        control.Reset();
        graph.Reset();
        captureFilter.Reset();
        scratch.clear();
        width = height = stride = 0;
    }

    // 让 capture pin 输出接近请求尺寸的 RGB24；失败就保留摄像头默认档位。
    void selectCaptureFormat(int wantW, int wantH)
    {
        ComPtr<IPin> pin = findPin(captureFilter.Get(), PINDIR_OUTPUT);
        if (!pin)
            return;
        ComPtr<IAMStreamConfig> sc;
        if (FAILED(static_cast<IUnknown *>(pin.Get())->QueryInterface(IID_PPV_ARGS(&sc))) || !sc)
            return;

        int count = 0, capSize = 0;
        if (FAILED(sc->GetNumberOfCapabilities(&count, &capSize)) || count <= 0 ||
            capSize < static_cast<int>(sizeof(VIDEO_STREAM_CONFIG_CAPS)))
            return;

        AM_MEDIA_TYPE *best = nullptr;
        int bestDiff = (std::numeric_limits<int>::max)();

        for (int i = 0; i < count; ++i)
        {
            VIDEO_STREAM_CONFIG_CAPS caps = {};
            AM_MEDIA_TYPE *mt = nullptr;
            if (FAILED(sc->GetStreamCaps(i, &mt, reinterpret_cast<BYTE *>(&caps))) || !mt)
                continue;

            int w = 0, h = 0, s = 0;
            bool td = false;
            bool isVideoInfo = (mt->formattype == FORMAT_VideoInfo && mt->cbFormat >= sizeof(VIDEOINFOHEADER)) ||
                               (mt->formattype == FORMAT_VideoInfo2 && mt->cbFormat >= sizeof(JZVideoInfoHeader2));
            if (isVideoInfo && videoInfoOf(*mt, w, h, s, td) &&
                IsEqualGUID(mt->subtype, MEDIASUBTYPE_RGB24))
            {
                int diff = diffResolution(w, h, wantW, wantH);
                if (diff < bestDiff)
                {
                    if (best)
                    {
                        freeMediaType(*best);
                        CoTaskMemFree(best);
                    }
                    best = mt;
                    bestDiff = diff;
                    continue;                       // best 接管这份，别在下面释放
                }
            }
            freeMediaType(*mt);
            CoTaskMemFree(mt);
        }

        if (best)
        {
            sc->SetFormat(best);
            freeMediaType(*best);
            CoTaskMemFree(best);
        }
    }

    bool build(const Config &c)
    {
        releaseGraph();

        HRESULT hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&graph));
        if (FAILED(hr) || !graph)
        {
            jzWarning() << "JZCameraDriverDShow: create FilterGraph failed, hr=" << (long)hr;
            return false;
        }

        // 系统视频输入设备枚举，取第一台。cfg 里没有设备选择字段，默认设备即 first。
        ComPtr<ICreateDevEnum> devEnum;
        ComPtr<IEnumMoniker> enumMoniker;
        ComPtr<IMoniker> moniker;
        ULONG fetched = 0;
        if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devEnum))) ||
            FAILED(devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMoniker, 0)) ||
            !enumMoniker || enumMoniker->Next(1, &moniker, &fetched) != S_OK || !moniker)
        {
            jzWarning() << "JZCameraDriverDShow: no video capture device";
            releaseGraph();
            return false;
        }
        if (FAILED(moniker->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&captureFilter))) || !captureFilter)
        {
            jzWarning() << "JZCameraDriverDShow: bind capture device failed";
            releaseGraph();
            return false;
        }
        graph->AddFilter(captureFilter.Get(), L"JZCamera Capture");
        selectCaptureFormat(c.frameWidth, c.frameHeight);

        ComPtr<IBaseFilter> grabberFilter;
        hr = CoCreateInstance(sampleGrabberClsid(), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&grabberFilter));
        if (FAILED(hr) || FAILED(static_cast<IUnknown *>(grabberFilter.Get())->QueryInterface(IID_PPV_ARGS(&grabber))) || !grabber)
        {
            jzWarning() << "JZCameraDriverDShow: create SampleGrabber failed, hr=" << (long)hr;
            releaseGraph();
            return false;
        }
        AM_MEDIA_TYPE mt = {};
        mt.majortype = MEDIATYPE_Video;
        mt.subtype = MEDIASUBTYPE_RGB24;
        mt.formattype = FORMAT_VideoInfo;
        grabber->SetMediaType(&mt);
        graph->AddFilter(grabberFilter.Get(), L"JZCamera Grabber");

        ComPtr<IBaseFilter> nullRenderer;
        hr = CoCreateInstance(nullRendererClsid(), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&nullRenderer));
        if (FAILED(hr) || !nullRenderer)
        {
            jzWarning() << "JZCameraDriverDShow: create NullRenderer failed, hr=" << (long)hr;
            releaseGraph();
            return false;
        }
        graph->AddFilter(nullRenderer.Get(), L"JZCamera Renderer");

        ComPtr<IPin> capOut = findPin(captureFilter.Get(), PINDIR_OUTPUT);
        ComPtr<IPin> grabIn = findPin(grabberFilter.Get(), PINDIR_INPUT);
        ComPtr<IPin> grabOut = findPin(grabberFilter.Get(), PINDIR_OUTPUT);
        ComPtr<IPin> nullIn = findPin(nullRenderer.Get(), PINDIR_INPUT);
        if (!capOut || !grabIn || !grabOut || !nullIn ||
            FAILED(graph->Connect(capOut.Get(), grabIn.Get())) ||
            FAILED(graph->Connect(grabOut.Get(), nullIn.Get())))
        {
            jzWarning() << "JZCameraDriverDShow: connect graph failed (camera may not support RGB24)";
            releaseGraph();
            return false;
        }

        AM_MEDIA_TYPE connected = {};
        if (FAILED(grabber->GetConnectedMediaType(&connected)) ||
            !videoInfoOf(connected, width, height, stride, topDown))
        {
            jzWarning() << "JZCameraDriverDShow: read connected media type failed";
            freeMediaType(connected);
            releaseGraph();
            return false;
        }
        bool supported = false;
        BITMAPINFOHEADER bmi = {};
        if (connected.formattype == FORMAT_VideoInfo && connected.cbFormat >= sizeof(VIDEOINFOHEADER))
            bmi = reinterpret_cast<const VIDEOINFOHEADER *>(connected.pbFormat)->bmiHeader;
        else if (connected.formattype == FORMAT_VideoInfo2 && connected.cbFormat >= sizeof(JZVideoInfoHeader2))
            bmi = reinterpret_cast<const JZVideoInfoHeader2 *>(connected.pbFormat)->bmiHeader;
        format = formatOf(connected.subtype, bmi.biBitCount, supported);
        freeMediaType(connected);
        if (!supported)
        {
            jzWarning() << "JZCameraDriverDShow: unsupported connected pixel format";
            releaseGraph();
            return false;
        }

        grabber->SetOneShot(FALSE);
        grabber->SetBufferSamples(TRUE);
        if (FAILED(static_cast<IUnknown *>(graph.Get())->QueryInterface(IID_PPV_ARGS(&control))) || !control || FAILED(control->Run()))
        {
            jzWarning() << "JZCameraDriverDShow: start graph failed";
            releaseGraph();
            return false;
        }
        return true;
    }
};

JZCameraDriverDShow::JZCameraDriverDShow()
    : d(new Impl)
{
}

JZCameraDriverDShow::~JZCameraDriverDShow()
{
    deinit();
}

bool JZCameraDriverDShow::init(const Config &cfg)
{
    if (isInit())
        return true;

    // 与 JZAudio 一致：MTA；主线程已是 STA（WebView2 等）时 RPC_E_CHANGED_MODE 也能用。
    d->comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!d->comOk())
    {
        jzWarning() << "JZCameraDriverDShow: CoInitializeEx failed, hr=" << (long)d->comHr;
        return false;
    }
    d->ownerThread = std::this_thread::get_id();
    d->cfg = cfg;
    if (!d->build(cfg))
    {
        if (d->ownsCom())
            CoUninitialize();
        d->comHr = E_FAIL;
        return false;
    }
    return true;
}

void JZCameraDriverDShow::deinit()
{
    d->releaseGraph();
    if (d->ownsCom())
    {
        CoUninitialize();
        d->comHr = E_FAIL;
    }
}

bool JZCameraDriverDShow::isInit() const
{
    return d->graph && d->control && d->grabber;
}

bool JZCameraDriverDShow::setResolution(int width, int height)
{
    if (!isInit())
        return false;
    // 改分辨率要重建 Filter Graph：停旧图 -> 用新尺寸重新协商 capture pin -> Run。
    d->cfg.frameWidth = width;
    d->cfg.frameHeight = height;
    return d->build(d->cfg);
}

std::vector<JZCameraDriver::Resolution> JZCameraDriverDShow::supportedResolutions()
{
    return {
        { 160, 120 }, { 320, 240 }, { 640, 480 },
        { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1920, 1080 }
    };
}

bool JZCameraDriverDShow::capture(JZCameraFrame &out)
{
    if (!isInit() || std::this_thread::get_id() != d->ownerThread)
        return false;

    LONG size = 0;
    if (FAILED(d->grabber->GetCurrentBuffer(&size, nullptr)) || size <= 0)
        return false;
    if (static_cast<size_t>(size) > d->scratch.size())
        d->scratch.resize(size);
    if (FAILED(d->grabber->GetCurrentBuffer(&size, reinterpret_cast<LONG *>(d->scratch.data()))) || size <= 0)
        return false;

    const int need = d->stride * d->height;
    if (size < need || d->width <= 0 || d->height <= 0)
        return false;

    out.alloc(d->width, d->height, d->format);
    const int lineBytes = d->width * out.bytesPerPixel();
    for (int y = 0; y < d->height; ++y)
    {
        // DIB 通常 bottom-up；翻成 top-down 与常见图像/OpenCV 内存布局一致。
        const int sy = d->topDown ? y : (d->height - 1 - y);
        char *dstLine = out.data() + (size_t)y * lineBytes;
        const char *srcLine = d->scratch.data() + (size_t)sy * d->stride;
        std::memcpy(dstLine, srcLine, lineBytes);
        // RGB24: DIB 的 "RGB24" 是 B,G,R 字节序, 而 JZCameraFrame::RGB888 的契约是 R,G,B,
        // 所以每像素换首尾字节(GRAY8 单字节不用动)。不换的话红蓝会互换。
        if (d->format == JZCameraFrame::RGB888)
            JZCameraFrame::swapRedBlue(dstLine, d->width);
    }
    return true;
}

#endif // _WIN32
