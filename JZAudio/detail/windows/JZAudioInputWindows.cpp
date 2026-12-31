#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#include "JZAudioInputWindows.h"
#include "JZAudioInput.h"
#include "JZAudioUtils.h"
#include "JZDebug.h"
#include "JZThread.h"
#include "JZAudioWasapiUtil.h"

using jzwasapi::ComPtr;

struct JZAudioInputWindows::Impl
{
    explicit Impl(JZAudioInput* o) : owner(o) {}

    JZAudioInput* owner = nullptr;
    JZAudioDeviceInfo device;
    JZAudioFormat userFormat;
    JZAudioFormat streamFormat;
    WAVEFORMATEXTENSIBLE requested = {};
    int bytesPerFrame = 0;

    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool initDone = false;
    bool initOk = false;
    bool running = false;
    std::atomic<bool> stop{ false };
    HANDLE stopEvent = nullptr;

    void finishInit(bool ok)
    {
        {
            std::lock_guard<std::mutex> lk(mutex);
            initDone = true;
            initOk = ok;
            running = ok;
        }
        cv.notify_all();
    }

    void run()
    {
        jzwasapi::ComScope com;
        if (!com.ok()) {
            jzWarning() << "JZAudioInputWindows: CoInitializeEx failed";
            finishInit(false);
            return;
        }

        ComPtr<IMMDevice> dev = jzwasapi::resolveDevice(device, eCapture);
        if (!dev) {
            jzWarning() << "JZAudioInputWindows: no capture endpoint";
            finishInit(false);
            return;
        }

        auto makeClient = [&](WAVEFORMATEXTENSIBLE& fmt, ComPtr<IAudioClient>& out) -> HRESULT {
            ComPtr<IAudioClient> c;
            HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &c);
            if (FAILED(hr))
                return hr;
            hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                               0, 0, reinterpret_cast<WAVEFORMATEX*>(&fmt), nullptr);
            if (SUCCEEDED(hr))
                out = c;
            return hr;
        };

        ComPtr<IAudioClient> client;
        WAVEFORMATEXTENSIBLE chosen = requested;
        streamFormat = userFormat;
        HRESULT hr = makeClient(chosen, client);

        if (FAILED(hr)) {
            ComPtr<IAudioClient> probe;
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &probe)))
                probe->GetMixFormat(&mix);
            if (mix && jzwasapi::waveToFormat(*mix, streamFormat)) {
                std::memset(&chosen, 0, sizeof(chosen));
                std::memcpy(&chosen.Format, mix, sizeof(WAVEFORMATEX));
                size_t extra = mix->cbSize;
                const size_t room = sizeof(chosen) - sizeof(WAVEFORMATEX);
                if (extra > room)
                    extra = room;
                if (extra > 0) {
                    std::memcpy(reinterpret_cast<BYTE*>(&chosen) + sizeof(WAVEFORMATEX),
                                reinterpret_cast<BYTE*>(mix) + sizeof(WAVEFORMATEX), extra);
                }
                client.Reset();
                hr = makeClient(chosen, client);
            }
            if (mix)
                CoTaskMemFree(mix);
        }
        if (FAILED(hr) || !client) {
            jzWarning() << "JZAudioInputWindows: IAudioClient::Initialize failed, hr=" << (int32_t)hr;
            finishInit(false);
            return;
        }

        ComPtr<IAudioCaptureClient> capture;
        if (FAILED(client->GetService(__uuidof(IAudioCaptureClient), &capture)) || !capture) {
            finishInit(false);
            return;
        }

        HANDLE audioEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (!audioEvent || FAILED(client->SetEventHandle(audioEvent))) {
            if (audioEvent)
                CloseHandle(audioEvent);
            finishInit(false);
            return;
        }

        bytesPerFrame = chosen.Format.nBlockAlign;
        if (bytesPerFrame <= 0) {
            CloseHandle(audioEvent);
            finishInit(false);
            return;
        }

        const bool direct = userFormat.sampleRate == streamFormat.sampleRate &&
                            userFormat.channelCount == streamFormat.channelCount &&
                            userFormat.sampleFormat == streamFormat.sampleFormat;

        if (FAILED(client->Start())) {
            CloseHandle(audioEvent);
            finishInit(false);
            return;
        }
        finishInit(true);

        HANDLE waits[2] = { stopEvent, audioEvent };
        while (!stop.load()) {
            const DWORD r = WaitForMultipleObjects(2, waits, FALSE, 100);
            if (r == WAIT_OBJECT_0)
                break;
            if (r != WAIT_OBJECT_0 + 1 && r != WAIT_TIMEOUT)
                continue;

            JZByteArray packet;
            UINT32 packetSize = 0;
            while (SUCCEEDED(capture->GetNextPacketSize(&packetSize)) && packetSize > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr)))
                    break;
                if (data && frames > 0 && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    const int bytes = static_cast<int>(frames) * bytesPerFrame;
                    if (direct)
                        packet.append(reinterpret_cast<const char*>(data), bytes);
                    else {
                        JZByteArray converted = audioTrans(
                            JZByteArrayView(reinterpret_cast<const char*>(data), bytes),
                            streamFormat, userFormat);
                        packet.append(converted);
                    }
                }
                capture->ReleaseBuffer(frames);
            }
            if (!packet.isEmpty()) {
                JZAudioInput* in = owner;
                runOnObject(in, [in, packet] { in->sigReadyRead.emit(packet); });
            }
        }

        client->Stop();
        CloseHandle(audioEvent);
        {
            std::lock_guard<std::mutex> lk(mutex);
            running = false;
        }
    }
};

JZAudioInputWindows::JZAudioInputWindows(JZAudioInput* parent)
    : JZAudioInputImpl(parent), d(new Impl(parent))
{
}

JZAudioInputWindows::~JZAudioInputWindows()
{
    close();
}

bool JZAudioInputWindows::open(const JZAudioDeviceInfo& device)
{
    if (d->thread.joinable())
        return false;

    const JZAudioFormat fmt = m_device->format();
    if (!jzwasapi::makeWaveFormat(fmt, d->requested))
        return false;

    d->userFormat = fmt;
    d->device = device;
    d->stop = false;
    d->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    if (!d->stopEvent)
        return false;
    {
        std::lock_guard<std::mutex> lk(d->mutex);
        d->initDone = false;
        d->initOk = false;
        d->running = false;
    }

    d->thread = std::thread([this] { d->run(); });
    std::unique_lock<std::mutex> lk(d->mutex);
    d->cv.wait(lk, [this] { return d->initDone; });
    const bool ok = d->initOk;
    lk.unlock();

    if (!ok)
        close();
    return ok;
}

void JZAudioInputWindows::close()
{
    if (!d->thread.joinable())
        return;

    d->stop = true;
    if (d->stopEvent)
        SetEvent(d->stopEvent);
    d->thread.join();

    if (d->stopEvent) {
        CloseHandle(d->stopEvent);
        d->stopEvent = nullptr;
    }
    std::lock_guard<std::mutex> lk(d->mutex);
    d->running = false;
}
