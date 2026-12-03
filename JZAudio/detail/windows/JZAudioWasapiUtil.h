#pragma once
// WASAPI 后端的共用小工具：COM 生命周期、WAVEFORMATEX <-> JZAudioFormat、端点枚举。
// 只在 detail/windows 内部使用，不进公共头。
#include <Windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <cstring>
#include <string>
#include <vector>

#include "JZAudioDeviceInfo.h"
#include "JZAudioFormat.h"
#include "JZStd.h"

namespace jzwasapi
{
using Microsoft::WRL::ComPtr;

// KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT 的字面值，就地定义避免 initguid 重复定义。
inline const GUID& pcmSubtype()
{
    static const GUID g = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
    return g;
}
inline const GUID& floatSubtype()
{
    static const GUID g = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
    return g;
}
// CLSID_MMDeviceEnumerator 由 SDK 头声明为 extern，但 Windows SDK 的库并不导出它，
// 直接链接会 LNK2001；就地给出 GUID（BCDE0395-E52F-467C-8E3D-C4579291692E）。
inline const GUID& deviceEnumeratorClsid()
{
    static const GUID g = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
    return g;
}

// 主线程可能已经是 STA（WebView2 等），此时 CoInitializeEx(MTA) 返回 RPC_E_CHANGED_MODE：
// COM 仍可用，只是不能由我们反初始化。
class ComScope
{
public:
    ComScope() : m_hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComScope() { if (SUCCEEDED(m_hr)) CoUninitialize(); }
    // RPC_E_CHANGED_MODE = 调用线程已是 STA（WebView2 等），COM 照样能用，只是不归我们释放。
    bool ok() const { return SUCCEEDED(m_hr) || m_hr == RPC_E_CHANGED_MODE; }
private:
    HRESULT m_hr;
};

inline bool makeWaveFormat(const JZAudioFormat& f, WAVEFORMATEXTENSIBLE& out)
{
    std::memset(&out, 0, sizeof(out));
    if (f.channelCount < 1 || f.channelCount > 2 || f.sampleRate <= 0)
        return false;

    int bits = 0;
    bool extensible = false;
    GUID sub = pcmSubtype();
    switch (f.sampleFormat) {
    case JZAudioFormat::UInt8: bits = 8; break;
    case JZAudioFormat::Int16: bits = 16; break;
    case JZAudioFormat::Int32: bits = 32; extensible = true; break;
    case JZAudioFormat::Float: bits = 32; extensible = true; sub = floatSubtype(); break;
    default: return false;
    }

    WAVEFORMATEX& w = out.Format;
    w.wFormatTag = extensible ? WAVE_FORMAT_EXTENSIBLE : WAVE_FORMAT_PCM;
    w.nChannels = static_cast<WORD>(f.channelCount);
    w.nSamplesPerSec = static_cast<DWORD>(f.sampleRate);
    w.wBitsPerSample = static_cast<WORD>(bits);
    w.nBlockAlign = static_cast<WORD>(w.nChannels * bits / 8);
    w.nAvgBytesPerSec = w.nSamplesPerSec * w.nBlockAlign;

    if (extensible) {
        w.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        out.Samples.wValidBitsPerSample = static_cast<WORD>(bits);
        // SPEAKER_FRONT_CENTER / SPEAKER_FRONT_LEFT|SPEAKER_FRONT_RIGHT
        out.dwChannelMask = f.channelCount == 1 ? 0x4 : 0x3;
        out.SubFormat = sub;
    }
    return true;
}

inline bool waveToFormat(const WAVEFORMATEX& in, JZAudioFormat& out)
{
    WORD tag = in.wFormatTag;
    int bits = in.wBitsPerSample;
    if (tag == WAVE_FORMAT_EXTENSIBLE && in.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const WAVEFORMATEXTENSIBLE& ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(in);
        if (IsEqualGUID(ext.SubFormat, floatSubtype()))
            tag = WAVE_FORMAT_IEEE_FLOAT;
        else if (IsEqualGUID(ext.SubFormat, pcmSubtype()))
            tag = WAVE_FORMAT_PCM;
        else
            return false;
        if (ext.Samples.wValidBitsPerSample > 0)
            bits = ext.Samples.wValidBitsPerSample;
    }

    JZAudioFormat::SampleFormat sf = JZAudioFormat::UnknownSampleFormat;
    if (tag == WAVE_FORMAT_IEEE_FLOAT && bits == 32)
        sf = JZAudioFormat::Float;
    else if (tag == WAVE_FORMAT_PCM) {
        if (bits == 8) sf = JZAudioFormat::UInt8;
        else if (bits == 16) sf = JZAudioFormat::Int16;
        else if (bits == 32) sf = JZAudioFormat::Int32;
    }
    if (sf == JZAudioFormat::UnknownSampleFormat || in.nChannels < 1 || in.nSamplesPerSec <= 0)
        return false;

    out.channelCount = in.nChannels;
    out.sampleRate = static_cast<int>(in.nSamplesPerSec);
    out.sampleFormat = sf;
    return true;
}

inline std::wstring deviceIdOf(IMMDevice* dev)
{
    LPWSTR p = nullptr;
    if (FAILED(dev->GetId(&p)) || !p)
        return std::wstring();
    std::wstring id(p);
    CoTaskMemFree(p);
    return id;
}

inline std::string friendlyNameOf(IMMDevice* dev, const std::string& fallback)
{
    ComPtr<IPropertyStore> props;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props)))
        return fallback;
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) && var.pwszVal) {
        std::string name = wstr_to_str(var.pwszVal);
        PropVariantClear(&var);
        return name;
    }
    PropVariantClear(&var);
    return fallback;
}

// 默认端点排第一：JZAudioOutput::open() / JZAudioInput::open() 用 list[0] 当默认设备。
inline std::vector<JZAudioDeviceInfo> enumDevices(EDataFlow flow, bool isInput)
{
    std::vector<JZAudioDeviceInfo> result;
    ComScope com;
    if (!com.ok())
        return result;

    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(deviceEnumeratorClsid(), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
        return result;

    ComPtr<IMMDevice> def;
    std::wstring defaultId;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, eMultimedia, &def)) && def)
        defaultId = deviceIdOf(def.Get());

    auto append = [&](IMMDevice* dev) {
        const std::wstring wid = deviceIdOf(dev);
        if (wid.empty())
            return;
        JZAudioDeviceInfo info;
        info.id = wstr_to_str(wid);
        info.name = friendlyNameOf(dev, info.id);
        info.isInput = isInput;
        result.push_back(info);
    };

    if (def)
        append(def.Get());

    ComPtr<IMMDeviceCollection> coll;
    if (SUCCEEDED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &coll))) {
        UINT count = 0;
        coll->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(coll->Item(i, &dev)) || !dev)
                continue;
            const std::wstring wid = deviceIdOf(dev.Get());
            if (wid == defaultId)
                continue;
            append(dev.Get());
        }
    }
    return result;
}

// device.id 是 endpoint id；拔插后失效就退回系统默认端点，不让 open() 卡在旧设备上。
inline ComPtr<IMMDevice> resolveDevice(const JZAudioDeviceInfo& device, EDataFlow flow)
{
    ComPtr<IMMDevice> result;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(deviceEnumeratorClsid(), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))))
        return result;

    if (!device.id.empty()) {
        const std::wstring wid = str_to_wstr(device.id);
        en->GetDevice(wid.c_str(), &result);
    }
    if (!result)
        en->GetDefaultAudioEndpoint(flow, eMultimedia, &result);
    return result;
}
} // namespace jzwasapi
