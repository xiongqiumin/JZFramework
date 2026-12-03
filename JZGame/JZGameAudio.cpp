#include "JZGameAudio.h"
#include "JZGameResourceManager.h"

#include "JZAudioFormat.h"
#include "JZAudioOutput.h"
#include "JZAudioUtils.h"
#include "JZByteArray.h"
#include "JZByteArrayView.h"
#include "JZDebug.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

const int kSampleRate = 44100;       // Windows 后端只吃 8/16bit + 1/2ch
const int kChannels = 2;
const int kFramesPerBuffer = 512;    // ≈11.6ms 一块 (队列上限 4 块 ≈ 46ms 延迟)

// ---- 极简 WAV 解析 (只认 PCM 8/16/32 与 IEEE float32) ----
struct WavData
{
    const char* pcm = nullptr;
    int size = 0;
    JZAudioFormat format;
};

bool parseWav(const std::string& bytes, WavData& out)
{
    if (bytes.size() < 44)
        return false;
    const char* p = bytes.data();
    if (std::memcmp(p, "RIFF", 4) != 0 || std::memcmp(p + 8, "WAVE", 4) != 0)
        return false;

    int channels = 0, rate = 0, bits = 0, tag = 0;
    const char* data = nullptr;
    int dataSize = 0;

    size_t pos = 12;
    while (pos + 8 <= bytes.size()) {
        const char* id = p + pos;
        uint32_t sz = 0;
        std::memcpy(&sz, p + pos + 4, 4);
        const size_t body = pos + 8;
        if (body > bytes.size())
            break;
        if (body + sz > bytes.size())     // 有些文件 data 长度字段不准, 按实际剩余截断
            sz = (uint32_t)(bytes.size() - body);

        if (std::memcmp(id, "fmt ", 4) == 0 && sz >= 16) {
            uint16_t fmtTag = 0, ch = 0, bps = 0;
            uint32_t sr = 0;
            std::memcpy(&fmtTag, p + body, 2);
            std::memcpy(&ch, p + body + 2, 2);
            std::memcpy(&sr, p + body + 4, 4);
            std::memcpy(&bps, p + body + 14, 2);
            tag = fmtTag;
            channels = ch;
            rate = (int)sr;
            bits = bps;
        } else if (std::memcmp(id, "data", 4) == 0) {
            data = p + body;
            dataSize = (int)sz;
        }
        pos = body + sz + (sz & 1);       // 块按偶数字节对齐
    }

    if (!data || dataSize <= 0 || channels <= 0 || rate <= 0 || channels > 2)
        return false;

    JZAudioFormat f;
    f.channelCount = channels;
    f.sampleRate = rate;
    if (tag == 3 && bits == 32)
        f.sampleFormat = JZAudioFormat::Float;
    else if (tag == 1 && bits == 8)
        f.sampleFormat = JZAudioFormat::UInt8;
    else if (tag == 1 && bits == 16)
        f.sampleFormat = JZAudioFormat::Int16;
    else if (tag == 1 && bits == 32)
        f.sampleFormat = JZAudioFormat::Int32;
    else
        return false;                     // 24bit / ADPCM / MP3-in-WAV 等不支持

    out.pcm = data;
    out.size = dataSize;
    out.format = f;
    return true;
}

float clamp01(float v)
{
    if (!(v > 0.0f))
        return 0.0f;
    return v > 1.0f ? 1.0f : v;
}

} // namespace

// ============================================================================
// Impl
// ============================================================================
struct JZGameAudio::Impl
{
    struct Clip
    {
        std::vector<int16_t> pcm;   // 设备格式: 交错 stereo int16
        int frames = 0;
    };

    struct Voice
    {
        int id = 0;
        std::shared_ptr<Clip> clip;
        int pos = 0;                // 当前帧
        float volume = 1.0f;        // 当前音量 (淡变时朝 target 走)
        float target = 1.0f;
        float step = 0.0f;          // 每帧音量增量; 0 = 不淡变
        bool loop = false;
        bool music = false;
        bool dying = false;         // 淡出结束就移除
    };

    JZAudioOutput* output = nullptr;    // 懒创建: 单例可以先于 JZApplication 存在
    std::atomic<bool> ready{false};     // play() 可能在别的线程读, shutdown() 在主线程写
    std::atomic<bool> running{false};
    std::thread thread;

    mutable std::mutex mutex;
    std::vector<Voice> voices;
    std::map<std::string, std::shared_ptr<Clip>> clips;
    std::vector<float> acc;             // 混音累加缓冲 (复用)
    int nextId = 1;

    float master = 1.0f;
    float sound = 1.0f;
    float music = 1.0f;

    std::string musicPath;
    int musicVoice = 0;

    std::shared_ptr<Clip> loadClip(const std::string& file);
    int  startVoice(const std::string& file, float volume, bool loop, bool isMusic, int fadeMs);
    void mix(int frames, std::vector<int16_t>& out);   // 调用方持锁
    void run();
};

std::shared_ptr<JZGameAudio::Impl::Clip> JZGameAudio::Impl::loadClip(const std::string& file)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = clips.find(file);
        if (it != clips.end())
            return it->second;
    }

    std::string bytes;
    if (!JZGameResourceManager::instance()->readFile(file, bytes)) {
        jzWarning() << "JZGameAudio: cannot open" << file;
        return nullptr;
    }

    WavData wav;
    if (!parseWav(bytes, wav)) {
        jzWarning() << "JZGameAudio: unsupported wav" << file;
        return nullptr;
    }

    JZAudioFormat dst;
    dst.channelCount = kChannels;
    dst.sampleRate = kSampleRate;
    dst.sampleFormat = JZAudioFormat::Int16;

    // 采样格式/采样率/声道一次转到位 (单声道会复制成双声道)
    JZByteArray conv = audioTrans(JZByteArrayView(wav.pcm, wav.size), wav.format, dst);
    const int totalSamples = conv.size() / (int)sizeof(int16_t);
    if (totalSamples <= 0)
        return nullptr;

    auto clip = std::make_shared<Clip>();
    clip->frames = totalSamples / kChannels;
    if (clip->frames <= 0)
        return nullptr;
    clip->pcm.resize((size_t)clip->frames * kChannels);
    std::memcpy(clip->pcm.data(), conv.constData(), clip->pcm.size() * sizeof(int16_t));

    std::lock_guard<std::mutex> lock(mutex);
    clips[file] = clip;
    return clip;
}

int JZGameAudio::Impl::startVoice(const std::string& file, float volume, bool loop,
                                  bool isMusic, int fadeMs)
{
    if (!ready)
        return 0;

    std::shared_ptr<Clip> clip = loadClip(file);   // 解码是慢操作, 放在锁外
    if (!clip)
        return 0;

    volume = clamp01(volume);

    std::lock_guard<std::mutex> lock(mutex);
    Voice v;
    v.id = nextId++;
    v.clip = clip;
    v.loop = loop;
    v.music = isMusic;
    v.target = volume;
    if (fadeMs > 0) {
        v.volume = 0.0f;
        v.step = volume / std::max(1.0f, (float)fadeMs * kSampleRate / 1000.0f);
    } else {
        v.volume = volume;
    }
    voices.push_back(v);

    if (isMusic) {
        musicVoice = v.id;
        musicPath = file;
    }
    return v.id;
}

void JZGameAudio::Impl::mix(int frames, std::vector<int16_t>& out)
{
    const size_t n = (size_t)frames * kChannels;
    if (acc.size() < n)
        acc.assign(n, 0.0f);
    else
        std::fill(acc.begin(), acc.begin() + (std::ptrdiff_t)n, 0.0f);

    for (auto it = voices.begin(); it != voices.end();) {
        Voice& v = *it;
        if (!v.clip || v.clip->frames <= 0) {
            it = voices.erase(it);
            continue;
        }
        if (v.dying && v.volume <= 0.0001f) {
            const int id = v.id;
            it = voices.erase(it);
            if (id == musicVoice) {
                musicVoice = 0;
                musicPath.clear();
            }
            continue;
        }

        const float groupGain = (v.music ? music : sound) * master;
        bool finished = false;
        for (int i = 0; i < frames; ++i) {
            if (v.pos >= v.clip->frames) {
                if (v.loop)
                    v.pos = 0;
                else {
                    finished = true;
                    break;
                }
            }
            if (v.step != 0.0f) {
                v.volume += v.step;
                if ((v.step > 0.0f && v.volume >= v.target) ||
                    (v.step < 0.0f && v.volume <= v.target)) {
                    v.volume = v.target;
                    v.step = 0.0f;
                }
            }
            const float g = v.volume * groupGain;
            if (g != 0.0f) {
                const size_t s = (size_t)v.pos * kChannels;
                acc[(size_t)i * kChannels + 0] += v.clip->pcm[s + 0] / 32768.0f * g;
                acc[(size_t)i * kChannels + 1] += v.clip->pcm[s + 1] / 32768.0f * g;
            }
            v.pos++;
        }

        if (finished) {
            const int id = v.id;
            it = voices.erase(it);
            if (id == musicVoice) {
                musicVoice = 0;
                musicPath.clear();
            }
            continue;
        }
        ++it;
    }

    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
        float s = acc[i];
        s = s > 1.0f ? 1.0f : (s < -1.0f ? -1.0f : s);
        out[i] = (int16_t)std::lround(s * 32767.0f);
    }
}

void JZGameAudio::Impl::run()
{
    std::vector<int16_t> buf(kFramesPerBuffer * kChannels, 0);
    while (running.load()) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            mix(kFramesPerBuffer, buf);
        }
        if (!running.load())
            break;

        const JZByteArray chunk((const char*)buf.data(), (int)(buf.size() * sizeof(int16_t)));
        // 队列满(4 块)就退避重试: 不丢数据, 也不阻塞在设备上
        while (running.load()) {
            if (output && output->write(chunk))
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
}

// ============================================================================
// JZGameAudio
// ============================================================================
JZGameAudio* JZGameAudio::instance()
{
    static JZGameAudio* inst = new JZGameAudio();
    return inst;
}

JZGameAudio::JZGameAudio()
    : d(new Impl())
{
}

JZGameAudio::~JZGameAudio()
{
    shutdown();
    delete d;
}

bool JZGameAudio::init()
{
    if (d->ready)
        return true;

    if (!d->output)
        d->output = new JZAudioOutput();   // 需要先有 JZApplication (平台驱动在 JZDriver::init 里注册)

    JZAudioFormat fmt;
    fmt.channelCount = kChannels;
    fmt.sampleRate = kSampleRate;
    fmt.sampleFormat = JZAudioFormat::Int16;
    d->output->setFormat(fmt);

    if (!d->output->open()) {
        jzWarning() << "JZGameAudio: cannot open audio output";
        delete d->output;
        d->output = nullptr;
        return false;
    }

    d->ready = true;
    d->running = true;
    d->thread = std::thread([this]() { d->run(); });
    return true;
}

void JZGameAudio::shutdown()
{
    if (!d)
        return;
    d->running = false;
    if (d->thread.joinable())
        d->thread.join();

    if (d->output) {
        d->output->close();
        delete d->output;
        d->output = nullptr;
    }

    std::lock_guard<std::mutex> lock(d->mutex);
    d->voices.clear();
    d->clips.clear();
    d->musicVoice = 0;
    d->musicPath.clear();
    d->ready = false;
}

bool JZGameAudio::isReady() const
{
    return d->ready;
}

// ---- 音量 ----
void JZGameAudio::setMasterVolume(float v)
{
    std::lock_guard<std::mutex> lock(d->mutex);
    d->master = clamp01(v);
}

float JZGameAudio::masterVolume() const
{
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->master;
}

void JZGameAudio::setSoundVolume(float v)
{
    std::lock_guard<std::mutex> lock(d->mutex);
    d->sound = clamp01(v);
}

float JZGameAudio::soundVolume() const
{
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->sound;
}

void JZGameAudio::setMusicVolume(float v)
{
    std::lock_guard<std::mutex> lock(d->mutex);
    d->music = clamp01(v);
}

float JZGameAudio::musicVolume() const
{
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->music;
}

// ---- 音效 ----
int JZGameAudio::play(const std::string& file, float volume, bool loop, int fadeMs)
{
    return d->startVoice(file, volume, loop, false, fadeMs);
}

void JZGameAudio::stop(int voice, int fadeMs)
{
    if (voice <= 0)
        return;
    std::lock_guard<std::mutex> lock(d->mutex);
    for (auto& v : d->voices) {
        if (v.id != voice)
            continue;
        v.dying = true;
        v.target = 0.0f;
        if (fadeMs <= 0) {
            v.volume = 0.0f;
            v.step = 0.0f;
        } else {
            v.step = -v.volume / std::max(1.0f, (float)fadeMs * kSampleRate / 1000.0f);
        }
        break;
    }
}

void JZGameAudio::stopAllSounds(int fadeMs)
{
    std::lock_guard<std::mutex> lock(d->mutex);
    for (auto& v : d->voices) {
        if (v.music)
            continue;
        v.dying = true;
        v.target = 0.0f;
        if (fadeMs <= 0) {
            v.volume = 0.0f;
            v.step = 0.0f;
        } else {
            v.step = -v.volume / std::max(1.0f, (float)fadeMs * kSampleRate / 1000.0f);
        }
    }
}

bool JZGameAudio::isPlaying(int voice) const
{
    if (voice <= 0)
        return false;
    std::lock_guard<std::mutex> lock(d->mutex);
    for (const auto& v : d->voices) {
        if (v.id == voice && !v.dying)
            return true;
    }
    return false;
}

int JZGameAudio::activeVoices() const
{
    std::lock_guard<std::mutex> lock(d->mutex);
    int n = 0;
    for (const auto& v : d->voices) {
        if (!v.music && !v.dying)
            ++n;
    }
    return n;
}

// ---- BGM ----
bool JZGameAudio::playMusic(const std::string& file, bool loop, int fadeMs)
{
    if (!d->ready)
        return false;

    // 旧曲先淡出 (保留 musicVoice 指向新曲之前先把旧的置 dying)
    {
        std::lock_guard<std::mutex> lock(d->mutex);
        for (auto& v : d->voices) {
            if (!v.music || v.dying)
                continue;
            v.dying = true;
            v.target = 0.0f;
            if (fadeMs <= 0) {
                v.volume = 0.0f;
                v.step = 0.0f;
            } else {
                v.step = -v.volume / std::max(1.0f, (float)fadeMs * kSampleRate / 1000.0f);
            }
        }
        d->musicVoice = 0;
        d->musicPath.clear();
    }

    return d->startVoice(file, 1.0f, loop, true, fadeMs) != 0;
}

void JZGameAudio::stopMusic(int fadeMs)
{
    std::lock_guard<std::mutex> lock(d->mutex);
    for (auto& v : d->voices) {
        if (!v.music)
            continue;
        v.dying = true;
        v.target = 0.0f;
        if (fadeMs <= 0) {
            v.volume = 0.0f;
            v.step = 0.0f;
        } else {
            v.step = -v.volume / std::max(1.0f, (float)fadeMs * kSampleRate / 1000.0f);
        }
    }
    d->musicVoice = 0;
    d->musicPath.clear();
}

bool JZGameAudio::musicPlaying() const
{
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->musicVoice != 0;
}

std::string JZGameAudio::musicFile() const
{
    std::lock_guard<std::mutex> lock(d->mutex);
    return d->musicPath;
}

// ---- 资源定位 ----
void JZGameAudio::setBaseDir(const std::string& dir)
{
    JZGameResourceManager::instance()->setBaseDir(dir);
}

void JZGameAudio::addSearchPath(const std::string& dir)
{
    JZGameResourceManager::instance()->addSearchPath(dir);
}

void JZGameAudio::clear()
{
    std::lock_guard<std::mutex> lock(d->mutex);
    d->voices.clear();
    d->clips.clear();
    d->musicVoice = 0;
    d->musicPath.clear();
}
