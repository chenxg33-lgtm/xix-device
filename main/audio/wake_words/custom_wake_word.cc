#include "custom_wake_word.h"
#include "audio_service.h"
#include "system_info.h"
#include "assets.h"
#include "wake_model_store.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_mn_iface.h>
#include <esp_mn_models.h>
#include <esp_mn_speech_commands.h>
#include <cJSON.h>
#include <algorithm>
#include <cstdlib>

#define TAG "CustomWakeWord"

CustomWakeWord::CustomWakeWord()
    : wake_word_opus_() {
}

CustomWakeWord::~CustomWakeWord() {
    if (multinet_model_data_ != nullptr && multinet_ != nullptr) {
        multinet_->destroy(multinet_model_data_);
        multinet_model_data_ = nullptr;
    }

    if (wake_word_encode_task_stack_ != nullptr) {
        heap_caps_free(wake_word_encode_task_stack_);
    }

    if (wake_word_encode_task_buffer_ != nullptr) {
        heap_caps_free(wake_word_encode_task_buffer_);
    }

    if (owns_models_ && models_ != nullptr) {
        esp_srmodel_deinit(models_);
    }
}

void CustomWakeWord::ParseWakenetModelConfig() {
    // Read index.json
    auto& assets = Assets::GetInstance();
    void* ptr = nullptr;
    size_t size = 0;
    if (!assets.GetAssetData("index.json", ptr, size)) {
        ESP_LOGE(TAG, "Failed to read index.json");
        return;
    }
    cJSON* root = cJSON_ParseWithLength(static_cast<char*>(ptr), size);
    if (root == nullptr) {
        ESP_LOGE(TAG, "Failed to parse index.json");
        return;
    }
    cJSON* multinet_model = cJSON_GetObjectItem(root, "multinet_model");
    if (cJSON_IsObject(multinet_model)) {
        cJSON* language = cJSON_GetObjectItem(multinet_model, "language");
        cJSON* duration = cJSON_GetObjectItem(multinet_model, "duration");
        cJSON* threshold = cJSON_GetObjectItem(multinet_model, "threshold");
        cJSON* commands = cJSON_GetObjectItem(multinet_model, "commands");
        if (cJSON_IsString(language)) {
            language_ = language->valuestring;
        }
        if (cJSON_IsNumber(duration)) {
            duration_ = duration->valueint;
        }
        if (cJSON_IsNumber(threshold)) {
            threshold_ = threshold->valuedouble;
        }
        if (cJSON_IsArray(commands)) {
            for (int i = 0; i < cJSON_GetArraySize(commands); i++) {
                cJSON* command = cJSON_GetArrayItem(commands, i);
                if (cJSON_IsObject(command)) {
                    cJSON* command_name = cJSON_GetObjectItem(command, "command");
                    cJSON* text = cJSON_GetObjectItem(command, "text");
                    cJSON* action = cJSON_GetObjectItem(command, "action");
                    if (cJSON_IsString(command_name) && cJSON_IsString(text) && cJSON_IsString(action)) {
                        commands_.push_back({command_name->valuestring, text->valuestring, action->valuestring});
                        ESP_LOGI(TAG, "Command: %s, Text: %s, Action: %s", command_name->valuestring, text->valuestring, action->valuestring);
                    }
                }
            }
        }
    }
    cJSON_Delete(root);
}


bool CustomWakeWord::Initialize(AudioCodec* codec, srmodel_list_t* models_list) {
    codec_ = codec;
    commands_.clear();

    if (models_list == nullptr) {
        language_ = "cn";
        models_ = esp_srmodel_init("model");
        owns_models_ = models_ != nullptr;
#ifdef CONFIG_CUSTOM_WAKE_WORD
        threshold_ = CONFIG_CUSTOM_WAKE_WORD_THRESHOLD / 100.0f;
        commands_.push_back({CONFIG_CUSTOM_WAKE_WORD, CONFIG_CUSTOM_WAKE_WORD_DISPLAY, "wake"});
#endif
    } else {
        models_ = models_list;
        ParseWakenetModelConfig();
    }

    if (LoadNet()) {
#if CONFIG_SEND_WAKE_WORD_DATA
        wake_word_audio_cache_.Initialize(16000 * 2);
#endif
        return true;
    }

    if (models_ == nullptr || models_->num == -1) {
        ESP_LOGE(TAG, "Failed to initialize wakenet model");
        return false;
    }

    // 初始化 multinet (命令词识别)
    mn_name_ = esp_srmodel_filter(models_, ESP_MN_PREFIX, language_.c_str());
    if (mn_name_ == nullptr) {
        ESP_LOGW(TAG, "Language '%s' multinet not found, falling back to any multinet model", language_.c_str());
        mn_name_ = esp_srmodel_filter(models_, ESP_MN_PREFIX, NULL);
    }
    if (mn_name_ == nullptr) {
        ESP_LOGE(TAG, "Failed to initialize multinet, mn_name is nullptr");
        ESP_LOGI(TAG, "Please refer to https://pcn7cs20v8cr.feishu.cn/wiki/CpQjwQsCJiQSWSkYEvrcxcbVnwh to add custom wake word");
        return false;
    }

    multinet_ = esp_mn_handle_from_name(mn_name_);
    multinet_model_data_ = multinet_->create(mn_name_, duration_);
    multinet_->set_det_threshold(multinet_model_data_, threshold_);
    input_buffer_.reserve(multinet_->get_samp_chunksize(multinet_model_data_));
    esp_mn_commands_clear();
    for (int i = 0; i < commands_.size(); i++) {
        esp_mn_commands_add(i + 1, commands_[i].command.c_str());
    }
    esp_mn_commands_update();
    
    multinet_->print_active_speech_commands(multinet_model_data_);
#if CONFIG_SEND_WAKE_WORD_DATA
    if (!wake_word_audio_cache_.Initialize(16000 * 2)) {
        ESP_LOGW(TAG, "Wake-word audio upload disabled: PSRAM cache allocation failed");
    }
#endif
    return true;
}

void CustomWakeWord::OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = callback;
}

std::vector<std::string> CustomWakeWord::GetWakeWords() const {
    std::vector<std::string> words;
    if (multinet_model_data_ == nullptr && !net_.loaded()) {
        return words;
    }
    for (const auto& command : commands_) {
        if (command.action == "wake" && !command.text.empty()) {
            words.push_back(command.text);
        }
    }
    return words;
}

bool CustomWakeWord::LoadNet() {
    auto& store = WakeModelStore::GetInstance();
    net_revision_ = store.revision();
    auto model = store.Load();
    // The network points into the model, so the old one goes first.
    net_ = WakeNet();
    net_model_ = std::move(model);
    return !net_model_.empty() && net_.Load(net_model_.data(), net_model_.size());
}

// Uses up the input in whole frames. The input lock must be held.
void CustomWakeWord::FeedNet() {
    if (net_revision_ != WakeModelStore::GetInstance().revision()) {
        LoadNet();
    }
    size_t at = 0;
    for (; running_ && at + WakeNet::kHop <= input_buffer_.size(); at += WakeNet::kHop) {
#if CONFIG_SEND_WAKE_WORD_DATA
        wake_word_audio_cache_.Store(&input_buffer_[at], WakeNet::kHop);
#endif
        loudness_.Feed(&input_buffer_[at]);
        float score;
        if (!net_.Feed(&input_buffer_[at], &score)) {
            continue;
        }
        net_best_ = std::max(net_best_, score);
        if (++net_steps_ >= 250) {  // 10 s
            // Tells names that were nearly recognized from sounds that were nothing like one.
            if (net_best_ > 0) {
                ESP_LOGI(TAG, "Closest sound in 10 s: %.1f of %.1f", net_best_, net_.threshold());
            }
            net_best_ = net_steps_ = 0;
        }
        if (score > net_.threshold()) {
            const auto levels = loudness_.Measure();
            if (!Loudness::Called(levels)) {
                if (!too_quiet_) {
                    ESP_LOGI(TAG, "Like the wake word, score %.1f, but too quiet: level %.0f, room %.0f",
                             score, levels.sound, levels.room);
                }
                too_quiet_ = true;
                continue;
            }
            ESP_LOGI(TAG, "Wake word heard, score %.1f of %.1f, level %.0f, room %.0f", score,
                     net_.threshold(), levels.sound, levels.room);
            running_ = false;
            net_best_ = net_steps_ = 0;
            last_detected_wake_word_ = commands_.empty() ? "" : commands_.back().text;
            if (wake_word_detected_callback_) {
                wake_word_detected_callback_(last_detected_wake_word_);
            }
        } else {
            too_quiet_ = false;
        }
    }
    if (running_) {
        input_buffer_.erase(input_buffer_.begin(), input_buffer_.begin() + at);
    } else {
        input_buffer_.clear();
    }
}

void CustomWakeWord::Start() {
    running_ = true;
}

void CustomWakeWord::Stop() {
    running_ = false;

    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    input_buffer_.clear();
    lead_in_.clear();
    window_chunks_ = 0;
    net_.Reset();
}

void CustomWakeWord::Feed(const std::vector<int16_t>& data) {
    FeedSamples(data.data(), data.size(), false);
}

void CustomWakeWord::FeedMono(const int16_t* data, size_t samples) {
    FeedSamples(data, samples, true);
}

// True for the first block of speech after a pause.
bool CustomWakeWord::SpeechStarts(const int16_t* data, int samples) {
    constexpr int kPauseChunks = 12;  // about 0.4 s
    int64_t sum = 0;
    for (int i = 0; i < samples; i++) {
        sum += std::abs(static_cast<int>(data[i]));
    }
    const float level = static_cast<float>(sum) / samples;
    // Follows the quietest moments, and slowly gives in to lasting noise.
    noise_level_ += (level - noise_level_) * (level < noise_level_ ? 0.3f : 0.01f);
    if (level < std::max(noise_level_ * 3.0f, 120.0f)) {
        quiet_chunks_ = std::min(quiet_chunks_ + 1, kPauseChunks);
        return false;
    }
    const bool starts = quiet_chunks_ >= kPauseChunks;
    quiet_chunks_ = 0;
    if (!starts) {
        return false;
    }
    // A match comes up to 3 s after the name. Small noises must not throw it away before that:
    // the current window still has room for a name that started in its first half.
    const bool room = window_chunks_ < kKeepWindowChunks;
    const bool pending = chunks_since_start_ < kNameChunks;
    chunks_since_start_ = 0;
    return !room && !pending;
}

void CustomWakeWord::NormalizeLevel(int16_t* data, int samples) {
    constexpr int kTargetPeak = 12000;
    constexpr int kMaxGain = 8;
    int peak = 0;
    for (int i = 0; i < samples; i++) {
        peak = std::max(peak, std::abs(static_cast<int>(data[i])));
    }
    window_peak_ = std::max(window_peak_, peak);
    stats_peak_ = std::max(stats_peak_, peak);
    // Rises at once and falls slowly (about 2 s), so the gain stays steady within a phrase.
    input_peak_ = std::max(peak, input_peak_ - input_peak_ / 64);
    const float gain =
        std::clamp(static_cast<float>(kTargetPeak) / std::max(input_peak_, 1), 1.0f, static_cast<float>(kMaxGain));
    for (int i = 0; i < samples; i++) {
        data[i] = static_cast<int16_t>(data[i] * gain);
    }
}

void CustomWakeWord::FeedSamples(const int16_t* data, size_t samples, bool mono) {
    if ((multinet_model_data_ == nullptr && !net_.loaded()) || data == nullptr || samples == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    // Check running state inside lock to avoid TOCTOU race with Stop()
    if (!running_) {
        return;
    }

    // If input channels is 2, we need to fetch the left channel data
    if (!mono && codec_->input_channels() > 1) {
        for (size_t i = 0; i < samples; i += codec_->input_channels()) {
            input_buffer_.push_back(data[i]);
        }
    } else {
        input_buffer_.insert(input_buffer_.end(), data, data + samples);
    }
    
    if (net_.loaded()) {
        FeedNet();
        return;
    }

    int chunksize = multinet_->get_samp_chunksize(multinet_model_data_);
    while (input_buffer_.size() >= chunksize) {
#if CONFIG_SEND_WAKE_WORD_DATA
        wake_word_audio_cache_.Store(input_buffer_.data(), chunksize);
#endif

        if (SpeechStarts(input_buffer_.data(), chunksize)) {
            // Matching works in fixed windows, and a name cut in two by the end of one is missed.
            // Starting a window where speech starts, a little early, keeps the name whole.
            ESP_LOGI(TAG, "Speech starts, noise %d", static_cast<int>(noise_level_));
            window_chunks_ = 0;
            multinet_->clean(multinet_model_data_);
            for (size_t at = 0; at + chunksize <= lead_in_.size(); at += chunksize) {
                multinet_->detect(multinet_model_data_, lead_in_.data() + at);
            }
        }
        ++window_chunks_;
        ++chunks_since_start_;
        NormalizeLevel(input_buffer_.data(), chunksize);
        lead_in_.insert(lead_in_.end(), input_buffer_.begin(), input_buffer_.begin() + chunksize);
        if (lead_in_.size() > static_cast<size_t>(kLeadInChunks * chunksize)) {
            lead_in_.erase(lead_in_.begin(), lead_in_.begin() + chunksize);
        }
        const int64_t detect_start_us = esp_timer_get_time();
        esp_mn_state_t mn_state = multinet_->detect(multinet_model_data_, input_buffer_.data());
        const int64_t now_us = esp_timer_get_time();
        detect_total_us_ += now_us - detect_start_us;
        detect_max_us_ = std::max(detect_max_us_, now_us - detect_start_us);
        ++stats_chunks_;
        if (now_us - stats_since_us_ >= 5 * 1000 * 1000) {
            ESP_LOGI(TAG, "diag: chunks=%d x %d samples in %d ms, peak=%d gain_peak=%d, detect avg=%d max=%d us, state=%d",
                     stats_chunks_, chunksize, static_cast<int>((now_us - stats_since_us_) / 1000), stats_peak_,
                     input_peak_, static_cast<int>(detect_total_us_ / stats_chunks_),
                     static_cast<int>(detect_max_us_), static_cast<int>(mn_state));
            stats_since_us_ = now_us;
            detect_total_us_ = detect_max_us_ = 0;
            stats_chunks_ = stats_peak_ = 0;
        }
        
        if (mn_state == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *mn_result = multinet_->get_results(multinet_model_data_);
            for (int i = 0; i < mn_result->num && running_; i++) {
                ESP_LOGI(TAG, "Custom wake word detected: command_id=%d, string=%s, prob=%f", 
                        mn_result->command_id[i], mn_result->string, mn_result->prob[i]);
                auto& command = commands_[mn_result->command_id[i] - 1];
                if (command.action == "wake") {
                    last_detected_wake_word_ = command.text;
                    running_ = false;
                    input_buffer_.clear();
                    
                    if (wake_word_detected_callback_) {
                        wake_word_detected_callback_(last_detected_wake_word_);
                    }
                }
            }
            multinet_->clean(multinet_model_data_);
            window_peak_ = 0;
            window_chunks_ = 0;
        } else if (mn_state == ESP_MN_STATE_TIMEOUT) {
            // Tells "did not hear" from "heard but did not match" when tuning the threshold.
            if (window_peak_ >= 800) {
                const esp_mn_results_t* heard = multinet_->get_results(multinet_model_data_);
                ESP_LOGI(TAG, "No wake word in window, input peak %d, heard=\"%s\" raw=\"%s\" num=%d prob=%f", window_peak_,
                         heard->string, heard->raw_string, heard->num, heard->num > 0 ? heard->prob[0] : 0.0f);
            }
            window_peak_ = 0;
            multinet_->clean(multinet_model_data_);
            window_chunks_ = 0;
        }
        
        if (!running_) {
            break;
        }
        input_buffer_.erase(input_buffer_.begin(), input_buffer_.begin() + chunksize);
    }
}

size_t CustomWakeWord::GetFeedSize() {
    if (net_.loaded()) {
        return WakeNet::kHop;
    }
    if (multinet_model_data_ == nullptr) {
        return 0;
    }
    return multinet_->get_samp_chunksize(multinet_model_data_);
}

void CustomWakeWord::EncodeWakeWordData() {
    const size_t stack_size = 4096 * 7;
    wake_word_opus_.clear();
    if (wake_word_encode_task_stack_ == nullptr) {
        wake_word_encode_task_stack_ = (StackType_t*)heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM);
        assert(wake_word_encode_task_stack_ != nullptr);
    }
    if (wake_word_encode_task_buffer_ == nullptr) {
        wake_word_encode_task_buffer_ = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
        assert(wake_word_encode_task_buffer_ != nullptr);
    }

    wake_word_encode_task_ = xTaskCreateStatic([](void* arg) {
        auto this_ = (CustomWakeWord*)arg;
        {
            auto start_time = esp_timer_get_time();
            // Create encoder
            esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
            void* encoder_handle = nullptr;
            auto ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &encoder_handle);
            if (encoder_handle == nullptr) {
                ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
                this_->wake_word_audio_cache_.Clear();
                std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                this_->wake_word_opus_.push_back(std::vector<uint8_t>());
                this_->wake_word_cv_.notify_all();
                vTaskDelete(nullptr);
                return;
            }
            // Get frame size
            int frame_size = 0;
            int outbuf_size = 0;
            esp_opus_enc_get_frame_size(encoder_handle, &frame_size, &outbuf_size);
            frame_size = frame_size / sizeof(int16_t);
            // Encode all PCM data
            int packets = 0;
            std::vector<int16_t> in_buffer(frame_size);
            esp_audio_enc_in_frame_t in = {};
            esp_audio_enc_out_frame_t out = {};
            const size_t cached_samples = this_->wake_word_audio_cache_.Size();
            for (size_t offset = 0;
                 offset + static_cast<size_t>(frame_size) <= cached_samples;
                 offset += frame_size) {
                if (this_->wake_word_audio_cache_.Read(
                        offset, in_buffer.data(), frame_size) != static_cast<size_t>(frame_size)) {
                    break;
                }
                std::vector<uint8_t> opus_buf(outbuf_size);
                in.buffer = reinterpret_cast<uint8_t*>(in_buffer.data());
                in.len = frame_size * sizeof(int16_t);
                out.buffer = opus_buf.data();
                out.len = outbuf_size;
                out.encoded_bytes = 0;
                ret = esp_opus_enc_process(encoder_handle, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                    this_->wake_word_opus_.emplace_back(opus_buf.data(), opus_buf.data() + out.encoded_bytes);
                    this_->wake_word_cv_.notify_all();
                    packets++;
                } else {
                    ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                }
            }
            this_->wake_word_audio_cache_.Clear();
            // Close encoder
            esp_opus_enc_close(encoder_handle);
            auto end_time = esp_timer_get_time();
            ESP_LOGI(TAG, "Encode wake word opus %d packets in %ld ms", packets, (long)((end_time - start_time) / 1000));

            std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
            this_->wake_word_opus_.push_back(std::vector<uint8_t>());
            this_->wake_word_cv_.notify_all();
        }
        vTaskDelete(NULL);
    }, "encode_wake_word", stack_size, this, 2, wake_word_encode_task_stack_, wake_word_encode_task_buffer_);
}

bool CustomWakeWord::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    wake_word_cv_.wait(lock, [this]() {
        return !wake_word_opus_.empty();
    });
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}
