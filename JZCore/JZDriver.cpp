#include "JZPlatform.h"
#include "JZDriver.h"

#ifdef HAS_JZBle
#include "JZBleDriver.h"
#if defined(_WIN32) && !defined(ESP_PLATFORM)
#include "JZBleDriverWindows.h"
#endif
#endif
#ifdef HAS_JZWifi
#include "JZWifiDriver.h"
#endif
#ifdef HAS_JZGpio
#include "JZGpioDriver.h"
#endif
#ifdef HAS_JZSensor
#include "JZSensorDriver.h"
#endif
#ifdef HAS_JZSerialPort
#include "JZSerialPortDriver.h"
#endif

#ifdef HAS_JZOTA
#include "JZOTADriver.h"
#endif

#ifdef HAS_JZAudio
#include "JZAudio/JZAudioDriver.h"
#endif

#ifdef HAS_JZCamera
#include "JZCamera/JZCameraDriver.h"
#if defined(_WIN32)
#include "JZCamera/JZCameraDriverDShow.h"
#elif defined(ESP_PLATFORM)
#include "JZCamera/JZCameraDriverEsp32.h"
#endif
#endif

#ifdef HAS_JZSerialPort
#include "JZSerialPortDriver.h"
#endif

#ifdef ESP_PLATFORM

#include "JZPlatformWrapperEsp32.h"

#ifdef HAS_JZBle
#include "JZBleDriverEsp32.h"
#endif
#ifdef HAS_JZWifi
#include "JZWifiDriverEsp32.h"
#endif
#ifdef HAS_JZGpio
#include "JZGpioDriverEsp32.h"
#endif
#ifdef HAS_JZSensor
#include "JZSensorDriverEsp32.h"
#endif
#ifdef HAS_JZSerialPort
#include "JZSerialDriverEsp32.h"
#endif

#ifdef HAS_JZOTA
#include "JZOTADriverEsp32.h"
#endif

#elif defined(HAS_JZSimulator)

#ifdef HAS_JZBle
#include "JZBleDriverSimulator.h"
#endif

#ifdef HAS_JZGpio
#include "JZGpioDriverSimulator.h"
#endif

#ifdef HAS_JZWifi
#include "JZWifiDriverSimulator.h"
#endif

#ifdef HAS_JZSensor
#include "JZSensorDriverSimulator.h"
#endif

#ifdef HAS_JZOTA
#include "JZOTADriverSimulator.h"
#endif

#endif

#if defined(HAS_JZOTA) && !defined(ESP_PLATFORM) && !defined(HAS_JZSimulator)
#include "JZOTADriverNormal.h"
#endif

#ifdef HAS_JZSerialPort
#if defined(_WIN32)
#include "JZSerialDriverWindows.h"
#elif defined(__linux__)
#include "JZSerialDriverLinux.h"
#endif
#endif // HAS_JZSerialPort

#ifdef HAS_JZAudio
#if defined(_WIN32)
#include "JZAudio/detail/windows/JZAudioDriverWindows.h"
#elif defined(__linux__)
#include "JZAudio/detail/linux/JZAudioDriverLinux.h"
#endif
#endif // HAS_JZAudio

#ifdef HAS_JZNet
#include "JZNet/JZNetPacket.h"
#endif

#ifdef HAS_JZWidget
#if defined(_WIN32)
#include "windows/JZD2DBackend.h"
#elif defined(__linux__) && !defined(__ANDROID__)
#include "JZSoftwareBackend.h"       // Linux: JZSoftwareFontEngine (stb_truetype)
#endif
#endif

#if defined(HAS_JZWidget) && defined(HAS_JZMcpServer) && defined(_WIN32)
#include "JZUiMcpTools.h"
#include "JZDebug.h"
#include <cstdlib>
#endif



// ==================== 模块初始化 / 反初始化 ====================
// 平台相关的宏判断收敛在各模块内部，JZDriver::init/deinit 不再包含任何宏。

static void jzDriverInitPlatform()
{
#ifdef ESP_PLATFORM
    JZPlatform::setInstance(new JZPlatformWrapperEsp32());
#endif
}

static void jzDriverDeinitPlatform()
{
    JZPlatform::setInstance(nullptr);
}

static void jzDriverInitBle()
{
#ifdef HAS_JZBle
#ifdef ESP_PLATFORM
    JZBleDriver::setInstance(new JZBleDriverEsp32());
#elif defined(HAS_JZSimulator)
    JZBleDriver::setInstance(new JZBleDriverSimulator());
#elif defined(_WIN32)
    // 桌面 Windows: 真蓝牙(WinRT)。本机蓝牙关掉/无适配器时不报错, 只在扫描时通过 sigError 告知。
    JZBleDriver::setInstance(new JZBleDriverWindows());
#endif
#endif
}

static void jzDriverDeinitBle()
{
#ifdef HAS_JZBle
    JZBleDriver::setInstance(nullptr);
#endif
}

static void jzDriverInitWifi()
{
#ifdef HAS_JZWifi
#ifdef ESP_PLATFORM
    JZWifiDriver::setInstance(new JZWifiDriverEsp32());
#elif defined(HAS_JZSimulator)
    JZWifiDriver::setInstance(new JZWifiDriverSimulator());
#endif
#endif
}

static void jzDriverDeinitWifi()
{
#ifdef HAS_JZWifi
    JZWifiDriver::setInstance(nullptr);
#endif
}

static void jzDriverInitGpio()
{
#ifdef HAS_JZGpio
#ifdef ESP_PLATFORM
    JZGpioDriver::addInstance(new JZGpioDriverEsp32());
#elif defined(HAS_JZSimulator)
    JZGpioDriver::addInstance(new JZGpioDriverSimulator());
#endif
#endif
}

static void jzDriverDeinitGpio()
{
#ifdef HAS_JZGpio
    JZGpioDriver::clearInstances();
#endif
}

static void jzDriverInitSensor()
{
#ifdef HAS_JZSensor
#ifdef ESP_PLATFORM
    JZSensorDriver::addInstance(new JZSensorDriverEsp32());
#elif defined(HAS_JZSimulator)
    JZSensorDriver::addInstance(new JZSensorDriverSimulator());
#endif
#endif
}

static void jzDriverDeinitSensor()
{
#ifdef HAS_JZSensor
    JZSensorDriver::clearInstances();
#endif
}

static void jzDriverInitSerialPort()
{
#ifdef HAS_JZSerialPort
#ifdef ESP_PLATFORM
    JZSerialPortDriver::setInstance(new JZSerialDriverEsp32());
#elif defined(_WIN32)
    JZSerialPortDriver::setInstance(new JZSerialDriverWindows());
#elif defined(__linux__)
    JZSerialPortDriver::setInstance(new JZSerialDriverLinux());
#endif
#endif
}

static void jzDriverDeinitSerialPort()
{
#ifdef HAS_JZSerialPort
    // JZSerialPortDriver::setInstance 仅保存指针，这里负责释放已创建的驱动实例
    JZSerialPortDriver::setInstance(nullptr);
#endif
}

static void jzDriverInitOta()
{
#ifdef HAS_JZOTA
#ifdef ESP_PLATFORM
    JZOTADriver::setInstance(new JZOTADriverEsp32());
#elif defined(HAS_JZSimulator)
    JZOTADriver::setInstance(new JZOTADriverSimulator());
#else
    // OS_NORMAL(桌面 / 常规 OS): 下载升级包后调用 jzupdater 应用
    JZOTADriver::setInstance(new JZOTADriverNormal());
#endif
#endif
}

static void jzDriverDeinitOta()
{
#ifdef HAS_JZOTA
    JZOTADriver::setInstance(nullptr);
#endif
}

static void jzDriverInitNet()
{
#ifdef HAS_JZNet
    JZNetPackInit();
#endif
}

static void jzDriverInitAudio()
{
#ifdef HAS_JZAudio
#if defined(_WIN32)
    JZAudioDriver::setInstance(new JZAudioDriverWindows());
#elif defined(__linux__)
    JZAudioDriver::setInstance(new JZAudioDriverLinux());
#endif
#endif
}

static void jzDriverDeinitAudio()
{
#ifdef HAS_JZAudio
    JZAudioDriver::setInstance(nullptr);
#endif
}

static void jzDriverInitCamera()
{
#ifdef HAS_JZCamera
#if defined(_WIN32)
    JZCameraDriver::setInstance(new JZCameraDriverDShow());
#elif defined(ESP_PLATFORM)
    JZCameraDriver::setInstance(new JZCameraDriverEsp32());
#endif
#endif
}

static void jzDriverDeinitCamera()
{
#ifdef HAS_JZCamera
    JZCameraDriver::setInstance(nullptr);
#endif
}

static void jzDriverInitWidget()
{
#ifdef HAS_JZWidget
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
    // 浏览器/Android 的后端(Canvas2D)没有 D2D 字体引擎: 字形度量由浏览器或 Java Canvas
    // 在绘制时做, JZD2DBackend 整个不在这些构建里, 这里什么都不申请。
#elif defined(__linux__)
    // Linux: 同 Windows 的理由, 但引擎是 JZSoftwareFontEngine (stb_truetype 扫
    // /usr/share/fonts), 见 JZSoftwareBackend.h。
    JZSoftwareFontEngine::acquireFontEngine();
#else
    // 字体度量引擎必须早于任何 UI 构造/布局注册到 JZFontMetrics。
    // 窗口是惰性创建的 (首次 show() 才建 HWND -> JZD2DBackend::init -> setEngine),
    // 若等到那时才注册, 期间跑过的首次布局只能用 estimateWidth 估算
    // (ASCII 仅 0.55em, 比真实测量窄约 25%), 控件被定得偏窄、文字被裁; 而
    // setEngine 本身不触发重排, 事后无法自动纠正。这里提前申请即消除该误差。
    JZD2DBackend::acquireFontEngine();
#endif

#if defined(HAS_JZMcpServer) && defined(_WIN32)
    // UI MCP 全局唯一服务: 环境变量决定是否启动。
    //   JZ_UI_MCP_PORT >0 才监听 127.0.0.1:<port>/mcp; 未设或 0 = 不启动
    // 不保留"默认窗口": 工具每次取系统当前活动窗口(没有则第一个可见顶层窗口),
    // 要固定目标用 ui_activate_window。
    // ⚠ 起了但没起成功 (端口被占/监听失败) 必须报错退出: 否则进程照跑, 外部客户端
    //   连不上端口, 只会看到"服务本该在却不在", 比直接退出更难查。
    const std::string portText = JZPlatform::getEnv("JZ_UI_MCP_PORT");
    const int port = portText.empty() ? 0 : std::atoi(portText.c_str());
    if (port > 0 && port <= 65535)
    {
        if (!JZUiMcpBridge::initialize(port))
        {
            jzError() << "JZUiMcpBridge failed to listen on 127.0.0.1:" << port
                      << " (JZ_UI_MCP_PORT), exit";
            std::exit(1);
        }
    }
#endif
#endif
}

static void jzDriverDeinitWidget()
{
#ifdef HAS_JZWidget
#if defined(HAS_JZMcpServer) && defined(_WIN32)
    JZUiMcpBridge::shutdown();
#endif
#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
    // 与 jzDriverInitWidget 对称 (引用计数, 窗口仍存活时不会提前注销)。
    // 浏览器/Android 没有 D2D 字体引擎, 相应地在 init 里也没申请。
#if defined(__linux__)
    JZSoftwareFontEngine::releaseFontEngine();
#else
    JZD2DBackend::releaseFontEngine();
#endif
#endif
#endif
}


// ==================== init / deinit ====================

void JZDriver::init()
{
    jzDriverInitPlatform();

    jzDriverInitBle();
    jzDriverInitWifi();
    jzDriverInitGpio();
    jzDriverInitSensor();
    jzDriverInitSerialPort();
    jzDriverInitOta();

    jzDriverInitNet();
    jzDriverInitAudio();
    jzDriverInitCamera();
    jzDriverInitWidget();
}

void JZDriver::deinit()
{
    jzDriverDeinitBle();
    jzDriverDeinitWifi();
    jzDriverDeinitGpio();
    jzDriverDeinitSensor();
    jzDriverDeinitSerialPort();
    jzDriverDeinitOta();

    jzDriverDeinitAudio();
    jzDriverDeinitCamera();
    jzDriverDeinitWidget();

    jzDriverDeinitPlatform();
}
