#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "JZAudioOutputWindows.h"
#include "JZAudioOutput.h"
#include "JZAudioUtils.h"
#include "JZDebug.h"
#include "JZThread.h"
#include "JZAudioWasapiUtil.h"

using jzwasapi::ComPtr;

// 所有 COM 调用只在 audioThread 上发生：open() 等它初始化完，write() 只碰环形缓冲，
// close() 只发停止事件再 join —— 避免旧 waveOut 那种跨线程 close 卡死/回调死锁。
struct JZAudioOutputWindows::Impl
{
    explicit Impl(JZAudioOutput* o) : owner(o) {}

    JZAudioOutput* owner = nullptr;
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

    std::vector<char> ring;
    size_t head = 0;
    size_t count = 0;
    bool hadData = false;
    double maxPeak = 0.0;     // 诊断: 实际写进设备的最大样本幅度
    size_t totalPulled = 0;   // 诊断: 实际写进设备的字节数
    bool loggedWrite = false; // 诊断: 第一次 write() 的数据快照
    bool loggedPull = false;  // 诊断: 第一次送到设备的样本快照
    bool loggedRing = false;  // 诊断: 第一次 pull 时 ring 内容
    float writeMaxPeak = 0.0f;
    long long writeNonZero = 0;
    long long pullNonZero = 0;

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

    // 从环形缓冲取最多 bytes 字节，不够的部分由调用方补静音。
    size_t pull(char* dst, size_t bytes, bool& emptied)
    {
        std::lock_guard<std::mutex> lk(mutex);
        emptied = false;
            if (!loggedRing && count > 0) {
            const float* rf = reinterpret_cast<const float*>(ring.data());
            const float* rm = reinterpret_cast<const float*>(ring.data() + ring.size() / 2);
            jzWarning() << "[JZAudioOutputWindows] ring#1 count=" << (long long)count
                        << " head=" << (long long)head
                        << " size=" << (long long)ring.size()
                        << " r0=" << rf[0] << " r1=" << rf[1] << " r2=" << rf[2] << " r3=" << rf[3]
                        << " | mid=" << rm[0] << " " << rm[1] << " " << rm[2];
            loggedRing = true;
        }
        const size_t n = (std::min)(bytes, count);
        for (size_t i = 0; i < n; ++i)
            dst[i] = ring[(head + i) % ring.size()];
        head = (head + n) % ring.size();
        count -= n;
        if (count == 0 && hadData) {
            hadData = false;
            emptied = true;
        }
        return n;
    }

    void run()
    {
        jzwasapi::ComScope com;
        if (!com.ok()) {
            jzWarning() << "JZAudioOutputWindows: CoInitializeEx failed";
            finishInit(false);
            return;
        }

        ComPtr<IMMDevice> dev = jzwasapi::resolveDevice(device, eRender);
        if (!dev) {
            jzWarning() << "JZAudioOutputWindows: no render endpoint";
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
        jzWarning() << "[JZAudioOutputWindows] requested ch=" << (int)requested.Format.nChannels
                    << " rate=" << (long)requested.Format.nSamplesPerSec
                    << " tag=" << (int)requested.Format.wFormatTag
                    << " bits=" << (int)requested.Format.wBitsPerSample
                    << " hr=" << (long)hr;

        // 设备不接受请求的格式时退回它的 mix format，write() 里做一次转换。
        if (FAILED(hr)) {
            ComPtr<IAudioClient> probe;
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &probe)))
                probe->GetMixFormat(&mix);
            if (mix && jzwasapi::waveToFormat(*mix, streamFormat)) {
                jzWarning() << "[JZAudioOutputWindows] fallback mix ch=" << (int)mix->nChannels
                            << " rate=" << (long)mix->nSamplesPerSec
                            << " tag=" << (int)mix->wFormatTag
                            << " bits=" << (int)mix->wBitsPerSample
                            << " cbSize=" << (int)mix->cbSize
                            << " -> streamFmt=" << (int)streamFormat.sampleFormat;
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
            } else {
                jzWarning() << "[JZAudioOutputWindows] GetMixFormat unsupported (mix=" << (mix != nullptr)
                            << "), keep requested format";
            }
            if (mix)
                CoTaskMemFree(mix);
        }
        if (FAILED(hr) || !client) {
            jzWarning() << "JZAudioOutputWindows: IAudioClient::Initialize failed, hr=" << (long)hr;
            finishInit(false);
            return;
        }

        ComPtr<IAudioRenderClient> render;
        if (FAILED(client->GetService(__uuidof(IAudioRenderClient), &render)) || !render) {
            finishInit(false);
            return;
        }

        UINT32 bufferFrames = 0;
        if (FAILED(client->GetBufferSize(&bufferFrames)) || bufferFrames == 0) {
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
        size_t capacity = (size_t)bytesPerFrame * chosen.Format.nSamplesPerSec / 2;  // 最多缓冲 0.5s
        if (capacity < 8192)
            capacity = 8192;
        {
            std::lock_guard<std::mutex> lk(mutex);
            ring.assign(capacity, 0);
            head = 0;
            count = 0;
            hadData = false;
        }

        if (FAILED(client->Start())) {
            CloseHandle(audioEvent);
            finishInit(false);
            return;
        }
        jzWarning() << "[JZAudioOutputWindows] start ok: tag=" << (int)chosen.Format.wFormatTag
                    << " bits=" << (int)chosen.Format.wBitsPerSample
                    << " ch=" << (int)chosen.Format.nChannels
                    << " rate=" << (long)chosen.Format.nSamplesPerSec
                    << " blockAlign=" << (int)bytesPerFrame
                    << " bufferFrames=" << (long)bufferFrames
                    << " streamFmt=" << (int)streamFormat.sampleFormat
                    << " chFmtToStream=" << (streamFormat.sampleRate != userFormat.sampleRate
                                              || streamFormat.channelCount != userFormat.channelCount
                                              || streamFormat.sampleFormat != userFormat.sampleFormat);
        finishInit(true);

        HANDLE waits[2] = { stopEvent, audioEvent };
        while (!stop.load()) {
            const DWORD r = WaitForMultipleObjects(2, waits, FALSE, 100);
            if (r == WAIT_OBJECT_0)
                break;
            if (r != WAIT_OBJECT_0 + 1 && r != WAIT_TIMEOUT)
                break;

            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding)))
                break;
            UINT32 frames = bufferFrames - padding;
            if (frames == 0)
                continue;

            BYTE* pcm = nullptr;
            if (FAILED(render->GetBuffer(frames, &pcm)))
                break;

            bool emptied = false;
            const size_t want = (size_t)frames * bytesPerFrame;
            const size_t got = pull(reinterpret_cast<char*>(pcm), want, emptied);
            if (got < want)
                std::memset(pcm + got, 0, want - got);

            // 诊断必须在 ReleaseBuffer 之前统计: 交还设备后缓冲内容不再属于我们。
            if (got > 0 && streamFormat.sampleFormat == JZAudioFormat::Float) {
                const size_t n = got / sizeof(float);
                const float* f = reinterpret_cast<const float*>(pcm);
                for (size_t i = 0; i < n; ++i) {
                    const float a = f[i] < 0 ? -f[i] : f[i];
                    if (a > maxPeak)
                        maxPeak = a;
                    if (a > 1e-4f)
                        ++pullNonZero;
                }
                if (!loggedPull && n >= 4) {
                    jzWarning() << "[JZAudioOutputWindows] pull#1 bytes=" << (long)got
                                << " s0=" << f[0] << " s1=" << f[1] << " s2=" << f[2] << " s3=" << f[3];
                    loggedPull = true;
                }
            }
            totalPulled += got;

            if (FAILED(render->ReleaseBuffer(frames, 0)))
                break;

            if (emptied) {
                JZAudioOutput* out = owner;
                runOnObject(out, [out] { out->sigPlayFinish.emit(); });
            }
        }

        jzWarning() << "[JZAudioOutputWindows] stop: pulled=" << (long long)totalPulled
                    << " maxPeak=" << maxPeak
                    << " | writeMaxPeak=" << writeMaxPeak
                    << " writeNonZero=" << writeNonZero
                    << " pullNonZero=" << pullNonZero;
        client->Stop();
        CloseHandle(audioEvent);
        {
            std::lock_guard<std::mutex> lk(mutex);
            running = false;
        }
    }
};

JZAudioOutputWindows::JZAudioOutputWindows(JZAudioOutput* parent)
    : JZAudioOutputImpl(parent), d(new Impl(parent))
{
}

JZAudioOutputWindows::~JZAudioOutputWindows()
{
    close();
}

bool JZAudioOutputWindows::open(const JZAudioDeviceInfo& device)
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

void JZAudioOutputWindows::close()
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
    d->count = 0;
    d->head = 0;
}

void JZAudioOutputWindows::reset()
{
    std::lock_guard<std::mutex> lk(d->mutex);
    d->count = 0;
    d->head = 0;
    d->hadData = false;
}

bool JZAudioOutputWindows::write(const JZByteArray& data)
{
    if (data.isEmpty())
        return false;

    {
        std::lock_guard<std::mutex> lk(d->mutex);
        if (!d->running)
            return false;
    }

    // 格式在 open() 成功后不再变，转换放在锁外，避免重采样时挡住音频线程取数。
    JZByteArray pcm;
    if (d->userFormat.sampleRate == d->streamFormat.sampleRate &&
        d->userFormat.channelCount == d->streamFormat.channelCount &&
        d->userFormat.sampleFormat == d->streamFormat.sampleFormat) {
        pcm = data;
    } else {
        pcm = audioTrans(JZByteArrayView(data), d->userFormat, d->streamFormat);
    }

    // 诊断: 看调用方真正交进来的数据(在锁外)
    if (pcm.size() >= 32) {
        const float* f = reinterpret_cast<const float*>(pcm.constData());
        const int n = pcm.size() / 4;
        float mx = 0.0f;
        for (int i = 0; i < n; ++i) {
            const float a = f[i] < 0 ? -f[i] : f[i];
            if (a > mx)
                mx = a;
            if (a > 1e-4f)
                ++d->writeNonZero;
        }
        if (mx > d->writeMaxPeak)
            d->writeMaxPeak = mx;
        if (!d->loggedWrite) {
            jzWarning() << "[JZAudioOutputWindows] write#1 bytes=" << pcm.size()
                        << " peak=" << mx
                        << " s0=" << f[0] << " s1=" << f[1] << " s2=" << f[2] << " s3=" << f[3];
            d->loggedWrite = true;
        }
    }

    {
        std::lock_guard<std::mutex> lk(d->mutex);
        if (!d->running)
            return false;

        // 和旧后端一致的流控：满了就返回 false，不丢数据，调用方稍后重试。
        if (pcm.isEmpty() || pcm.size() > (int)(d->ring.size() - d->count))
            return false;

        for (int i = 0; i < pcm.size(); ++i) {
            d->ring[(d->head + d->count) % d->ring.size()] = pcm.constData()[i];
        }
        d->count += (size_t)pcm.size();
        d->hadData = true;
    }
    return true;
}
