#ifndef JZ_BLE_DRIVER_WINDOWS_H_
#define JZ_BLE_DRIVER_WINDOWS_H_
#include "JZBleDriver.h"
#include <memory>

// Windows 10/11 的 BLE 后端(基于 WinRT: Windows.Devices.Bluetooth)。
//
// 实现范围
//   · Central(主机): 扫描 / 连接 / 服务与特征发现 / 读 / 写(含按 MTU 分包) / 订阅通知 / 描述符读写 / 配对
//   · Peripheral(从机): Windows 没有等价易用的通用 GATT Server 通道(需 GattServiceProvider 且依赖
//     具体蓝牙硬件/驱动), 本后端暂未实现, 相关接口只记一条告警日志、不做任何事。
//
// 平台差异(与 ESP32 后端不同, 上层需知)
//   · 配对与绑定密钥由 Windows 自己管理: connectToDevice 的 keys / setBondKey 被忽略,
//     sigBondKeyReported 不会上报(系统不把 LTK/IRK 暴露给应用)。
//   · 所有 GATT 操作在本驱动内部串行化执行(单工作线程 + WinRT 异步同步化), 语义与 ESP32 的
//     "回调驱动" 一致: 结果仍通过 JZBLEService / JZBLEController 的静态分发回到上层线程。
//
// ⚠ 本头文件不得出现任何 winrt 头: 核心库整体按 C++14 编译, C++/WinRT 要求 C++17,
//   所以只有 JZBleDriverWindows.cpp 单独以 /std:c++17 编译(见 JZBle.cmake 里按源文件设的编译选项),
//   WinRT 类型全部锁在 pImpl 里。
struct JZBleDriverWindowsPriv;

class JZFRAMEWORK_API JZBleDriverWindows : public JZBleDriver
{
public:
    JZBleDriverWindows();
    ~JZBleDriverWindows() override;

    // === Central ===
    void startScan(JZBLEDeviceDiscoveryAgent *agent) override;
    void stopScan(JZBLEDeviceDiscoveryAgent *agent) override;
    bool isScanning(JZBLEDeviceDiscoveryAgent *agent) override;

    void connectToDevice(JZBLEController *d, const std::vector<JZBleBondKey> &keys) override;
    void disconnectFromDevice(JZBLEController *d) override;
    bool isConnected(JZBLEController *d) override;

    void discoverServices(const std::string &address, JZBLEController *d) override;
    std::vector<JZBluetoothUuid> services(const std::string &address) override;

    void discoverCharacteristics(const std::string &address, const std::string &serviceUuid,
                                 JZBLEService *d) override;
    std::vector<JZLowEnergyCharacteristic> characteristics(const std::string &address,
                                                           const std::string &serviceUuid) override;

    void readCharacteristic(const std::string &address, const std::string &serviceUuid,
                            const std::string &charUuid, JZBLEService *d) override;
    void writeCharacteristic(const std::string &address, const std::string &serviceUuid,
                             const std::string &charUuid, const JZByteArray &value,
                             bool writeNoResponse, JZBLEService *d) override;
    void enableNotification(const std::string &address, const std::string &serviceUuid,
                            const std::string &charUuid, bool enable, JZBLEService *d) override;
    void readDescriptor(const std::string &address, const std::string &serviceUuid,
                        const std::string &charUuid, const std::string &descUuid,
                        JZBLEService *d) override;
    void writeDescriptor(const std::string &address, const std::string &serviceUuid,
                         const std::string &charUuid, const std::string &descUuid,
                         const JZByteArray &value, JZBLEService *d) override;

    // === Peripheral(暂不支持) ===
    void startAdvertising(JZBLEPeripheral *d) override;
    void stopAdvertising(JZBLEPeripheral *d) override;
    void peripheralSendNotify(JZBLEPeripheral *d, JZBLEPeripheralConnect *connect,
                              const JZBluetoothUuid &charUuid, const JZByteArray &value) override;
    void peripheralDisconnect(JZBLEPeripheral *d, JZBLEPeripheralConnect *connect) override;

    // 主动发起系统配对(Windows 自己保存/使用绑定密钥, 不回灌给应用)
    void requestPairing(const std::string &addr) override;

private:
    std::shared_ptr<JZBleDriverWindowsPriv> d;
};

#endif // !JZ_BLE_DRIVER_WINDOWS_H_
