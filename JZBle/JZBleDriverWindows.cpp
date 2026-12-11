// Windows BLE 后端(Central) —— 基于 C++/WinRT。
//
// ⚠ 本文件是 JZBle 里**唯一**以 /std:c++17 编译的源文件(C++/WinRT 要求; 见 JZBle.cmake),
//   其余 JZBle 源文件仍是 C++14。所以:
//   · 头文件 JZBleDriverWindows.h 里不能出现 winrt 头, WinRT 类型全部放在本文件的 pImpl 里;
//   · 对外接口签名保持 C++14 可编译。
//
// 线程模型:
//   · 一个内部工作线程(std::thread)持有全部 WinRT 对象, 所有 GATT 操作在这里**串行**执行。
//     Windows 的 BLE 栈同一时刻只允许一个 GATT 操作, 串行化后既避免了 BUSY/INVALID_STATE,
//     也让 ".get() 同步等异步结果" 只阻塞工作线程, 不阻塞调用方(UI/主线程)。
//   · 扫描事件/通知回调来自 WinRT 的线程池线程: 只做"拷数据 + 唤起上层"(上层的静态分发
//     内部是 runOnObject, 天然跨线程安全); 需要碰 WinRT 对象的动作一律 post 回工作线程。
//   · 结果回到上层的入口与 ESP32 后端完全一致: JZBLEController / JZBLEService /
//     JZBLEDeviceDiscoveryAgent 的静态分发方法。

// SDK / 编译器不够新时切到文件末尾的空实现（见 JZBle.cmake 的 JZ_BLE_WINDOWS_HAS_CXXWINRT）。
#if defined(JZ_BLE_WINDOWS_HAS_CXXWINRT) && JZ_BLE_WINDOWS_HAS_CXXWINRT

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Storage.Streams.h>

#include "JZBleDriverWindows.h"
#include "JZBLEController.h"
#include "JZBLEDeviceDiscoveryAgent.h"
#include "JZBLEService.h"
#include "JZBLEDeviceInfo.h"
#include "JZBluetoothUuid.h"
#include "JZByteArray.h"
#include "JZDebug.h"

#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <vector>
#include <map>
#include <set>
#include <string>
#include <functional>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cctype>
#include <cstdint>

namespace WDB   = winrt::Windows::Devices::Bluetooth;
namespace WADV  = winrt::Windows::Devices::Bluetooth::Advertisement;
namespace WGATT = winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
namespace WSS   = winrt::Windows::Storage::Streams;
namespace WENUM = winrt::Windows::Devices::Enumeration;

// ==================== 小工具 ====================

namespace {

// GUID -> 128-bit 小写标准串(与 JZBluetoothUuid 的存储格式一致)
std::string guidToStr(const winrt::guid &g)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             g.Data1, g.Data2, g.Data3,
             g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
             g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return std::string(buf);
}

// 地址规范化: 只留 12 个十六进制字符并转小写(仅用于 map key; 上报给上层的仍是原始串)
std::string normAddr(const std::string &s)
{
    std::string out;
    out.reserve(12);
    for (char c : s)
    {
        if (isxdigit((unsigned char)c))
            out.push_back((char)tolower((unsigned char)c));
    }
    return out;
}

uint64_t addrToU64(const std::string &s)
{
    uint64_t v = 0;
    for (char c : normAddr(s))
    {
        int d = (c >= '0' && c <= '9') ? (c - '0') : (c - 'a' + 10);
        v = (v << 4) | (uint64_t)d;
    }
    return v;
}

std::string u64ToAddr(uint64_t a)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
             (unsigned)((a >> 40) & 0xFF), (unsigned)((a >> 32) & 0xFF),
             (unsigned)((a >> 24) & 0xFF), (unsigned)((a >> 16) & 0xFF),
             (unsigned)((a >> 8) & 0xFF),  (unsigned)(a & 0xFF));
    return std::string(buf);
}

// UUID 规范化: 小写 + 把 4/8 位短格式补成 128-bit(与 ESP32 后端的 normalizeUuid 对齐)
std::string normUuid(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s)
        out.push_back((char)tolower((unsigned char)c));
    if (out.size() >= 2 && out.front() == '{' && out.back() == '}')
        out = out.substr(1, out.size() - 2);
    if (out.size() == 4)
        return "0000" + out + "-0000-1000-8000-00805f9b34fb";
    if (out.size() == 8)
        return out + "-0000-1000-8000-00805f9b34fb";
    return out;
}

std::vector<uint8_t> ibufToBytes(const WSS::IBuffer &buf)
{
    std::vector<uint8_t> out;
    if (!buf)
        return out;
    auto reader = WSS::DataReader::FromBuffer(buf);
    out.resize(reader.UnconsumedBufferLength());
    if (!out.empty())
        reader.ReadBytes(out);
    return out;
}

WSS::IBuffer bytesToIbuf(const JZByteArray &value)
{
    WSS::DataWriter writer;
    if (value.size() > 0)
    {
        const uint8_t *p = (const uint8_t *)value.constData();
        writer.WriteBytes(winrt::array_view<uint8_t const>(p, p + value.size()));
    }
    return writer.DetachBuffer();
}

JZByteArray toJzBytes(const std::vector<uint8_t> &v)
{
    JZByteArray out;
    if (!v.empty())
        out.append((const char *)v.data(), (int)v.size());
    return out;
}

std::string toStdString(const std::vector<uint8_t> &v)
{
    if (v.empty())
        return std::string();
    return std::string((const char *)v.data(), v.size());
}

const char *gattStatusName(WGATT::GattCommunicationStatus st)
{
    switch (st)
    {
    case WGATT::GattCommunicationStatus::Success:       return "Success";
    case WGATT::GattCommunicationStatus::Unreachable:   return "Unreachable";
    case WGATT::GattCommunicationStatus::ProtocolError: return "ProtocolError";
    case WGATT::GattCommunicationStatus::AccessDenied:  return "AccessDenied";
    default:                                            return "Unknown";
    }
}

// Windows GattCharacteristicProperties -> JZLowEnergyCharacteristicProperty(CHC_*)
int mapCharProps(WGATT::GattCharacteristicProperties props)
{
    uint32_t p = (uint32_t)props;
    int out = 0;
    if (p & (uint32_t)WGATT::GattCharacteristicProperties::Read)                out |= CHC_Read;
    if (p & (uint32_t)WGATT::GattCharacteristicProperties::Write)               out |= CHC_Write;
    if (p & (uint32_t)WGATT::GattCharacteristicProperties::WriteWithoutResponse) out |= CHC_WriteNoResponse;
    if (p & (uint32_t)WGATT::GattCharacteristicProperties::Notify)              out |= CHC_Notify;
    if (p & (uint32_t)WGATT::GattCharacteristicProperties::Indicate)            out |= CHC_Indicate;
    return out;
}

JZBLEController *asController(const JZObjectPointer &p)
{
    return p ? static_cast<JZBLEController *>(p.object()) : nullptr;
}

JZBLEService *asService(const JZObjectPointer &p)
{
    return p ? static_cast<JZBLEService *>(p.object()) : nullptr;
}

JZBLEDeviceDiscoveryAgent *asAgent(const JZObjectPointer &p)
{
    return p ? static_cast<JZBLEDeviceDiscoveryAgent *>(p.object()) : nullptr;
}

std::string makeKey(const std::string &addr, const std::string &uuid)
{
    return normAddr(addr) + "|" + normUuid(uuid);
}

// CCCD(Client Characteristic Configuration Descriptor) 的标准 16-bit UUID。
// Windows 不允许把它当普通描述符读写(会 AccessDenied), 必须走专有接口, 所以在
// readDescriptor/writeDescriptor 里单独识别并转发到 CCCD API —— 上层照旧"写 0x2902 开通知"。
const char *const kCccdUuid = "00002902-0000-1000-8000-00805f9b34fb";

template <class MAP>
void erasePrefix(MAP &m, const std::string &prefix)
{
    for (auto it = m.begin(); it != m.end();)
    {
        if (it->first.compare(0, prefix.size(), prefix) == 0)
            it = m.erase(it);
        else
            ++it;
    }
}

void reportError(const JZObjectPointer &ctrlPtr, const std::string &msg)
{
    JZBLEController *ctrl = asController(ctrlPtr);
    if (ctrl)
        JZBleDriver::centralOnError(ctrl, 0, msg.c_str());
    else
        jzWarning() << "[BleWindows]" << msg;
}

} // namespace

// ==================== 内部数据结构(全部在本文件; 头文件只见前置声明) ====================

struct WinBleChar
{
    std::string uuid;          // 128-bit 小写
    int         props = 0;     // CHC_* 位
    std::string value;
};

using WinBleNotifyHandler =
    winrt::Windows::Foundation::TypedEventHandler<WGATT::GattCharacteristic, WGATT::GattValueChangedEventArgs>;

struct WinBleNotify
{
    WGATT::GattCharacteristic chr{nullptr};
    winrt::event_token         token{};
    WinBleNotifyHandler        handler{nullptr};
};

struct WinBleConn
{
    std::string addr;                                        // 上层给的原始地址串(回调原样带回)
    WDB::BluetoothLEDevice dev{nullptr};
    WGATT::GattSession     session{nullptr};
    std::map<std::string, WGATT::GattDeviceService> svcObj;               // svcNorm -> 服务对象
    std::map<std::string, std::vector<WGATT::GattCharacteristic>> chars;  // svcNorm -> 特征对象
    std::map<std::string, WinBleNotify> notify;                           // "svcNorm|charNorm" -> 订阅
    winrt::event_token connToken{};
    bool hasConnToken = false;
};

struct JZBleDriverWindowsPriv : public std::enable_shared_from_this<JZBleDriverWindowsPriv>
{
    JZBleDriverWindowsPriv() = default;
    ~JZBleDriverWindowsPriv();

    // ---- 任务队列 / 工作线程 ----
    std::thread             worker;
    std::mutex              qmx;
    std::condition_variable qcv;
    std::deque<std::function<void()>> tasks;
    bool                    running = true;

    // ---- 跨线程共享状态(用户线程会读, 一律走 mx) ----
    std::mutex                                               mx;
    JZObjectPointer                                          scanAgent;
    bool                                                     scanning = false;
    std::map<std::string, uint8_t>                           addrTypes;    // normAddr -> BluetoothAddressType
    std::map<std::string, std::string>                       scanNames;    // normAddr -> 最近一次名字
    std::set<std::string>                                    connectedAddrs;
    std::map<std::string, JZObjectPointer>                   ctrlByAddr;   // normAddr -> controller
    std::map<std::string, std::vector<std::string>>          svcCache;     // normAddr -> 服务 UUID
    std::map<std::string, std::vector<WinBleChar>>           charCache;    // "addr|svc" -> 特征
    std::map<std::string, JZObjectPointer>                   svcPtrCache;  // "addr|svc" -> service

    // ---- 仅工作线程访问 ----
    WADV::BluetoothLEAdvertisementWatcher               watcher{nullptr};
    bool                                                watcherRunning = false;
    bool                                                scanTimeoutActive = false;
    std::chrono::steady_clock::time_point               scanDeadline;
    std::map<std::string, WinBleConn>                   conns;            // normAddr -> 连接

    // ---- 线程控制 ----
    void post(std::function<void()> fn);
    void startThread();
    void stopThread();
    void runLoop();
    void releaseAll();

    // ---- 扫描 ----
    void doStartScan();
    void doStopScan();
    void stopWatcher();
    void onAdvertisement(const WADV::BluetoothLEAdvertisementReceivedEventArgs &args);
    void onWatcherStopped(int err);

    // ---- 连接 ----
    void doConnect(const std::string &addr, const JZObjectPointer &ctrlPtr);
    void doDisconnect(const std::string &addr, bool notifyUpper);
    void refreshConnectionState(const std::string &key);
    void cleanupConn(const std::string &key, bool notifyUpper, bool revokeEvents);
    WDB::BluetoothLEDevice openDevice(uint64_t a64, int addrType);

    // ---- GATT ----
    void doDiscoverServices(const std::string &addr, const JZObjectPointer &ctrlPtr);
    void doDiscoverChars(const std::string &addr, const std::string &svc, const JZObjectPointer &svcPtr);
    void doReadChar(const std::string &addr, const std::string &svc, const std::string &chr,
                    const JZObjectPointer &svcPtr);
    void doWriteChar(const std::string &addr, const std::string &svc, const std::string &chr,
                     const JZByteArray &value, bool noResponse, const JZObjectPointer &svcPtr);
    bool doEnableNotify(const std::string &addr, const std::string &svc, const std::string &chr,
                        bool enable, const JZObjectPointer &svcPtr);
    void doReadDesc(const std::string &addr, const std::string &svc, const std::string &chr,
                    const std::string &desc, const JZObjectPointer &svcPtr);
    void doWriteDesc(const std::string &addr, const std::string &svc, const std::string &chr,
                     const std::string &desc, const JZByteArray &value, const JZObjectPointer &svcPtr);
    void doPair(const std::string &addr);

    WGATT::GattDeviceService  findService(const std::string &addr, const std::string &svc);
    WGATT::GattCharacteristic findChar(const std::string &addr, const std::string &svc, const std::string &chr);
};

// ==================== Priv: 线程 ====================

JZBleDriverWindowsPriv::~JZBleDriverWindowsPriv()
{
    stopThread();
}

void JZBleDriverWindowsPriv::post(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lk(qmx);
    if (!running)
        return;
    tasks.push_back(std::move(fn));
    qcv.notify_one();
}

void JZBleDriverWindowsPriv::startThread()
{
    worker = std::thread([this]() { runLoop(); });
}

void JZBleDriverWindowsPriv::stopThread()
{
    {
        std::lock_guard<std::mutex> lk(qmx);
        if (!running)
            return;
        running = false;
    }
    qcv.notify_all();
    if (worker.joinable())
        worker.join();

    // 线程已退出: 丢掉残留任务里的 shared_ptr, 避免 Priv 自引用成环
    std::lock_guard<std::mutex> lk(qmx);
    tasks.clear();
}

void JZBleDriverWindowsPriv::runLoop()
{
    // 工作线程进 MTA: WinRT 对象都在这条线程创建/使用/释放
    bool apartmentOk = true;
    try
    {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    }
    catch (...)
    {
        apartmentOk = false;   // 线程已被初始化成别的模式: 继续跑(WinRT 依然可用)
    }

    for (;;)
    {
        std::deque<std::function<void()>> local;
        {
            std::unique_lock<std::mutex> lk(qmx);
            qcv.wait_for(lk, std::chrono::milliseconds(100), [this]() {
                return !running || !tasks.empty();
            });
            if (!running)
                break;
            local.swap(tasks);
        }

        for (auto &task : local)
        {
            try
            {
                task();
            }
            catch (const winrt::hresult_error &e)
            {
                jzWarning() << "[BleWindows] 任务抛出 WinRT 异常:" << winrt::to_string(e.message());
            }
            catch (const std::exception &e)
            {
                jzWarning() << "[BleWindows] 任务抛出异常:" << e.what();
            }
            catch (...)
            {
                jzWarning() << "[BleWindows] 任务抛出未知异常";
            }
        }

        // 扫描超时(在事件循环里检查, 不额外起定时线程)
        if (scanTimeoutActive && std::chrono::steady_clock::now() >= scanDeadline)
            doStopScan();
    }

    releaseAll();
    if (apartmentOk)
        winrt::uninit_apartment();
}

// ==================== Priv: 扫描 ====================

void JZBleDriverWindowsPriv::doStartScan()
{
    JZObjectPointer agentPtr;
    {
        std::lock_guard<std::mutex> lk(mx);
        agentPtr = scanAgent;
    }
    auto *agent = asAgent(agentPtr);
    if (!agent)
    {
        std::lock_guard<std::mutex> lk(mx);
        scanning = false;
        scanAgent = JZObjectPointer();
        return;
    }

    bool ok = false;
    try
    {
        // 先确认本机有可用的 BLE 适配器: 蓝牙关掉/无硬件时给出明确错误, 而不是"扫不到设备"
        auto adapter = WDB::BluetoothAdapter::GetDefaultAsync().get();
        if (!adapter)
        {
            JZBLEDeviceDiscoveryAgent::onError(agent, JZBLEDeviceDiscoveryAgent::InvalidBluetoothAdapter,
                                               "本机没有可用的蓝牙适配器");
        }
        else if (!adapter.IsLowEnergySupported())
        {
            JZBLEDeviceDiscoveryAgent::onError(agent, JZBLEDeviceDiscoveryAgent::UnsupportedDiscovery,
                                               "本机蓝牙适配器不支持低功耗(BLE)");
        }
        else
        {
            std::weak_ptr<JZBleDriverWindowsPriv> wp = shared_from_this();

            watcher = WADV::BluetoothLEAdvertisementWatcher();
            // 主动扫描: 才会发 SCAN_REQ, 拿到 scan response 里携带的完整设备名
            watcher.ScanningMode(WADV::BluetoothLEScanningMode::Active);
            watcher.Received([wp](const WADV::BluetoothLEAdvertisementWatcher &,
                                  const WADV::BluetoothLEAdvertisementReceivedEventArgs &args) {
                auto sp = wp.lock();
                if (!sp)
                    return;
                try
                {
                    sp->onAdvertisement(args);
                }
                catch (...)
                {
                }
            });
            watcher.Stopped([wp](const WADV::BluetoothLEAdvertisementWatcher &,
                                 const WADV::BluetoothLEAdvertisementWatcherStoppedEventArgs &args) {
                auto sp = wp.lock();
                if (!sp)
                    return;
                int err = 0;
                try
                {
                    err = (int)args.Error();
                }
                catch (...)
                {
                }
                sp->post([sp, err]() { sp->onWatcherStopped(err); });
            });

            watcher.Start();
            watcherRunning = true;

            int timeout = agent->lowEnergyDiscoveryTimeout();
            if (timeout > 0)
            {
                scanTimeoutActive = true;
                scanDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
            }
            ok = true;
        }
    }
    catch (const winrt::hresult_error &e)
    {
        JZBLEDeviceDiscoveryAgent::onError(agent, JZBLEDeviceDiscoveryAgent::InputOutputError,
                                           winrt::to_string(e.message()).c_str());
    }
    catch (...)
    {
        JZBLEDeviceDiscoveryAgent::onError(agent, JZBLEDeviceDiscoveryAgent::UnknownError,
                                           "启动 BLE 扫描失败");
    }

    if (!ok)
    {
        stopWatcher();
        std::lock_guard<std::mutex> lk(mx);
        scanning = false;
        scanAgent = JZObjectPointer();
    }
}

void JZBleDriverWindowsPriv::stopWatcher()
{
    if (watcher)
    {
        try
        {
            watcher.Stop();
        }
        catch (...)
        {
        }
    }
    watcher = WADV::BluetoothLEAdvertisementWatcher{nullptr};
    watcherRunning = false;
    scanTimeoutActive = false;
}

void JZBleDriverWindowsPriv::doStopScan()
{
    stopWatcher();
    JZObjectPointer agent;
    {
        std::lock_guard<std::mutex> lk(mx);
        scanning = false;
        agent = scanAgent;
        scanAgent = JZObjectPointer();
    }
    auto *a = asAgent(agent);
    if (a)
        JZBLEDeviceDiscoveryAgent::onScanFinished(a);
}

void JZBleDriverWindowsPriv::onWatcherStopped(int err)
{
    if (!watcherRunning)
        return;   // 我们自己停的, 已由 doStopScan 通知过

    stopWatcher();
    JZObjectPointer agent;
    {
        std::lock_guard<std::mutex> lk(mx);
        scanning = false;
        agent = scanAgent;
        scanAgent = JZObjectPointer();
    }
    auto *a = asAgent(agent);
    if (!a)
        return;
    if (err != 0)
        JZBLEDeviceDiscoveryAgent::onError(a, JZBLEDeviceDiscoveryAgent::InputOutputError,
                                           "BLE 扫描被系统终止(蓝牙关闭/适配器异常?)");
    JZBLEDeviceDiscoveryAgent::onScanFinished(a);
}

void JZBleDriverWindowsPriv::onAdvertisement(const WADV::BluetoothLEAdvertisementReceivedEventArgs &args)
{
    uint64_t a64 = args.BluetoothAddress();
    std::string addr = u64ToAddr(a64);
    std::string key  = normAddr(addr);

    std::string name;
    std::vector<JZBluetoothUuid> uuids;
    try
    {
        auto adv = args.Advertisement();
        name = winrt::to_string(adv.LocalName());
        for (auto const &g : adv.ServiceUuids())
            uuids.push_back(JZBluetoothUuid(guidToStr(g)));
    }
    catch (...)
    {
    }

    int atype = -1;
    try
    {
        atype = (int)args.BluetoothAddressType();
    }
    catch (...)
    {
    }

    JZObjectPointer agent;
    {
        std::lock_guard<std::mutex> lk(mx);
        if (!scanning)
            return;
        if (atype >= 0)
            addrTypes[key] = (uint8_t)atype;
        if (!name.empty())
            scanNames[key] = name;
        else
        {
            auto it = scanNames.find(key);
            if (it != scanNames.end())
                name = it->second;
        }
        agent = scanAgent;
    }

    auto *a = asAgent(agent);
    if (!a)
        return;

    JZBLEDeviceInfo info;
    info.setAddress(addr);
    info.setName(name);
    info.setRssi((int)args.RawSignalStrengthInDBm());
    info.setServiceUuids(uuids);
    JZBLEDeviceDiscoveryAgent::onDeviceDiscovered(a, info);
}

// ==================== Priv: 连接 ====================

WDB::BluetoothLEDevice JZBleDriverWindowsPriv::openDevice(uint64_t a64, int addrType)
{
    WDB::BluetoothLEDevice dev{nullptr};
    try
    {
        // 随机地址(随机静态/可解析私有)必须显式指定地址类型, 只按 public 查会拿不到对象
        if (addrType == (int)WDB::BluetoothAddressType::Random)
            dev = WDB::BluetoothLEDevice::FromBluetoothAddressAsync(a64, WDB::BluetoothAddressType::Random).get();
        if (!dev)
            dev = WDB::BluetoothLEDevice::FromBluetoothAddressAsync(a64).get();
        if (!dev)
            dev = WDB::BluetoothLEDevice::FromBluetoothAddressAsync(a64, WDB::BluetoothAddressType::Random).get();
    }
    catch (...)
    {
        return {nullptr};
    }
    return dev;
}

void JZBleDriverWindowsPriv::doConnect(const std::string &addr, const JZObjectPointer &ctrlPtr)
{
    std::string key = normAddr(addr);

    auto existing = conns.find(key);
    if (existing != conns.end())
    {
        // 已经连上: 直接回"连接成功", 避免重复 FromBluetoothAddressAsync + 重连
        JZBLEController *ctrl = asController(ctrlPtr);
        if (ctrl)
            JZBleDriver::centralOnDeviceConnected(ctrl, existing->second.addr.c_str());
        return;
    }

    int addrType = -1;
    {
        std::lock_guard<std::mutex> lk(mx);
        auto it = addrTypes.find(key);
        if (it != addrTypes.end())
            addrType = (int)it->second;
    }

    WDB::BluetoothLEDevice dev = openDevice(addrToU64(addr), addrType);
    if (!dev)
    {
        reportError(ctrlPtr, "BLE 设备不可达(该地址不在系统中, 或设备已离开范围/未开启广播)");
        return;
    }

    // Windows 没有"显式连接"接口: 连接由 GattSession(MaintainConnection=true) + 第一次 GATT 操作建立。
    // 顺序很重要 —— 必须先把 session 建立好并 set MaintainConnection, 再 GetGattServicesAsync,
    // 否则很容易直接拿到 Unreachable(对照实现 bleak 也是这个顺序)。
    WGATT::GattSession session{nullptr};
    try
    {
        session = WGATT::GattSession::FromDeviceIdAsync(dev.BluetoothDeviceId()).get();
    }
    catch (...)
    {
    }
    if (session)
    {
        try
        {
            session.MaintainConnection(true);
        }
        catch (...)
        {
        }
    }

    // Windows 的 BLE 栈首次连接经常返回 UNREACHABLE(官方样例/bleak 都靠重试绕过), 这里重试几次。
    WGATT::GattDeviceServicesResult svcRes{nullptr};
    bool     connected  = false;
    bool     hasStatus  = false;
    WGATT::GattCommunicationStatus lastStatus = WGATT::GattCommunicationStatus::Unreachable;
    for (int attempt = 1; attempt <= 9; ++attempt)
    {
        try
        {
            svcRes = dev.GetGattServicesAsync(WDB::BluetoothCacheMode::Uncached).get();
        }
        catch (const winrt::hresult_error &e)
        {
            jzWarning() << "[BleWindows] 连接尝试异常:" << winrt::to_string(e.message());
            svcRes = {nullptr};
        }
        catch (...)
        {
            svcRes = {nullptr};
        }

        if (svcRes)
        {
            lastStatus = svcRes.Status();
            hasStatus  = true;
            if (lastStatus == WGATT::GattCommunicationStatus::Success)
            {
                connected = true;
                break;
            }
            if (lastStatus != WGATT::GattCommunicationStatus::Unreachable)
                break;   // 其它错误(权限/协议)重试也没用
        }

        jzInfo() << "[BleWindows] 连接重试" << addr << "第" << attempt << "次";
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }

    if (!connected)
    {
        reportError(ctrlPtr, std::string("BLE 连接失败: ") +
                                 (hasStatus ? gattStatusName(lastStatus) : "服务发现无结果"));
        if (session)
        {
            try { session.MaintainConnection(false); } catch (...) {}
            try { session.Close(); } catch (...) {}
        }
        try { dev.Close(); } catch (...) {}
        return;
    }

    WinBleConn conn;
    conn.addr    = addr;
    conn.dev     = dev;
    conn.session = session;

    std::vector<std::string> svcUuids;
    for (auto const &svc : svcRes.Services())
    {
        std::string u = guidToStr(svc.Uuid());
        svcUuids.push_back(u);
        // WinRT 的 GattDeviceService 没有默认构造函数, 不能用 map::operator[]
        conn.svcObj.insert_or_assign(normUuid(u), svc);
    }

    std::weak_ptr<JZBleDriverWindowsPriv> wp = shared_from_this();
    try
    {
        conn.connToken = dev.ConnectionStatusChanged(
            [wp, key](const WDB::BluetoothLEDevice &, const winrt::Windows::Foundation::IInspectable &) {
                auto sp = wp.lock();
                if (!sp)
                    return;
                sp->post([sp, key]() { sp->refreshConnectionState(key); });
            });
        conn.hasConnToken = true;
    }
    catch (...)
    {
    }

    conns.insert_or_assign(key, std::move(conn));

    {
        std::lock_guard<std::mutex> lk(mx);
        connectedAddrs.insert(key);
        ctrlByAddr[key] = ctrlPtr;
        svcCache[key]   = svcUuids;
        erasePrefix(charCache, key + "|");
        erasePrefix(svcPtrCache, key + "|");
    }

    JZBLEController *ctrl = asController(ctrlPtr);
    if (ctrl)
        JZBleDriver::centralOnDeviceConnected(ctrl, addr.c_str());
}

void JZBleDriverWindowsPriv::refreshConnectionState(const std::string &key)
{
    auto it = conns.find(key);
    if (it == conns.end())
        return;

    bool connected = false;
    try
    {
        connected = (it->second.dev.ConnectionStatus() == WDB::BluetoothConnectionStatus::Connected);
    }
    catch (...)
    {
        connected = false;
    }
    if (connected)
        return;

    cleanupConn(key, true, true);
}

void JZBleDriverWindowsPriv::doDisconnect(const std::string &addr, bool notifyUpper)
{
    cleanupConn(normAddr(addr), notifyUpper, true);
}

void JZBleDriverWindowsPriv::cleanupConn(const std::string &key, bool notifyUpper, bool revokeEvents)
{
    auto it = conns.find(key);
    if (it == conns.end())
        return;

    std::string addr = it->second.addr;

    if (revokeEvents)
    {
        for (auto &kv : it->second.notify)
        {
            try
            {
                kv.second.chr.ValueChanged(kv.second.token);
            }
            catch (...)
            {
            }
        }
        it->second.notify.clear();

        if (it->second.hasConnToken)
        {
            try
            {
                it->second.dev.ConnectionStatusChanged(it->second.connToken);
            }
            catch (...)
            {
            }
            it->second.hasConnToken = false;
        }
    }

    if (it->second.session)
    {
        try { it->second.session.MaintainConnection(false); } catch (...) {}
        try { it->second.session.Close(); } catch (...) {}
    }
    if (it->second.dev)
    {
        try { it->second.dev.Close(); } catch (...) {}
    }

    conns.erase(it);

    JZObjectPointer ctrlPtr;
    {
        std::lock_guard<std::mutex> lk(mx);
        connectedAddrs.erase(key);
        auto cit = ctrlByAddr.find(key);
        if (cit != ctrlByAddr.end())
        {
            ctrlPtr = cit->second;
            ctrlByAddr.erase(cit);
        }
        svcCache.erase(key);
        erasePrefix(charCache, key + "|");
        erasePrefix(svcPtrCache, key + "|");
    }

    if (notifyUpper)
    {
        JZBLEController *ctrl = asController(ctrlPtr);
        if (ctrl)
            JZBleDriver::centralOnDeviceDisconnected(ctrl, addr.c_str());
    }
}

// ==================== Priv: GATT ====================

WGATT::GattDeviceService JZBleDriverWindowsPriv::findService(const std::string &addr, const std::string &svc)
{
    auto it = conns.find(normAddr(addr));
    if (it == conns.end())
        return {nullptr};
    auto sit = it->second.svcObj.find(normUuid(svc));
    if (sit == it->second.svcObj.end())
        return {nullptr};
    return sit->second;
}

WGATT::GattCharacteristic JZBleDriverWindowsPriv::findChar(const std::string &addr, const std::string &svc,
                                                            const std::string &chr)
{
    auto it = conns.find(normAddr(addr));
    if (it == conns.end())
        return {nullptr};
    auto cit = it->second.chars.find(normUuid(svc));
    if (cit == it->second.chars.end())
        return {nullptr};

    std::string want = normUuid(chr);
    for (auto const &c : cit->second)
    {
        try
        {
            if (normUuid(guidToStr(c.Uuid())) == want)
                return c;
        }
        catch (...)
        {
        }
    }
    return {nullptr};
}

void JZBleDriverWindowsPriv::doDiscoverServices(const std::string &addr, const JZObjectPointer &ctrlPtr)
{
    std::string key = normAddr(addr);
    auto it = conns.find(key);
    if (it == conns.end())
    {
        reportError(ctrlPtr, "BLE 服务发现失败: 设备未连接");
        return;
    }

    std::vector<std::string> uuids;
    try
    {
        auto res = it->second.dev.GetGattServicesAsync(WDB::BluetoothCacheMode::Uncached).get();
        if (!res || res.Status() != WGATT::GattCommunicationStatus::Success)
        {
            reportError(ctrlPtr, std::string("BLE 服务发现失败: ") +
                                     (res ? gattStatusName(res.Status()) : "无结果"));
            return;
        }
        it->second.svcObj.clear();
        for (auto const &svc : res.Services())
        {
            std::string u = guidToStr(svc.Uuid());
            uuids.push_back(u);
            it->second.svcObj.insert_or_assign(normUuid(u), svc);
        }
    }
    catch (const winrt::hresult_error &e)
    {
        reportError(ctrlPtr, std::string("BLE 服务发现失败: ") + winrt::to_string(e.message()));
        return;
    }
    catch (...)
    {
        reportError(ctrlPtr, "BLE 服务发现失败(未知异常)");
        return;
    }

    it->second.chars.clear();
    {
        std::lock_guard<std::mutex> lk(mx);
        svcCache[key] = uuids;
        erasePrefix(charCache, key + "|");
    }

    JZBLEController *ctrl = asController(ctrlPtr);
    if (ctrl)
        JZBleDriver::centralOnServicesDiscovered(ctrl, addr.c_str());
}

void JZBleDriverWindowsPriv::doDiscoverChars(const std::string &addr, const std::string &svc,
                                             const JZObjectPointer &svcPtr)
{
    JZBLEService *service = asService(svcPtr);
    std::string    key    = normAddr(addr);

    auto it = conns.find(key);
    if (it == conns.end())
    {
        jzWarning() << "[BleWindows] 特征发现失败: 设备未连接" << addr;
        return;
    }

    WGATT::GattDeviceService svcObj = findService(addr, svc);

    // 上层可能跳过 discoverServices 直接 discoverDetails: 这里兜底补一次服务枚举
    if (!svcObj)
    {
        try
        {
            auto res = it->second.dev.GetGattServicesAsync(WDB::BluetoothCacheMode::Uncached).get();
            if (res && res.Status() == WGATT::GattCommunicationStatus::Success)
            {
                for (auto const &s : res.Services())
                    it->second.svcObj.insert_or_assign(normUuid(guidToStr(s.Uuid())), s);
            }
        }
        catch (...)
        {
        }
        svcObj = findService(addr, svc);
    }
    if (!svcObj)
    {
        jzWarning() << "[BleWindows] 特征发现失败: 找不到服务" << svc;
        return;
    }

    std::vector<WinBleChar> entries;
    std::vector<WGATT::GattCharacteristic> objs;
    try
    {
        auto res = svcObj.GetCharacteristicsAsync(WDB::BluetoothCacheMode::Uncached).get();
        if (!res || res.Status() != WGATT::GattCommunicationStatus::Success)
        {
            jzWarning() << "[BleWindows] 特征发现失败:" << (res ? gattStatusName(res.Status()) : "无结果") << addr << svc;
            return;
        }
        for (auto const &c : res.Characteristics())
        {
            WinBleChar wc;
            wc.uuid  = guidToStr(c.Uuid());
            wc.props = mapCharProps(c.CharacteristicProperties());
            entries.push_back(wc);
            objs.push_back(c);
        }
    }
    catch (...)
    {
        jzWarning() << "[BleWindows] 特征发现异常" << addr << svc;
        return;
    }

    it->second.chars[normUuid(svc)] = objs;

    {
        std::lock_guard<std::mutex> lk(mx);
        charCache[makeKey(addr, svc)] = entries;
        if (service)
            svcPtrCache[makeKey(addr, svc)] = svcPtr;
    }

    if (service)
        JZBLEService::onCharacteristicsDiscovered(service, addr.c_str(), svc.c_str());
}

void JZBleDriverWindowsPriv::doReadChar(const std::string &addr, const std::string &svc,
                                        const std::string &chr, const JZObjectPointer &svcPtr)
{
    JZBLEService *service  = asService(svcPtr);
    WGATT::GattCharacteristic chrObj = findChar(addr, svc, chr);
    if (!chrObj)
    {
        jzWarning() << "[BleWindows] 读特征失败: 未找到特征" << addr << svc << chr;
        return;
    }

    std::string value;
    bool ok = false;
    try
    {
        auto res = chrObj.ReadValueAsync(WDB::BluetoothCacheMode::Uncached).get();
        if (res && res.Status() == WGATT::GattCommunicationStatus::Success)
        {
            value = toStdString(ibufToBytes(res.Value()));
            ok = true;
        }
        else
        {
            jzWarning() << "[BleWindows] 读特征失败:" << (res ? gattStatusName(res.Status()) : "无结果") << chr;
        }
    }
    catch (...)
    {
    }
    if (!ok)
        return;

    {
        std::lock_guard<std::mutex> lk(mx);
        auto cit = charCache.find(makeKey(addr, svc));
        if (cit != charCache.end())
        {
            std::string want = normUuid(chr);
            for (auto &wc : cit->second)
                if (normUuid(wc.uuid) == want)
                    wc.value = value;
        }
    }

    if (service)
        JZBLEService::onCharacteristicRead(service, addr.c_str(), svc.c_str(), chr.c_str(),
                                           toJzBytes(std::vector<uint8_t>(value.begin(), value.end())));
}

void JZBleDriverWindowsPriv::doWriteChar(const std::string &addr, const std::string &svc,
                                         const std::string &chr, const JZByteArray &value,
                                         bool noResponse, const JZObjectPointer &svcPtr)
{
    JZBLEService *service = asService(svcPtr);
    WGATT::GattCharacteristic chrObj = findChar(addr, svc, chr);
    if (!chrObj)
    {
        jzWarning() << "[BleWindows] 写特征失败: 未找到特征" << addr << svc << chr;
        if (service)
            JZBLEService::onCharacteristicWritten(service, addr.c_str(), svc.c_str(), chr.c_str(), value, false);
        return;
    }

    // 按当前 MTU 分包(MTU 含 3 字节 ATT 头; 未取到时按 BLE 默认 23 -> 20 字节负载)
    int mtu = 23;
    auto it = conns.find(normAddr(addr));
    if (it != conns.end() && it->second.session)
    {
        try
        {
            uint16_t m = it->second.session.MaxPduSize();
            if (m >= 23)
                mtu = (int)m;
        }
        catch (...)
        {
        }
    }
    int chunkSize = std::max(20, mtu - 3);

    WGATT::GattWriteOption option = noResponse ? WGATT::GattWriteOption::WriteWithoutResponse
                                               : WGATT::GattWriteOption::WriteWithResponse;

    bool allOk = true;
    int  total  = value.size();
    int  off    = 0;
    do
    {
        int n = std::min(chunkSize, total - off);
        JZByteArray part = (total > 0) ? value.mid(off, n) : JZByteArray();
        try
        {
            auto st = chrObj.WriteValueAsync(bytesToIbuf(part), option).get();
            if (st != WGATT::GattCommunicationStatus::Success)
            {
                jzWarning() << "[BleWindows] 写特征失败:" << gattStatusName(st) << chr << "offset" << off;
                allOk = false;
                break;
            }
        }
        catch (const winrt::hresult_error &e)
        {
            jzWarning() << "[BleWindows] 写特征异常:" << winrt::to_string(e.message()) << chr;
            allOk = false;
            break;
        }
        catch (...)
        {
            allOk = false;
            break;
        }
        off += n;

        // 无响应写的节奏控制: 连续灌太快会被对端丢弃
        if (noResponse && off < total)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (off < total);

    if (allOk)
    {
        std::lock_guard<std::mutex> lk(mx);
        auto cit = charCache.find(makeKey(addr, svc));
        if (cit != charCache.end())
        {
            std::string want = normUuid(chr);
            for (auto &wc : cit->second)
                if (normUuid(wc.uuid) == want)
                    wc.value.assign(value.constData(), value.size());
        }
    }

    if (service)
        JZBLEService::onCharacteristicWritten(service, addr.c_str(), svc.c_str(), chr.c_str(), value, allOk);
}

bool JZBleDriverWindowsPriv::doEnableNotify(const std::string &addr, const std::string &svc,
                                            const std::string &chr, bool enable,
                                            const JZObjectPointer &svcPtr)
{
    JZBLEService *service = asService(svcPtr);
    WGATT::GattCharacteristic chrObj = findChar(addr, svc, chr);
    if (!chrObj)
    {
        jzWarning() << "[BleWindows] 订阅失败: 未找到特征" << addr << svc << chr;
        return false;
    }

    auto key = normAddr(addr);
    auto it  = conns.find(key);
    if (it == conns.end())
    {
        jzWarning() << "[BleWindows] 订阅失败: 设备未连接" << addr;
        return false;
    }

    std::string nkey = normUuid(svc) + "|" + normUuid(chr);

    WGATT::GattClientCharacteristicConfigurationDescriptorValue cccd =
        WGATT::GattClientCharacteristicConfigurationDescriptorValue::None;
    if (enable)
    {
        uint32_t p = (uint32_t)chrObj.CharacteristicProperties();
        if (p & (uint32_t)WGATT::GattCharacteristicProperties::Notify)
            cccd = WGATT::GattClientCharacteristicConfigurationDescriptorValue::Notify;
        else if (p & (uint32_t)WGATT::GattCharacteristicProperties::Indicate)
            cccd = WGATT::GattClientCharacteristicConfigurationDescriptorValue::Indicate;
        else
        {
            jzWarning() << "[BleWindows] 订阅失败: 特征既无 Notify 也无 Indicate" << chr;
            return false;
        }
    }

    try
    {
        auto st = chrObj.WriteClientCharacteristicConfigurationDescriptorAsync(cccd).get();
        if (st != WGATT::GattCommunicationStatus::Success)
        {
            jzWarning() << "[BleWindows] 写 CCCD 失败:" << gattStatusName(st) << chr;
            return false;
        }
    }
    catch (const winrt::hresult_error &e)
    {
        jzWarning() << "[BleWindows] 写 CCCD 异常:" << winrt::to_string(e.message());
        return false;
    }
    catch (...)
    {
        return false;
    }

    if (!enable)
    {
        auto old = it->second.notify.find(nkey);
        if (old != it->second.notify.end())
        {
            try
            {
                old->second.chr.ValueChanged(old->second.token);
            }
            catch (...)
            {
            }
            it->second.notify.erase(old);
        }
        return true;
    }

    // 重复订阅: 先撤掉旧的处理器, 避免同一通知分发两遍
    auto old = it->second.notify.find(nkey);
    if (old != it->second.notify.end())
    {
        try
        {
            old->second.chr.ValueChanged(old->second.token);
        }
        catch (...)
        {
        }
        it->second.notify.erase(old);
    }

    std::string cbAddr = addr;
    std::string cbSvc  = svc;
    std::string cbChr  = chr;
    std::weak_ptr<JZBleDriverWindowsPriv> wp = shared_from_this();

    WinBleNotify reg;
    reg.chr = chrObj;
    reg.handler = WinBleNotifyHandler(
        [wp, cbAddr, cbSvc, cbChr, svcPtr](const WGATT::GattCharacteristic &,
                                           const WGATT::GattValueChangedEventArgs &args) {
            // 线程池线程: 只拷数据 + 转交上层(不做任何 WinRT 对象操作)
            std::vector<uint8_t> bytes;
            try
            {
                bytes = ibufToBytes(args.CharacteristicValue());
            }
            catch (...)
            {
            }
            if (!wp.lock())
                return;
            JZBLEService *service = asService(svcPtr);
            if (!service)
                return;
            JZByteArray val = toJzBytes(bytes);
            JZBLEService::onCharacteristicChanged(service, cbAddr.c_str(), cbSvc.c_str(), cbChr.c_str(), val);
        });

    try
    {
        reg.token = chrObj.ValueChanged(reg.handler);
    }
    catch (...)
    {
        jzWarning() << "[BleWindows] 注册通知回调失败" << chr;
        return false;
    }
    it->second.notify[nkey] = std::move(reg);

    if (service)
    {
        std::lock_guard<std::mutex> lk(mx);
        svcPtrCache[makeKey(addr, svc)] = svcPtr;
    }
    return true;
}

void JZBleDriverWindowsPriv::doReadDesc(const std::string &addr, const std::string &svc,
                                        const std::string &chr, const std::string &desc,
                                        const JZObjectPointer &svcPtr)
{
    JZBLEService *service = asService(svcPtr);
    WGATT::GattCharacteristic chrObj = findChar(addr, svc, chr);
    if (!chrObj)
    {
        jzWarning() << "[BleWindows] 读描述符失败: 未找到特征" << chr;
        return;
    }

    if (normUuid(desc) == kCccdUuid)
    {
        // CCCD 必须走专有接口(当普通描述符读会 AccessDenied)
        try
        {
            auto r = chrObj.ReadClientCharacteristicConfigurationDescriptorAsync().get();
            if (r.Status() != WGATT::GattCommunicationStatus::Success)
                return;
            uint16_t raw = 0;
            auto v = r.ClientCharacteristicConfigurationDescriptor();
            if (v == WGATT::GattClientCharacteristicConfigurationDescriptorValue::Notify)
                raw = 1;
            else if (v == WGATT::GattClientCharacteristicConfigurationDescriptorValue::Indicate)
                raw = 2;
            JZByteArray val;
            val.append((const char *)&raw, 2);
            if (service)
                JZBLEService::onDescriptorRead(service, addr.c_str(), svc.c_str(), chr.c_str(), val);
        }
        catch (...)
        {
        }
        return;
    }

    WGATT::GattDescriptor descObj{nullptr};
    try
    {
        auto res = chrObj.GetDescriptorsAsync(WDB::BluetoothCacheMode::Uncached).get();
        if (!res || res.Status() != WGATT::GattCommunicationStatus::Success)
            return;
        std::string want = normUuid(desc);
        for (auto const &d : res.Descriptors())
        {
            if (normUuid(guidToStr(d.Uuid())) == want)
            {
                descObj = d;
                break;
            }
        }
    }
    catch (...)
    {
    }
    if (!descObj)
    {
        jzWarning() << "[BleWindows] 读描述符失败: 未找到描述符" << desc;
        return;
    }

    try
    {
        auto res = descObj.ReadValueAsync(WDB::BluetoothCacheMode::Uncached).get();
        if (res && res.Status() == WGATT::GattCommunicationStatus::Success)
        {
            JZByteArray val = toJzBytes(ibufToBytes(res.Value()));
            if (service)
                JZBLEService::onDescriptorRead(service, addr.c_str(), svc.c_str(), chr.c_str(), val);
        }
    }
    catch (...)
    {
    }
}

void JZBleDriverWindowsPriv::doWriteDesc(const std::string &addr, const std::string &svc,
                                         const std::string &chr, const std::string &desc,
                                         const JZByteArray &value, const JZObjectPointer &svcPtr)
{
    JZBLEService *service = asService(svcPtr);
    WGATT::GattCharacteristic chrObj = findChar(addr, svc, chr);
    if (!chrObj)
    {
        jzWarning() << "[BleWindows] 写描述符失败: 未找到特征" << chr;
        return;
    }

    if (normUuid(desc) == kCccdUuid)
    {
        // 上层"写 0x2902 开通知"的既有语义 -> 转成 WinRT 的 CCCD 写(顺带注册 ValueChanged)
        bool enable = false;
        if (value.size() >= 1)
            enable = (value[0] != 0) || (value.size() > 1 && value[1] != 0);
        bool ok = doEnableNotify(addr, svc, chr, enable, svcPtr);
        if (service)
            JZBLEService::onDescriptorWritten(service, addr.c_str(), svc.c_str(), chr.c_str(), value, ok);
        return;
    }

    WGATT::GattDescriptor descObj{nullptr};
    try
    {
        auto res = chrObj.GetDescriptorsAsync(WDB::BluetoothCacheMode::Uncached).get();
        if (res && res.Status() == WGATT::GattCommunicationStatus::Success)
        {
            std::string want = normUuid(desc);
            for (auto const &d : res.Descriptors())
            {
                if (normUuid(guidToStr(d.Uuid())) == want)
                {
                    descObj = d;
                    break;
                }
            }
        }
    }
    catch (...)
    {
    }
    if (!descObj)
    {
        jzWarning() << "[BleWindows] 写描述符失败: 未找到描述符" << desc;
        return;
    }

    bool ok = false;
    try
    {
        auto st = descObj.WriteValueAsync(bytesToIbuf(value)).get();
        ok = (st == WGATT::GattCommunicationStatus::Success);
    }
    catch (...)
    {
        ok = false;
    }

    if (service)
        JZBLEService::onDescriptorWritten(service, addr.c_str(), svc.c_str(), chr.c_str(), value, ok);
}

void JZBleDriverWindowsPriv::doPair(const std::string &addr)
{
    std::string key = normAddr(addr);
    WDB::BluetoothLEDevice dev{nullptr};
    bool temp = false;

    auto it = conns.find(key);
    if (it != conns.end())
        dev = it->second.dev;
    else
    {
        int addrType = -1;
        {
            std::lock_guard<std::mutex> lk(mx);
            auto ait = addrTypes.find(key);
            if (ait != addrTypes.end())
                addrType = (int)ait->second;
        }
        dev  = openDevice(addrToU64(addr), addrType);
        temp = true;
    }

    if (!dev)
    {
        jzWarning() << "[BleWindows] 配对失败: 设备不可达" << addr;
        return;
    }

    try
    {
        auto pairing = dev.DeviceInformation().Pairing();
        if (pairing.IsPaired())
        {
            jzInfo() << "[BleWindows] 设备已配对" << addr;
        }
        else
        {
            auto res = pairing.PairAsync(WENUM::DevicePairingProtectionLevel::Encryption).get();
            jzInfo() << "[BleWindows] 配对结果" << addr << "status =" << (int)res.Status();
        }
    }
    catch (const winrt::hresult_error &e)
    {
        jzWarning() << "[BleWindows] 配对异常:" << winrt::to_string(e.message());
    }
    catch (...)
    {
        jzWarning() << "[BleWindows] 配对异常";
    }

    if (temp)
    {
        try { dev.Close(); } catch (...) {}
    }
}

// ==================== Priv: 释放 ====================

void JZBleDriverWindowsPriv::releaseAll()
{
    stopWatcher();
    std::vector<std::string> keys;
    for (auto &kv : conns)
        keys.push_back(kv.first);
    for (auto &k : keys)
        cleanupConn(k, false, true);
}

// ==================== 驱动对外接口 ====================

JZBleDriverWindows::JZBleDriverWindows()
{
    d = std::make_shared<JZBleDriverWindowsPriv>();
    d->startThread();
}

JZBleDriverWindows::~JZBleDriverWindows()
{
    if (d)
        d->stopThread();   // 工作线程收尾时会在 MTA 线程里释放全部 WinRT 对象
    d.reset();
}

// ---- 扫描 ----

void JZBleDriverWindows::startScan(JZBLEDeviceDiscoveryAgent *agent)
{
    if (!agent)
        return;
    auto sp = d;
    {
        std::lock_guard<std::mutex> lk(sp->mx);
        if (sp->scanning)
        {
            jzWarning() << "[BleWindows] 已有扫描在进行, 忽略重复 startScan";
            return;
        }
        sp->scanning = true;
        sp->scanAgent = agent->guardPointer();
    }
    sp->post([sp]() { sp->doStartScan(); });
}

void JZBleDriverWindows::stopScan(JZBLEDeviceDiscoveryAgent *agent)
{
    (void)agent;
    auto sp = d;
    sp->post([sp]() { sp->doStopScan(); });
}

bool JZBleDriverWindows::isScanning(JZBLEDeviceDiscoveryAgent *agent)
{
    auto sp = d;
    std::lock_guard<std::mutex> lk(sp->mx);
    return sp->scanning && agent && sp->scanAgent &&
           sp->scanAgent.object() == static_cast<JZObject *>(agent);
}

// ---- 连接 ----

void JZBleDriverWindows::connectToDevice(JZBLEController *ctrl, const std::vector<JZBleBondKey> &keys)
{
    if (!ctrl)
        return;
    if (!keys.empty())
        jzInfo() << "[BleWindows] Windows 自行管理配对/绑定密钥, 传入的 bond key 被忽略";

    std::string addr = ctrl->deviceInfo().address();
    JZObjectPointer ptr = ctrl->guardPointer();
    auto sp = d;
    sp->post([sp, addr, ptr]() { sp->doConnect(addr, ptr); });
}

void JZBleDriverWindows::disconnectFromDevice(JZBLEController *ctrl)
{
    if (!ctrl)
        return;
    std::string addr = ctrl->deviceInfo().address();

    auto sp = d;
    {
        std::lock_guard<std::mutex> lk(sp->mx);
        sp->connectedAddrs.erase(normAddr(addr));   // isConnected 立刻返回 false
    }
    sp->post([sp, addr]() { sp->doDisconnect(addr, false); });
}

bool JZBleDriverWindows::isConnected(JZBLEController *ctrl)
{
    if (!ctrl)
        return false;
    auto sp = d;
    std::lock_guard<std::mutex> lk(sp->mx);
    return sp->connectedAddrs.count(normAddr(ctrl->deviceInfo().address())) > 0;
}

// ---- 服务 / 特征发现 ----

void JZBleDriverWindows::discoverServices(const std::string &address, JZBLEController *ctrl)
{
    if (!ctrl)
        return;
    JZObjectPointer ptr = ctrl->guardPointer();
    auto sp = d;
    sp->post([sp, address, ptr]() { sp->doDiscoverServices(address, ptr); });
}

std::vector<JZBluetoothUuid> JZBleDriverWindows::services(const std::string &address)
{
    std::vector<JZBluetoothUuid> out;
    auto sp = d;
    std::lock_guard<std::mutex> lk(sp->mx);
    auto it = sp->svcCache.find(normAddr(address));
    if (it == sp->svcCache.end())
        return out;
    for (auto const &u : it->second)
        out.push_back(JZBluetoothUuid(u));
    return out;
}

void JZBleDriverWindows::discoverCharacteristics(const std::string &address, const std::string &serviceUuid,
                                                 JZBLEService *svc)
{
    if (!svc)
        return;
    JZObjectPointer ptr = svc->guardPointer();
    auto sp = d;
    sp->post([sp, address, serviceUuid, ptr]() { sp->doDiscoverChars(address, serviceUuid, ptr); });
}

std::vector<JZLowEnergyCharacteristic> JZBleDriverWindows::characteristics(const std::string &address,
                                                                           const std::string &serviceUuid)
{
    std::vector<JZLowEnergyCharacteristic> out;
    auto sp = d;
    std::lock_guard<std::mutex> lk(sp->mx);
    auto it = sp->charCache.find(makeKey(address, serviceUuid));
    if (it == sp->charCache.end())
        return out;
    for (auto const &wc : it->second)
    {
        JZLowEnergyCharacteristic ch;
        ch.setUuid(JZBluetoothUuid(wc.uuid));
        ch.setProperties(wc.props);
        ch.setValue(wc.value);
        out.push_back(ch);
    }
    return out;
}

// ---- 读写 / 订阅 ----

void JZBleDriverWindows::readCharacteristic(const std::string &address, const std::string &serviceUuid,
                                            const std::string &charUuid, JZBLEService *svc)
{
    if (!svc)
        return;
    JZObjectPointer ptr = svc->guardPointer();
    auto sp = d;
    sp->post([sp, address, serviceUuid, charUuid, ptr]() {
        sp->doReadChar(address, serviceUuid, charUuid, ptr);
    });
}

void JZBleDriverWindows::writeCharacteristic(const std::string &address, const std::string &serviceUuid,
                                             const std::string &charUuid, const JZByteArray &value,
                                             bool writeNoResponse, JZBLEService *svc)
{
    if (!svc)
        return;
    JZObjectPointer ptr = svc->guardPointer();
    auto sp = d;
    sp->post([sp, address, serviceUuid, charUuid, value, writeNoResponse, ptr]() {
        sp->doWriteChar(address, serviceUuid, charUuid, value, writeNoResponse, ptr);
    });
}

void JZBleDriverWindows::enableNotification(const std::string &address, const std::string &serviceUuid,
                                            const std::string &charUuid, bool enable, JZBLEService *svc)
{
    if (!svc)
        return;
    JZObjectPointer ptr = svc->guardPointer();
    auto sp = d;
    sp->post([sp, address, serviceUuid, charUuid, enable, ptr]() {
        sp->doEnableNotify(address, serviceUuid, charUuid, enable, ptr);
    });
}

void JZBleDriverWindows::readDescriptor(const std::string &address, const std::string &serviceUuid,
                                        const std::string &charUuid, const std::string &descUuid,
                                        JZBLEService *svc)
{
    if (!svc)
        return;
    JZObjectPointer ptr = svc->guardPointer();
    auto sp = d;
    sp->post([sp, address, serviceUuid, charUuid, descUuid, ptr]() {
        sp->doReadDesc(address, serviceUuid, charUuid, descUuid, ptr);
    });
}

void JZBleDriverWindows::writeDescriptor(const std::string &address, const std::string &serviceUuid,
                                         const std::string &charUuid, const std::string &descUuid,
                                         const JZByteArray &value, JZBLEService *svc)
{
    if (!svc)
        return;
    JZObjectPointer ptr = svc->guardPointer();
    auto sp = d;
    sp->post([sp, address, serviceUuid, charUuid, descUuid, value, ptr]() {
        sp->doWriteDesc(address, serviceUuid, charUuid, descUuid, value, ptr);
    });
}

void JZBleDriverWindows::requestPairing(const std::string &addr)
{
    auto sp = d;
    sp->post([sp, addr]() { sp->doPair(addr); });
}

// ---- Peripheral: Windows 后端暂不支持 ----

void JZBleDriverWindows::startAdvertising(JZBLEPeripheral *d)
{
    (void)d;
    jzWarning() << "[BleWindows] 暂不支持 Peripheral 角色(GATT Server): startAdvertising 被忽略";
}

void JZBleDriverWindows::stopAdvertising(JZBLEPeripheral *d)
{
    (void)d;
}

void JZBleDriverWindows::peripheralSendNotify(JZBLEPeripheral *d, JZBLEPeripheralConnect *connect,
                                              const JZBluetoothUuid &charUuid, const JZByteArray &value)
{
    (void)d;
    (void)connect;
    (void)charUuid;
    (void)value;
    jzWarning() << "[BleWindows] 暂不支持 Peripheral 角色: peripheralSendNotify 被忽略";
}

void JZBleDriverWindows::peripheralDisconnect(JZBLEPeripheral *d, JZBLEPeripheralConnect *connect)
{
    (void)d;
    (void)connect;
}

#else  // !JZ_BLE_WINDOWS_HAS_CXXWINRT

#include "JZBleDriverWindows.h"

JZBleDriverWindows::JZBleDriverWindows() {}
JZBleDriverWindows::~JZBleDriverWindows() {}

void JZBleDriverWindows::startScan(JZBLEDeviceDiscoveryAgent *agent) { (void)agent; }
void JZBleDriverWindows::stopScan(JZBLEDeviceDiscoveryAgent *agent) { (void)agent; }
bool JZBleDriverWindows::isScanning(JZBLEDeviceDiscoveryAgent *agent) { (void)agent; return false; }

void JZBleDriverWindows::connectToDevice(JZBLEController *ctl, const std::vector<JZBleBondKey> &keys)
{
    (void)ctl;
    (void)keys;
}
void JZBleDriverWindows::disconnectFromDevice(JZBLEController *ctl) { (void)ctl; }
bool JZBleDriverWindows::isConnected(JZBLEController *ctl) { (void)ctl; return false; }

void JZBleDriverWindows::discoverServices(const std::string &address, JZBLEController *ctl)
{
    (void)address;
    (void)ctl;
}
std::vector<JZBluetoothUuid> JZBleDriverWindows::services(const std::string &address)
{
    (void)address;
    return std::vector<JZBluetoothUuid>();
}

void JZBleDriverWindows::discoverCharacteristics(const std::string &address, const std::string &serviceUuid,
                                                  JZBLEService *svc)
{
    (void)address;
    (void)serviceUuid;
    (void)svc;
}
std::vector<JZLowEnergyCharacteristic> JZBleDriverWindows::characteristics(
    const std::string &address, const std::string &serviceUuid)
{
    (void)address;
    (void)serviceUuid;
    return std::vector<JZLowEnergyCharacteristic>();
}

void JZBleDriverWindows::readCharacteristic(const std::string &address, const std::string &serviceUuid,
                                             const std::string &charUuid, JZBLEService *svc)
{
    (void)address;
    (void)serviceUuid;
    (void)charUuid;
    (void)svc;
}
void JZBleDriverWindows::writeCharacteristic(const std::string &address, const std::string &serviceUuid,
                                              const std::string &charUuid, const JZByteArray &value,
                                              bool writeNoResponse, JZBLEService *svc)
{
    (void)address;
    (void)serviceUuid;
    (void)charUuid;
    (void)value;
    (void)writeNoResponse;
    (void)svc;
}
void JZBleDriverWindows::enableNotification(const std::string &address, const std::string &serviceUuid,
                                             const std::string &charUuid, bool enable, JZBLEService *svc)
{
    (void)address;
    (void)serviceUuid;
    (void)charUuid;
    (void)enable;
    (void)svc;
}
void JZBleDriverWindows::readDescriptor(const std::string &address, const std::string &serviceUuid,
                                         const std::string &charUuid, const std::string &descUuid,
                                         JZBLEService *svc)
{
    (void)address;
    (void)serviceUuid;
    (void)charUuid;
    (void)descUuid;
    (void)svc;
}
void JZBleDriverWindows::writeDescriptor(const std::string &address, const std::string &serviceUuid,
                                          const std::string &charUuid, const std::string &descUuid,
                                          const JZByteArray &value, JZBLEService *svc)
{
    (void)address;
    (void)serviceUuid;
    (void)charUuid;
    (void)descUuid;
    (void)value;
    (void)svc;
}

void JZBleDriverWindows::startAdvertising(JZBLEPeripheral *peripheral) { (void)peripheral; }
void JZBleDriverWindows::stopAdvertising(JZBLEPeripheral *peripheral) { (void)peripheral; }
void JZBleDriverWindows::peripheralSendNotify(JZBLEPeripheral *peripheral, JZBLEPeripheralConnect *connect,
                                               const JZBluetoothUuid &charUuid, const JZByteArray &value)
{
    (void)peripheral;
    (void)connect;
    (void)charUuid;
    (void)value;
}
void JZBleDriverWindows::peripheralDisconnect(JZBLEPeripheral *peripheral, JZBLEPeripheralConnect *connect)
{
    (void)peripheral;
    (void)connect;
}

void JZBleDriverWindows::requestPairing(const std::string &addr) { (void)addr; }

#endif  // JZ_BLE_WINDOWS_HAS_CXXWINRT
