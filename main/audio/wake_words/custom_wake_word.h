#ifndef CUSTOM_WAKE_WORD_H
#define CUSTOM_WAKE_WORD_H

#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_mn_iface.h>
#include <esp_mn_models.h>
#include <model_path.h>

#include <deque>
#include <string>
#include <vector>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <atomic>

#include "audio_codec.h"
#include "wake_word.h"
#include "wake_net.h"
#include "wake_word_audio_cache.h"

class CustomWakeWord : public WakeWord {
public:
    CustomWakeWord();
    ~CustomWakeWord();

    bool Initialize(AudioCodec* codec, srmodel_list_t* models_list);
    void Feed(const std::vector<int16_t>& data);
    void FeedMono(const int16_t* data, size_t samples);
    void OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback);
    void Start();
    void Stop();
    size_t GetFeedSize();
    void EncodeWakeWordData();
    bool GetWakeWordOpus(std::vector<uint8_t>& opus);
    const std::string& GetLastDetectedWakeWord() const { return last_detected_wake_word_; }
    std::vector<std::string> GetWakeWords() const override;

private:
    struct Command {
        std::string command;
        std::string text;
        std::string action;
    };

    // multinet 相关成员变量
    esp_mn_iface_t* multinet_ = nullptr;
    model_iface_data_t* multinet_model_data_ = nullptr;
    srmodel_list_t *models_ = nullptr;
    bool owns_models_ = false;
    char* mn_name_ = nullptr;
    std::string language_ = "cn";
    int duration_ = 3000;
    float threshold_ = 0.2;
    std::deque<Command> commands_;
 
    std::function<void(const std::string& wake_word)> wake_word_detected_callback_;
    AudioCodec* codec_ = nullptr;
    std::string last_detected_wake_word_;
    std::atomic<bool> running_ = false;
    std::vector<int16_t> input_buffer_;
    std::mutex input_buffer_mutex_;

    TaskHandle_t wake_word_encode_task_ = nullptr;
    StaticTask_t* wake_word_encode_task_buffer_ = nullptr;
    StackType_t* wake_word_encode_task_stack_ = nullptr;
    WakeWordAudioCache wake_word_audio_cache_;
    std::deque<std::vector<uint8_t>> wake_word_opus_;
    std::mutex wake_word_mutex_;
    std::condition_variable wake_word_cv_;

    // Recent input peak, used to bring quiet speech up to the level MultiNet expects.
    int input_peak_ = 0;
    int window_peak_ = 0;

    // Diagnostics, logged every 5 s: is detection running, and does it keep up?
    int64_t stats_since_us_ = 0;
    int64_t detect_total_us_ = 0;
    int64_t detect_max_us_ = 0;
    int stats_chunks_ = 0;
    int stats_peak_ = 0;

    // The last blocks before the current one, already normalized.
    static constexpr int kLeadInChunks = 8;  // about 0.25 s
    std::vector<int16_t> lead_in_;
    float noise_level_ = 0;
    int quiet_chunks_ = 0;
    static constexpr int kKeepWindowChunks = 94;  // about 3 s
    static constexpr int kNameChunks = 63;        // about 2 s
    int window_chunks_ = 0;       // since matching last started afresh
    int chunks_since_start_ = 0;  // since speech last started

    // The network trained for one name. When there is one, MultiNet is not loaded at all.
    WakeNet net_;
    std::vector<uint8_t> net_model_;
    uint32_t net_revision_ = 0;
    float net_best_ = 0;  // highest score since the last report
    Loudness loudness_;
    bool too_quiet_ = false;  // the current sound was already reported as not loud enough
    int net_steps_ = 0;
    bool LoadNet();
    void FeedNet();

    bool SpeechStarts(const int16_t* data, int samples);
    void NormalizeLevel(int16_t* data, int samples);
    void FeedSamples(const int16_t* data, size_t samples, bool mono);
    void ParseWakenetModelConfig();
};

#endif
