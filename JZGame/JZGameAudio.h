#ifndef JZ_GAME_AUDIO_H_
#define JZ_GAME_AUDIO_H_
#pragma once

#include "JZGameGlobal.h"

#include <string>

// ============================================================================
// JZGameAudio: 游戏音频 (音效 + BGM) 的最小实现。
//
// 底层是 JZAudio 的裸 PCM 输出 (JZAudioOutput::write + audioTrans 做采样格式/
// 采样率/声道的转换), 所以这一层只补游戏需要的东西: 混音、多实例、BGM、淡入淡出。
//
// 结构:
//   * 设备固定 44100Hz / 2ch / Int16 (Windows 后端只支持 8/16bit + 1/2ch);
//   * **一个混音线程**: 每块 512 帧(≈11.6ms)混一块, 写不进设备就退避重试(不丢数据),
//     ⇒ 游戏逻辑卡顿不会让音频断续, 也不需要每帧调 update();
//   * 音源只支持 **WAV** (PCM 8/16/32 或 IEEE float32), 解码后常驻内存:
//     一首 3 分钟 44.1k stereo ≈ 30MB, 长 BGM 要留意 (流式播放属后续);
//   * 音量 = master * (sound|music), 线性 0..1; stop/换曲支持 ms 级淡出。
//
// 线程安全: play/stop/音量可在任意线程调用 (内部加锁); init()/shutdown() 请在主线程。
//
// 用法:
//   auto* audio = JZGameAudio::instance();
//   audio->init();                              // 设备打不开会返回 false, 之后 play 全是空操作
//   audio->play("boom.wav", 0.8f);               // 音效
//   audio->playMusic("bgm.wav", true);           // BGM (同一时刻一首)
//   audio->shutdown();                          // 退出前
// ============================================================================
class JZGAME_API JZGameAudio
{
public:
    static JZGameAudio* instance();

    // ---- 生命周期 (主线程) ----
    bool init();          // 打开设备 + 起混音线程; 重复调用无副作用
    void shutdown();      // 停线程 + 关设备
    bool isReady() const;

    // ---- 音量 (0..1; 实际增益 = master * 分组音量) ----
    void  setMasterVolume(float v);
    float masterVolume() const;
    void  setSoundVolume(float v);
    float soundVolume() const;
    void  setMusicVolume(float v);
    float musicVolume() const;

    // ---- 音效 ----
    // 返回 voice id (>0 表示在播), 0 = 失败 (未 init / 文件不存在 / 解码失败)。
    // fadeMs > 0 时淡入 (循环层用 play(...true, fadeMs) 叠加, 退出时 stop(voice, fadeMs) 淡出)。
    int  play(const std::string& file, float volume = 1.0f, bool loop = false, int fadeMs = 0);
    void stop(int voice, int fadeMs = 0);
    void stopAllSounds(int fadeMs = 0);
    bool isPlaying(int voice) const;
    int  activeVoices() const;      // 正在播的音效数 (不含 BGM)

    // ---- BGM (同一时刻只有一首; 再调用会换曲, 旧曲按 fadeMs 淡出) ----
    bool playMusic(const std::string& file, bool loop = true, int fadeMs = 0);
    void stopMusic(int fadeMs = 0);
    bool musicPlaying() const;
    std::string musicFile() const;   // 返回值: 混音线程会改路径, 不能借出内部引用

    // ---- 资源定位 ----
    // 和 JZGameResourceManager 同一套规则: JZResources 打包资源 -> addSearchPath 列表 -> baseDir。
    void setBaseDir(const std::string& dir);
    void addSearchPath(const std::string& dir);

    // 停掉所有声音并释放已解码的 PCM (设备保持打开)
    void clear();

private:
    JZGameAudio();
    ~JZGameAudio();
    JZ_DISABLE_COPY(JZGameAudio)

    struct Impl;
    Impl* d = nullptr;
};

#endif // !JZ_GAME_AUDIO_H_
