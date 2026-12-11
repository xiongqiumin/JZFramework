/*
 * Windows 真机 BLE 验证工具(用 JZFramework 的 Windows BLE 后端, 即 WinRT 驱动)。
 *
 * 用法:
 *   test_ble_win                                 仅扫描(默认 8s), 打印发现的设备
 *   test_ble_win --scan 10000                    扫描 10s
 *   test_ble_win --addr AA:BB:CC:DD:EE:FF        扫描后连接该地址, 列服务/特征, 读第一个可读特征,
 *                                                并对第一个可 Notify/Indicate 的特征开订阅, 收 --hold 毫秒通知
 *   test_ble_win --addr .. --svc 0000fff0-... --chr 0000fff1-...     指定订阅的特征
 *   test_ble_win --addr .. --svc .. --chr .. --write 0102           订阅的同时往该特征写十六进制数据
 *
 * 说明:
 *   · 这个 exe 需要本机有蓝牙硬件, 所以**不注册为 ctest**, 只手工跑;
 *   · 扫描/连接/读写全部走 JZDriver::init() 注册的 Windows 后端(不是模拟器)。
 */

#include "JZApplication.h"
#include "JZBLEController.h"
#include "JZBLEDeviceDiscoveryAgent.h"
#include "JZBLEDeviceInfo.h"
#include "JZBLEService.h"
#include "JZBluetoothUuid.h"
#include "JZByteArray.h"
#include "JZSignal.h"
#include "JZStd.h"
#include "JZTimer.h"
#include "JZDebug.h"

#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdio>
#include <cstring>

namespace {

// 控制台是 GBK: 统一把 UTF-8 文案转一下, 避免中文乱码
void out(const std::string &utf8)
{
    std::string s = str_utf8_to_console(utf8);
    printf("%s\n", s.c_str());
}

std::string lower(std::string s)
{
    for (auto &c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}

std::string addrEqKey(const std::string &s)
{
    std::string r;
    for (char c : s)
        if (isxdigit((unsigned char)c))
            r.push_back((char)tolower((unsigned char)c));
    return r;
}

std::string hex(const JZByteArray &v)
{
    std::string s(v.constData(), v.size());
    JZByteArray h = JZByteArray(s.data(), (int)s.size()).toHex();
    return std::string(h.constData(), h.size());
}

std::string propsText(int p)
{
    std::string s;
    if (p & CHC_Read)           s += "R";
    if (p & CHC_Write)          s += "W";
    if (p & CHC_WriteNoResponse) s += "w";
    if (p & CHC_Notify)         s += "N";
    if (p & CHC_Indicate)       s += "I";
    return s.empty() ? "-" : s;
}

// 解析 "--write 0102AB" 这样的十六进制串
JZByteArray parseHex(const std::string &s)
{
    JZByteArray v;
    int hi = -1;
    for (char c : s)
    {
        if (!isxdigit((unsigned char)c))
            continue;
        int d = (c >= '0' && c <= '9') ? (c - '0') : ((char)tolower((unsigned char)c) - 'a' + 10);
        if (hi < 0)
            hi = d;
        else
        {
            v.push_back((char)((hi << 4) | d));
            hi = -1;
        }
    }
    return v;
}

} // namespace

class BleWinTest : public JZObject
{
public:
    BleWinTest(const std::string &addr, int scanMs, int holdMs, const std::string &svc,
               const std::string &chr, const std::string &writeHex, bool autoPick)
        : JZObject(nullptr), m_addr(addr), m_scanMs(scanMs), m_holdMs(holdMs),
          m_svc(svc), m_chr(chr), m_write(parseHex(writeHex)), m_auto(autoPick)
    {
        out("=== JZFramework Windows BLE 验证 ===");

        m_agent = new JZBLEDeviceDiscoveryAgent(this);
        connect(&m_agent->sigDeviceDiscovered, this, [this](const JZBLEDeviceInfo &info) { onDevice(info); });
        connect(&m_agent->sigFinished, this, [this]() { onScanFinished(); });
        connect(&m_agent->sigError, this, [this](int code, const std::string &msg) {
            out("扫描错误(" + std::to_string(code) + "): " + msg);
        });
        m_agent->setLowEnergyDiscoveryTimeout(m_scanMs);

        // 整体看门狗: 任何阶段卡住都不让它无限等
        m_guard = new JZTimer(this);
        m_guard->setSingleShot(true);
        connect(&m_guard->sigTimeout, this, [this]() {
            out("[超时] 流程未在 25s 内完成, 强制结束");
            finish();
        });
        m_guard->start(25000);

        // 让事件循环先转起来再开始扫描
        JZTimer::singleShot(10, this, [this]() {
            out("开始扫描(BLE 主动扫描, " + std::to_string(m_scanMs) + "ms) ...");
            m_agent->start();
        });
    }

private:
    // ---- 扫描 ----
    void onDevice(const JZBLEDeviceInfo &info)
    {
        m_devices[addrEqKey(info.address())] = info;
        if (m_addr.empty() && !m_printed.insert(addrEqKey(info.address())).second)
            return;   // 只扫描时: 每个地址只打印一次, 免得刷屏
        if (!m_addr.empty() && !m_printed.insert(addrEqKey(info.address())).second)
            return;   // 连接模式同样每个设备打一次

        char line[512];
        snprintf(line, sizeof(line), "  %s  rssi=%-4d  name=%s  svc=%d",
                 info.address().c_str(), info.rssi(), info.name().c_str(),
                 (int)info.serviceUuids().size());
        out(line);
    }

    void onScanFinished()
    {
        char line[256];
        snprintf(line, sizeof(line), "扫描结束, 共发现 %d 个设备", (int)m_devices.size());
        out(line);

        if (m_auto)
        {
            // --auto: 挑"有名字 + 广播了服务 UUID"里信号最强的那个, 保证本次真的在附近
            bool            found = false;
            int             best  = -1000;
            JZBLEDeviceInfo pick;
            for (auto &kv : m_devices)
            {
                const JZBLEDeviceInfo &d = kv.second;
                if (d.name().empty() || d.serviceUuids().empty())
                    continue;
                if (!found || d.rssi() > best)
                {
                    found = true;
                    best  = d.rssi();
                    pick  = d;
                }
            }
            if (!found)
            {
                out("--auto: 没有找到\"有名字且带服务 UUID\"的设备, 结束");
                finish();
                return;
            }
            m_addr = pick.address();
            out("--auto: 选中 " + pick.address() + " (" + pick.name() + ", rssi=" +
                std::to_string(pick.rssi()) + ")");
        }

        if (m_addr.empty())
        {
            finish();
            return;
        }

        JZBLEDeviceInfo target;
        auto it = m_devices.find(addrEqKey(m_addr));
        if (it != m_devices.end())
            target = it->second;
        else
        {
            out("扫描结果里没有该地址, 直接按已知地址尝试连接");
            target.setAddress(m_addr);
        }

        out("连接: " + target.address() + " ...");
        m_ctrl = new JZBLEController(this);
        connect(&m_ctrl->sigConnected, this, [this]() { onConnected(); });
        connect(&m_ctrl->sigDisconnected, this, [this]() { out("[事件] 连接已断开"); });
        connect(&m_ctrl->sigDiscoveryFinished, this, [this]() { onServicesDiscovered(); });
        connect(&m_ctrl->sigError, this, [this](const std::string &msg) {
            out("连接/服务发现错误: " + msg);
            finish();
        });
        m_ctrl->connectToDevice(target);
    }

    // ---- 连接 / 服务 ----
    void onConnected()
    {
        out("已连接, 开始发现服务 ...");
        m_ctrl->discoverServices();
    }

    void onServicesDiscovered()
    {
        auto svcs = m_ctrl->services();
        char line[256];
        snprintf(line, sizeof(line), "服务数: %d", (int)svcs.size());
        out(line);

        m_pending = 0;
        for (auto &u : svcs)
        {
            out("  service: " + u.toString());
            JZBLEService *svc = m_ctrl->createService(u);
            if (!svc)
                continue;
            m_services.push_back(svc);
            ++m_pending;

            connect(&svc->sigStateChanged, this, [this, svc](int state) {
                // 3 = JZBLEService::Discovered
                if (state == JZBLEService::Discovered)
                    onServiceReady(svc);
            });
            connect(&svc->sigCharacteristicRead, this,
                    [](const JZLowEnergyCharacteristic &ch, const JZByteArray &val) {
                        out("  [读] " + ch.uuid().toString() + " = " + hex(val));
                    });
            connect(&svc->sigCharacteristicChanged, this,
                    [](const JZLowEnergyCharacteristic &ch, const JZByteArray &val) {
                        out("  [通知] " + ch.uuid().toString() + " = " + hex(val));
                    });
            connect(&svc->sigDescriptorWritten, this,
                    [](const JZLowEnergyDescriptor &, const JZByteArray &val) {
                        out("  [CCCD 写入完成] " + hex(val));
                    });

            svc->discoverDetails();
        }

        if (m_pending == 0)
            finish();
    }

    void onServiceReady(JZBLEService *svc)
    {
        auto chars = svc->characteristics();
        char line[512];
        for (auto &ch : chars)
        {
            snprintf(line, sizeof(line), "    char: %s  prop=%s",
                     ch.uuid().toString().c_str(), propsText(ch.properties()).c_str());
            out(line);
        }

        // 指定了 --svc/--chr: 只处理这一个
        if (!m_svc.empty() && !m_chr.empty() && lower(svc->serviceUuid().toString()) == lower(normalizeUuid(m_svc)))
        {
            JZBluetoothUuid target(normalizeUuid(m_chr));
            subscribe(svc, target, chars);
            --m_pending;
        }
        else
        {
            // 默认: 第一个可 Notify/Indicate 的开订阅(跳过 Service Changed 0x2a05,
            // 它的 CCCD 只能由系统改, 应用写会被拒绝), 第一个可读的读一次
            bool did = false;
            for (auto &ch : chars)
            {
                if (normalizeUuid(ch.uuid().toString()) == "00002a05-0000-1000-8000-00805f9b34fb")
                    continue;
                if (ch.properties() & (CHC_Notify | CHC_Indicate))
                {
                    subscribe(svc, ch.uuid(), chars);
                    did = true;
                    break;
                }
            }
            for (auto &ch : chars)
            {
                if (normalizeUuid(ch.uuid().toString()) == "00002a05-0000-1000-8000-00805f9b34fb")
                    continue;
                if (ch.properties() & CHC_Read)
                {
                    out("  [读] 请求: " + ch.uuid().toString());
                    svc->readCharacteristic(ch.uuid());
                    break;
                }
            }
            if (!did && m_pending == 0)
                out("  该服务没有可订阅特征");
            --m_pending;
        }

        if (m_pending == 0)
            scheduleFinish();
    }

    void subscribe(JZBLEService *svc, const JZBluetoothUuid &ch,
                   const std::vector<JZLowEnergyCharacteristic> &chars)
    {
        bool ok = false;
        for (auto &c : chars)
        {
            if (c.uuid() == ch)
            {
                if (!(c.properties() & (CHC_Notify | CHC_Indicate)))
                {
                    out("  [订阅] 跳过的特征不支持 Notify/Indicate");
                    return;
                }
                ok = true;
                break;
            }
        }
        if (!ok)
        {
            out("  [订阅] 特征不存在: " + ch.toString());
            return;
        }

        out("  [订阅] " + ch.toString());
        JZByteArray cccd;
        char v[2] = {1, 0};
        cccd.append(v, 2);
        svc->writeDescriptor(ch, JZBluetoothUuid((uint32_t)0x2902), cccd);

        if (!m_write.isEmpty())
        {
            out("  [写] " + ch.toString() + " <- " + hex(m_write));
            svc->writeCharacteristic(ch, m_write, false);
        }
    }

    // 所有服务都发现完了: 停留一段时间收通知, 再退出
    void scheduleFinish()
    {
        if (m_holdStarted)
            return;
        m_holdStarted = true;
        out("等待通知 " + std::to_string(m_holdMs) + " ms ...");
        JZTimer::singleShot(m_holdMs, this, [this]() { finish(); });
    }

    void finish()
    {
        if (m_done)
            return;
        m_done = true;
        if (m_guard)
            m_guard->stop();
        if (m_ctrl)
            m_ctrl->disconnectFromDevice();
        out("=== 结束 ===");
        JZApplication::instance()->quit();
    }

    // 把 "fff0" 这类短 UUID 展开成 128-bit 形式, 便于与 toString() 比较
    static std::string normalizeUuid(const std::string &s)
    {
        std::string u = lower(s);
        if (u.size() == 4)
            return "0000" + u + "-0000-1000-8000-00805f9b34fb";
        if (u.size() == 8)
            return u + "-0000-1000-8000-00805f9b34fb";
        return u;
    }

    std::string m_addr;
    int         m_scanMs = 8000;
    int         m_holdMs = 8000;
    std::string m_svc;
    std::string m_chr;
    JZByteArray m_write;
    bool        m_auto = false;

    JZBLEDeviceDiscoveryAgent *m_agent = nullptr;
    JZBLEController           *m_ctrl  = nullptr;
    JZTimer                   *m_guard = nullptr;
    std::vector<JZBLEService *> m_services;

    std::map<std::string, JZBLEDeviceInfo> m_devices;
    std::set<std::string>                  m_printed;

    int  m_pending = 0;
    bool m_holdStarted = false;
    bool m_done = false;
};

int main(int argc, char *argv[])
{
    std::string addr, svc, chr, writeHex;
    int  scanMs = 8000;
    int  holdMs = 8000;
    bool autoPick = false;

    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        auto next = [&](std::string &dst) {
            if (i + 1 < argc)
                dst = argv[++i];
        };
        if (a == "--addr")       next(addr);
        else if (a == "--svc")   next(svc);
        else if (a == "--chr")   next(chr);
        else if (a == "--write") next(writeHex);
        else if (a == "--auto")  autoPick = true;
        else if (a == "--scan" && i + 1 < argc) scanMs = atoi(argv[++i]);
        else if (a == "--hold" && i + 1 < argc) holdMs = atoi(argv[++i]);
        else if (a == "-h" || a == "--help")
        {
            out("用法: test_ble_win [--scan ms] [--addr xx:xx:xx:xx:xx:xx | --auto] [--svc uuid] [--chr uuid] [--write hex] [--hold ms]");
            return 0;
        }
    }

    // JZApplication 的构造/析构里已经做了 JZDriver::init/deinit(会注册 Windows BLE 后端),
    // 这里不要再调一次, 否则驱动会被替换掉(日志里会刷 "instance already set, replacing")。
    JZApplication app;

    BleWinTest test(addr, scanMs, holdMs, svc, chr, writeHex, autoPick);

    return app.exec();
}
