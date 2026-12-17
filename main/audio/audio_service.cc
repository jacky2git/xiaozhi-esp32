// audio_service.cc 顶部

#include "audio_service.h"
#include "esp_heap_caps.h"
#include <esp_log.h>
#include <cstring>
#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <tuple>
#include <memory>

// ★ 方案 B 新增头文件
#include "esp_http_client.h"
#include "cJSON.h"
#include "esp_audio_simple_dec.h"   // Simple Decoder 的统一接口
#include "esp_audio_simple_dec_reg.h"
#include "esp_mp3_dec.h"
#include "esp_audio_dec_default.h"
#include "esp_es_parse_types.h"
#include <cstdint>
#include "esp_ae_rate_cvt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel)                                        \
    (esp_ae_rate_cvt_cfg_t) {                                                                \
        .src_rate = (uint32_t)(_src_rate), .dest_rate = (uint32_t)(_dest_rate),              \
        .channel = (uint8_t)(_channel), .bits_per_sample = ESP_AUDIO_BIT16, .complexity = 2, \
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,                                        \
    }

#define OPUS_DEC_CFG(_sample_rate, _frame_duration_ms)                                     \
    (esp_opus_dec_cfg_t) {                                                                 \
        .sample_rate = (uint32_t)(_sample_rate), .channel = ESP_AUDIO_MONO,                \
        .frame_duration =                                                                  \
            (esp_opus_dec_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(_frame_duration_ms), \
        .self_delimited = false,                                                           \
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
#include "engines/afe_audio_engine.h"
#else
#include "engines/lite_audio_engine.h"
#endif


#define TAG "AudioService"

// Goertzel analysis runs only in the low-priority visualizer task, never in
// AudioOutputTask. The output task merely copies a small fixed-size sample window
// into a one-slot overwrite queue and immediately continues feeding I2S.
static std::array<uint8_t, 12> CalculateUrlMusicSpectrum(
    const std::array<int16_t, 256>& pcm, int sample_rate) {
    std::array<uint8_t, 12> levels{};
    if (sample_rate <= 0) {
        return levels;
    }

    constexpr size_t kWindow = 256;
    const double min_hz = 70.0;
    const double max_hz = std::min(6500.0, sample_rate * 0.42);
    const double ratio = std::pow(max_hz / min_hz, 1.0 / 11.0);

    for (size_t band = 0; band < levels.size(); ++band) {
        const double frequency = min_hz * std::pow(ratio, static_cast<double>(band));
        const double omega = 2.0 * 3.14159265358979323846 * frequency / sample_rate;
        const double coefficient = 2.0 * std::cos(omega);
        double q1 = 0.0;
        double q2 = 0.0;
        for (size_t i = 0; i < kWindow; ++i) {
            const double q0 = static_cast<double>(pcm[i]) + coefficient * q1 - q2;
            q2 = q1;
            q1 = q0;
        }
        const double power = std::max(0.0, q1 * q1 + q2 * q2 - coefficient * q1 * q2);
        const double amplitude = std::sqrt(power) / static_cast<double>(kWindow);
        const double scaled = std::sqrt(std::min(1.0, amplitude / 9000.0)) * 100.0;
        levels[band] = static_cast<uint8_t>(std::clamp(scaled, 0.0, 100.0));
    }
    return levels;
}

// ============================================================
// MP3 Simple Decoder Parser
// ============================================================

static esp_es_parse_err_t simple_mp3_parse(
    esp_es_parse_raw_t* in,
    esp_es_parse_frame_info_t* frame_info) {

    if (in == nullptr || frame_info == nullptr || in->buffer == nullptr) {
        return ESP_ES_PARSE_ERR_WRONG_HEADER;
    }

    const uint8_t* h = in->buffer;

    if (in->len < 3) {
        return ESP_ES_PARSE_ERR_DATA_NOT_ENOUGH;
    }

    // --------------------------------------------------------
    // ID3v2 header
    // --------------------------------------------------------
    if (h[0] == 'I' && h[1] == 'D' && h[2] == '3') {

        if (in->len < 10) {
            return ESP_ES_PARSE_ERR_DATA_NOT_ENOUGH;
        }

        // ID3 synchsafe integer
        for (int i = 6; i <= 9; ++i) {
            if (h[i] & 0x80) {
                return ESP_ES_PARSE_ERR_WRONG_HEADER;
            }
        }

        uint32_t tag_size =
            ((uint32_t)h[6] << 21) |
            ((uint32_t)h[7] << 14) |
            ((uint32_t)h[8] << 7) |
            (uint32_t)h[9];

        uint32_t total_size = 10 + tag_size;

       // ID3v2 footer flag
        if (h[5] & 0x10) {
         total_size += 10;
        }

        // Wait until the complete ID3 tag has arrived.
        // Never skip bytes that are not available yet.
        if (in->len < total_size) {
        return ESP_ES_PARSE_ERR_DATA_NOT_ENOUGH;
}

frame_info->skipped_size = total_size;

return ESP_ES_PARSE_ERR_OK;
    }

    if (in->len < 4) {
        return ESP_ES_PARSE_ERR_DATA_NOT_ENOUGH;
    }

    // --------------------------------------------------------
    // MP3 frame header
    // --------------------------------------------------------
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) {
        return ESP_ES_PARSE_ERR_WRONG_HEADER;
    }

    uint8_t version_bits = (h[1] >> 3) & 0x03;
    uint8_t layer_bits = (h[1] >> 1) & 0x03;
    uint8_t bitrate_index = (h[2] >> 4) & 0x0F;
    uint8_t sample_index = (h[2] >> 2) & 0x03;
    uint8_t padding = (h[2] >> 1) & 0x01;

    // MPEG version 01 is reserved
    if (version_bits == 0x01) {
        return ESP_ES_PARSE_ERR_WRONG_HEADER;
    }

    // Only support Layer III
    if (layer_bits != 0x01) {
        return ESP_ES_PARSE_ERR_WRONG_HEADER;
    }

    // Free bitrate and invalid bitrate
    if (bitrate_index == 0 || bitrate_index == 15) {
        return ESP_ES_PARSE_ERR_WRONG_HEADER;
    }

    if (sample_index == 3) {
        return ESP_ES_PARSE_ERR_WRONG_HEADER;
    }

    int version;

    if (version_bits == 0x03) {
        version = 0; // MPEG-1
    } else if (version_bits == 0x02) {
        version = 1; // MPEG-2
    } else {
        version = 2; // MPEG-2.5
    }

    static const uint16_t bitrate_table[2][16] = {
        // MPEG-1 Layer III
        {
            0, 32, 40, 48, 56, 64, 80, 96,
            112, 128, 160, 192, 224, 256, 320, 0
        },

        // MPEG-2 / MPEG-2.5 Layer III
        {
            0, 8, 16, 24, 32, 40, 48, 56,
            64, 80, 96, 112, 128, 144, 160, 0
        }
    };

    static const uint32_t sample_rate_table[3][3] = {
        {44100, 48000, 32000},
        {22050, 24000, 16000},
        {11025, 12000, 8000}
    };

    uint32_t bitrate =
        bitrate_table[version == 0 ? 0 : 1][bitrate_index] * 1000;

    uint32_t sample_rate =
        sample_rate_table[version][sample_index];

    if (bitrate == 0 || sample_rate == 0) {
        return ESP_ES_PARSE_ERR_WRONG_HEADER;
    }

    // MPEG-1 Layer III = 1152 samples
    // MPEG-2 / 2.5 Layer III = 576 samples
    uint32_t samples_per_frame =
        (version == 0) ? 1152 : 576;

    uint32_t coefficient =
        (version == 0) ? 144 : 72;

    uint32_t frame_size =
        (coefficient * bitrate) / sample_rate + padding;

    if (frame_size < 4) {
        return ESP_ES_PARSE_ERR_WRONG_HEADER;
    }

    // Channel mode: 11 = mono, other modes = stereo
    uint8_t channel_mode = (h[3] >> 6) & 0x03;
    uint8_t channels = (channel_mode == 0x03) ? 1 : 2;

    frame_info->frame_size = frame_size;
    frame_info->aud_info.sample_rate = sample_rate;
    frame_info->aud_info.bitrate = bitrate;
    frame_info->aud_info.sample_num = samples_per_frame;
    frame_info->aud_info.bits_per_sample = 16;
    frame_info->aud_info.channel = channels;

    return ESP_ES_PARSE_ERR_OK;
}

AudioService::AudioService() {
    event_group_ = xEventGroupCreate();
    // One slot only: if the display is busy, keep the newest frame and drop old ones.
    url_visualizer_queue_ = xQueueCreate(1, sizeof(UrlVisualizerFrame));
}

AudioService::~AudioService() {
    // Ensure the low-priority visualizer worker has stopped before its queue
    // is destroyed. It never owns or touches the audio decoder/I2S resources.
    service_stopped_.store(true);
    if (url_visualizer_queue_ != nullptr) {
        UrlVisualizerFrame wake_frame;
        xQueueOverwrite(url_visualizer_queue_, &wake_frame);
    }
    for (int i = 0; i < 20 && url_visualizer_task_handle_ != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (url_visualizer_queue_ != nullptr) {
        vQueueDelete(url_visualizer_queue_);
        url_visualizer_queue_ = nullptr;
    }
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
    if (opus_encoder_ != nullptr) {
        esp_opus_enc_close(opus_encoder_);
    }
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
    }
    if (input_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(input_resampler_);
    }
    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
    }
}

// =====================================================================
// 方案 B：HTTP URL 流播放
// =====================================================================

void AudioService::SetUrlMusicSubtitles(std::vector<UrlMusicSubtitle> subtitles) {
    std::sort(subtitles.begin(), subtitles.end(), [](const auto& a, const auto& b) {
        return a.start_ms < b.start_ms;
    });
    std::lock_guard<std::mutex> lock(url_subtitles_mutex_);
    url_subtitles_ = std::move(subtitles);
    url_subtitle_index_ = static_cast<size_t>(-1);
}

void AudioService::UpdateUrlMusicLyrics(uint32_t position_ms) {
    std::string current;
    std::string next;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(url_subtitles_mutex_);
        if (url_subtitles_.empty()) {
            return;
        }
        const size_t kBeforeFirstSubtitle = static_cast<size_t>(-2);
        size_t index = 0;
        if (position_ms < url_subtitles_.front().start_ms) {
            index = kBeforeFirstSubtitle;
            next = url_subtitles_.front().text;
        } else {
            while (index + 1 < url_subtitles_.size() &&
                   url_subtitles_[index + 1].start_ms <= position_ms) {
                ++index;
            }
            current = url_subtitles_[index].text;
            if (index + 1 < url_subtitles_.size()) {
                next = url_subtitles_[index + 1].text;
            }
        }
        if (url_subtitle_index_ == index) {
            return;
        }
        url_subtitle_index_ = index;
        changed = true;
    }
    if (changed && callbacks_.on_url_music_lyrics) {
        callbacks_.on_url_music_lyrics(current, next);
    }
}


// Fetch timed lyrics from the Docker server in the background. The LLM
// cannot be relied on to copy the subtitle JSON into play_url, so the
// device derives the video id from the audio URL and fetches cues
// itself; playback is unaffected if this fails or no track exists.
void AudioService::FetchUrlMusicSubtitles(const std::string& audio_url,
                                          uint32_t generation) {
    const std::string marker = "/youtube/audio/";
    auto pos = audio_url.find(marker);
    if (pos == std::string::npos) return;
    std::string video_id = audio_url.substr(pos + marker.size());
    auto q = video_id.find_first_of("?/");
    if (q != std::string::npos) video_id = video_id.substr(0, q);
    if (video_id.empty()) return;
    std::string url = audio_url.substr(0, pos) + "/youtube/subtitles/" + video_id;

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = 60000;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return;
    std::string body;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        auto buf = std::make_unique<char[]>(2048);
        int n;
        while ((n = esp_http_client_read(client, buf.get(), 2048)) > 0) {
            body.append(buf.get(), n);
            if (body.size() > 512 * 1024) break;
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (body.empty() || generation != url_playback_generation_.load()) return;

    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return;
    std::vector<UrlMusicSubtitle> subtitles;
    cJSON* cues = cJSON_GetObjectItemCaseSensitive(root, "subtitles");
    if (cJSON_IsArray(cues)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, cues) {
            cJSON* start = cJSON_GetObjectItemCaseSensitive(item, "start_ms");
            cJSON* duration = cJSON_GetObjectItemCaseSensitive(item, "duration_ms");
            cJSON* text = cJSON_GetObjectItemCaseSensitive(item, "text");
            if (!cJSON_IsNumber(start) || !cJSON_IsString(text) || !text->valuestring) continue;
            UrlMusicSubtitle sub;
            sub.start_ms = static_cast<uint32_t>(std::max(0.0, start->valuedouble));
            sub.duration_ms = cJSON_IsNumber(duration)
                ? static_cast<uint32_t>(std::max(0.0, duration->valuedouble)) : 0;
            sub.text = text->valuestring;
            if (!sub.text.empty()) subtitles.push_back(std::move(sub));
        }
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "Fetched %u lyric cues for %s",
             static_cast<unsigned>(subtitles.size()), video_id.c_str());
    if (!subtitles.empty() && generation == url_playback_generation_.load()) {
        SetUrlMusicSubtitles(std::move(subtitles));
    }
}

bool AudioService::PlayUrl(const std::string& url) {
    return PlayUrl(url, {});
}

bool AudioService::PlayUrl(const std::string& url, std::vector<UrlMusicSubtitle> subtitles) {
    ESP_LOGI(TAG, "PlayUrl requested: %s", url.c_str());

    std::unique_lock<std::mutex> url_lock(url_task_mutex_);

    if (service_stopped_.load()) {
        ESP_LOGW(TAG, "Audio service stopped, reject URL playback");
        return false;
    }

    // 要求舊任務停止
    url_playback_abort_.store(true);
    audio_queue_cv_.notify_all();

    // 最多等待舊任務 2 秒
    for (int i = 0; i < 40; ++i) {
        if (!url_task_active_.load()) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (url_task_active_.load()) {
        ESP_LOGW(TAG, "Previous URL task still running, request cancelled");
        return false;
    }

    if (service_stopped_.load()) {
        ESP_LOGW(TAG, "Audio service stopped during URL transition");
        return false;
    }

    // New URL generation invalidates queued PCM from the previous song.
    const uint32_t generation = url_playback_generation_.fetch_add(1) + 1;
    const bool need_lyrics = subtitles.empty();
    SetUrlMusicSubtitles(std::move(subtitles));
    if (need_lyrics) {
        auto* ctx = new std::tuple<AudioService*, std::string, uint32_t>(this, url, generation);
        xTaskCreate([](void* p) {
            auto* c = static_cast<std::tuple<AudioService*, std::string, uint32_t>*>(p);
            std::get<0>(*c)->FetchUrlMusicSubtitles(std::get<1>(*c), std::get<2>(*c));
            delete c;
            vTaskDelete(nullptr);
        }, "lyrics_fetch", 8192, ctx, 3, nullptr);
    }
    url_playback_position_ms_.store(0, std::memory_order_release);

    url_playback_abort_.store(false);
    url_playback_paused_.store(false);
    url_task_active_.store(true);

    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        url_playback_queue_.clear();
        // A new URL session starts a new local frame sequence. An old
        // in-flight frame is stale by generation and is not counted here.
        url_pending_output_count_ = 0;
        url_next_frame_sequence_ = 0;
        url_stream_active_.store(true);
        url_music_active_.store(true);
        url_decoder_paused_ = false;
        playback_drained_notified_ = false;
        audio_queue_cv_.notify_all();
    }

    auto* arg = new std::pair<AudioService*, std::string>(this, url);

    BaseType_t ret = xTaskCreate(
        [](void* p) {
            auto* ctx =
                static_cast<std::pair<AudioService*, std::string>*>(p);

            AudioService* self = ctx->first;

            self->UrlDecodeTask(ctx->second);

            delete ctx;

            self->url_task_active_.store(false);
            self->audio_queue_cv_.notify_all();

            vTaskDelete(nullptr);
        },
        "url_mp3_decode",
        16384,
        arg,
        5,
        nullptr);

        if (ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create URL decode task");
            delete arg;

            url_task_active_.store(false);

            bool notify_drained = false;

            {
                std::lock_guard<std::mutex> lock(audio_queue_mutex_);

                url_stream_active_.store(false);
                url_music_active_.store(false);

                notify_drained = MarkPlaybackDrainedLocked();
                audio_queue_cv_.notify_all();
            }

            if (notify_drained && callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            if (callbacks_.on_url_music_state) {
                callbacks_.on_url_music_state(false);
            }

            return false;
        }

        ESP_LOGI(TAG, "URL decode task created successfully");
        if (callbacks_.on_url_music_state) {
            callbacks_.on_url_music_state(true);
        }
        return true;
    }
    
bool AudioService::WaitForUrlResume() {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);

    while (url_playback_paused_.load() &&
           !url_playback_abort_.load() &&
           !service_stopped_.load()) {
        // 這個 ACK 表示解碼器已停在安全邊界；raw MP3 與 decoder 狀態仍保留。
        url_decoder_paused_ = true;
        audio_queue_cv_.notify_all();
        // Main loop may be waiting to restart microphone processing after
        // speaking -> listening. The decoder pause ACK is a relevant state change.
        if (callbacks_.on_playback_activity_changed) {
            callbacks_.on_playback_activity_changed();
        }
        audio_queue_cv_.wait(lock, [this]() {
            return !url_playback_paused_.load() ||
                   url_playback_abort_.load() ||
                   service_stopped_.load();
        });
    }

    url_decoder_paused_ = false;
    audio_queue_cv_.notify_all();
    return !url_playback_abort_.load() && !service_stopped_.load();
}

void AudioService::PauseUrl() {
    if (!url_music_active_.load()) {
        return;
    }

    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    if (!url_music_active_.load()) {
        return;
    }

    if (!url_playback_paused_.exchange(true)) {
        ESP_LOGI(TAG, "YouTube pause requested");
    }

    audio_queue_cv_.notify_all();

    // 等解碼任務確認停在邊界，並讓已排入 AudioOutputTask 的歌曲 PCM 播完。
    // 不清除 HTTP/MP3 decoder，也不停止 I2S，對話結束後可從同一位置續播。
    const bool drained = audio_queue_cv_.wait_for(
        lock,
        std::chrono::seconds(3),
        [this]() {
            return service_stopped_.load() ||
                   !url_music_active_.load() ||
                   !url_task_active_.load() ||
                   (url_decoder_paused_ && url_pending_output_count_ == 0 &&
                    !url_output_in_flight_);
        });

    if (drained && url_decoder_paused_) {
        ESP_LOGI(TAG, "YouTube decoder paused; queued PCM output completed");
    } else if (!url_music_active_.load() || !url_task_active_.load()) {
        ESP_LOGI(TAG, "YouTube stream ended while pause was requested");
    } else {
        ESP_LOGW(TAG,
                 "YouTube pause acknowledgement timeout: decoder_paused=%d pending_pcm=%u output=%d",
                 url_decoder_paused_ ? 1 : 0,
                 static_cast<unsigned>(url_pending_output_count_),
                 url_output_in_flight_ ? 1 : 0);
    }
}

void AudioService::ResumeUrl() {
    if (!url_music_active_.load()) {
        return;
    }

    const bool was_paused = url_playback_paused_.exchange(false);
    if (was_paused) {
        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);
            url_decoder_paused_ = false;
        }
        ESP_LOGI(TAG, "YouTube resume requested; continue existing MP3/HTTP stream");
        audio_queue_cv_.notify_all();
    }
}


void AudioService::StopUrl() {
    ESP_LOGW(TAG, "YouTube STOP requested");

    // 與 PlayUrl 使用相同的鎖，避免停止與重新播放互相競爭。
    std::unique_lock<std::mutex> url_lock(url_task_mutex_);

    const bool had_session =
        url_music_active_.load() ||
        url_stream_active_.load() ||
        url_task_active_.load() ||
        url_playback_paused_.load();

    if (!had_session) {
        ESP_LOGI(TAG, "YouTube already stopped");
        return;
    }

    // 1. 通知 HTTP 接收與 MP3 解碼任務立即退出。
    url_playback_abort_.store(true);
    url_playback_paused_.store(false);

    // 2. 使所有舊歌曲 PCM 資料失效。
    url_playback_generation_.fetch_add(1);

    // 3. 清除尚未輸出的 YouTube PCM。
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);

        url_playback_queue_.clear();

        // 保留正在送往 I2S 的那一筆計數，
        // 不強制中斷 DMA。
        url_pending_output_count_ =
            url_output_in_flight_ ? 1 : 0;

        url_next_frame_sequence_ = 0;
        url_decoder_paused_ = false;

        // 立即禁止後續 URL 音樂輸出。
        url_music_active_.store(false);

        // 注意：
        // url_stream_active_ 不在這裡清除。
        // 由 UrlDecodeTask::finish_stream() 負責，
        // 確保 HTTP producer 和 decoder 完成清理。

        audio_queue_cv_.notify_all();
    }

    // 4. 清除歌曲字幕。
    SetUrlMusicSubtitles({});

    // 5. 清除視覺化資料。
    if (url_visualizer_queue_ != nullptr) {
        UrlVisualizerFrame empty_frame{};
        xQueueOverwrite(url_visualizer_queue_, &empty_frame);
    }

    ESP_LOGI(TAG, "YouTube STOP: PCM queue cleared");
    ESP_LOGI(TAG, "YouTube STOP: abort signal sent");

    url_lock.unlock();

    // 喚醒等待中的解碼及播放任務。
    audio_queue_cv_.notify_all();

    // HTTP Ring Buffer、MP3 Decoder、Resampler
    // 由 UrlDecodeTask 結束時統一釋放。
}


void AudioService::UrlDecodeTask(std::string url) {
    ESP_LOGI(TAG, "UrlDecodeTask started: %s", url.c_str());

    ESP_LOGI(TAG,
    "Audio memory: PSRAM free=%u KB, largest=%u KB, internal free=%u KB",
    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) / 1024),
    (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) / 1024),
    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));

        // 統一處理 URL 任務結束
    auto finish_stream = [this]() {
        bool notify_drained = false;

        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);

            url_stream_active_.store(false);
            url_decoder_paused_ = false;

            notify_drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
        }

        if (notify_drained) {
            if (callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            if (callbacks_.on_url_music_state) {
                callbacks_.on_url_music_state(false);
            }
        }
    };


    // ---- 1. HTTP 接收端：獨立任務寫入 PSRAM MP3 ring buffer ----
    struct UrlMp3Buffer {
        AudioService* owner = nullptr;
        std::string url;
        uint8_t* data = nullptr;
        size_t capacity = 768 * 1024;
        size_t read_pos = 0;
        size_t write_pos = 0;
        size_t used = 0;
        bool producer_done = false;
        bool producer_error = false;
        std::mutex mutex;
        std::condition_variable cv;
    } stream;
    stream.owner = this;
    stream.url = std::move(url);
    stream.data = static_cast<uint8_t*>(heap_caps_malloc(
        stream.capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (stream.data == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate %u KB PSRAM MP3 ring buffer",
                 static_cast<unsigned>(stream.capacity / 1024));
        finish_stream();
        return;
    }

    // HTTP task never touches the decoder or PCM queues. If the ring is full,
    // it waits (back-pressure) instead of overwriting unread MP3 bytes.
    BaseType_t producer_created = xTaskCreate(
        [](void* arg) {
            auto* ctx = static_cast<UrlMp3Buffer*>(arg);
            auto signal_done = [ctx](bool failed) {
                {
                    std::lock_guard<std::mutex> lock(ctx->mutex);
                    ctx->producer_error = failed;
                    ctx->producer_done = true;
                }
                ctx->cv.notify_all();
            };

            esp_http_client_config_t cfg = {};
            cfg.url = ctx->url.c_str();
            cfg.buffer_size = 8192;
            cfg.timeout_ms = 15000;
            cfg.disable_auto_redirect = false;
            esp_http_client_handle_t client = esp_http_client_init(&cfg);
            if (client == nullptr) {
                ESP_LOGE(TAG, "HTTP client init failed");
                signal_done(true);
                vTaskDelete(nullptr);
                return;
            }

            bool failed = false;
            esp_err_t err = esp_http_client_open(client, 0);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
                failed = true;
            } else {
                int64_t content_length = esp_http_client_fetch_headers(client);
                if (content_length < 0) {
                    ESP_LOGE(TAG, "HTTP fetch headers failed: %lld",
                             static_cast<long long>(content_length));
                    failed = true;
                } else {
                    const int status = esp_http_client_get_status_code(client);
                    ESP_LOGI(TAG, "HTTP response ready: status=%d, content_length=%lld",
                             status, static_cast<long long>(content_length));
                    if (status < 200 || status >= 300) {
                        ESP_LOGE(TAG, "HTTP server returned status: %d", status);
                        failed = true;
                    }
                }
            }

            // Keep the HTTP read buffer off the FreeRTOS task stack.
            // A 4 KB local array exceeds this project's 1536-byte frame limit.
            constexpr size_t kHttpChunkSize = 4096;
            uint8_t* chunk = static_cast<uint8_t*>(
                heap_caps_malloc(kHttpChunkSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            if (chunk == nullptr) {
                ESP_LOGE(TAG, "Failed to allocate HTTP receive chunk buffer");
                failed = true;
            }

            while (!failed && !ctx->owner->url_playback_abort_.load() &&
                   !ctx->owner->service_stopped_.load()) {
                int n = esp_http_client_read(client,
                    reinterpret_cast<char*>(chunk), kHttpChunkSize);
                if (n == -ESP_ERR_HTTP_EAGAIN) {
                    continue;
                }
                if (n == 0) {
                    if (!esp_http_client_is_complete_data_received(client)) {
                        ESP_LOGW(TAG, "HTTP stream ended before response completed");
                        failed = true;
                    } else {
                        ESP_LOGI(TAG, "HTTP stream received EOS");
                    }
                    break;
                }
                if (n < 0) {
                    ESP_LOGE(TAG, "HTTP read failed: %d", n);
                    failed = true;
                    break;
                }

                size_t offset = 0;
                while (offset < static_cast<size_t>(n) &&
                       !ctx->owner->url_playback_abort_.load() &&
                       !ctx->owner->service_stopped_.load()) {
                    std::unique_lock<std::mutex> lock(ctx->mutex);
                    ctx->cv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
                        return ctx->used < ctx->capacity ||
                               ctx->owner->url_playback_abort_.load() ||
                               ctx->owner->service_stopped_.load();
                    });
                    if (ctx->owner->url_playback_abort_.load() ||
                        ctx->owner->service_stopped_.load()) {
                        break;
                    }
                    size_t free_space = ctx->capacity - ctx->used;
                    size_t contiguous = ctx->capacity - ctx->write_pos;
                    size_t copy_len = std::min({static_cast<size_t>(n) - offset,
                                                free_space, contiguous});
                    if (copy_len == 0) continue;
                    memcpy(ctx->data + ctx->write_pos, chunk + offset, copy_len);
                    ctx->write_pos = (ctx->write_pos + copy_len) % ctx->capacity;
                    ctx->used += copy_len;
                    offset += copy_len;
                    lock.unlock();
                    ctx->cv.notify_all();
                }
            }

            if (client != nullptr) {
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
            }
            if (chunk != nullptr) {
                heap_caps_free(chunk);
                chunk = nullptr;
            }
            signal_done(failed);
            vTaskDelete(nullptr);
        },
        "url_http_rx", 6144, &stream, 4, nullptr);

    if (producer_created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create HTTP receive task");
        heap_caps_free(stream.data);
        stream.data = nullptr;
        finish_stream();
        return;
    }

    // ---- 2. 打开 Simple Decoder（MP3）----
    esp_audio_simple_dec_cfg_t dec_cfg = {};
    dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;  // 字段名是 dec_type
    // dec_cfg.dec_cfg 和 cfg_size 保持默认即可

    void* simple_dec = nullptr;
    esp_audio_err_t dec_err = esp_audio_simple_dec_open(&dec_cfg, &simple_dec);
    if (dec_err != ESP_AUDIO_ERR_OK || simple_dec == nullptr) {
        ESP_LOGE(TAG, "Simple decoder open failed: 0x%x", dec_err);
        url_playback_abort_.store(true);
        stream.cv.notify_all();
        {
            std::unique_lock<std::mutex> lock(stream.mutex);
            while (!stream.producer_done) {
                stream.cv.wait_for(lock, std::chrono::milliseconds(100));
            }
        }
        heap_caps_free(stream.data);
        stream.data = nullptr;
        finish_stream();
        return;
    }

    // ---- 3. 缓冲区与状态 ----
    constexpr size_t kPcmMaxSamples = 1152 * 2;
    std::vector<int16_t> pcm_raw(kPcmMaxSamples);
    std::vector<uint8_t> read_buf(4096);
    // Keep one block pending so the final MP3 block can be marked EOS even
    // when the producer reaches HTTP EOF just after the consumer read it.
    std::vector<uint8_t> pending_buf(4096);
    size_t pending_len = 0;

    void* url_resampler = nullptr;
    int url_resampler_src_rate = 0;
    const int hw_rate = codec_->output_sample_rate();
    bool decode_failed = false;

       // ---- 4. 主循环：拉流 → 解码 → 处理 → 播放 ----
    while (!url_playback_abort_.load()) {
        if (!WaitForUrlResume()) {
            break;
        }

        // 從 ring buffer 取資料；暫停時只停解碼端，HTTP 接收端繼續預載。
        size_t read_len = 0;
        bool source_eos = false;
        bool source_error = false;
        {
            std::unique_lock<std::mutex> lock(stream.mutex);
            stream.cv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
                return stream.used > 0 || stream.producer_done ||
                       url_playback_abort_.load() || service_stopped_.load();
            });
            if (stream.used > 0) {
                size_t contiguous = stream.capacity - stream.read_pos;
                read_len = std::min({read_buf.size(), stream.used, contiguous});
                memcpy(read_buf.data(), stream.data + stream.read_pos, read_len);
                stream.read_pos = (stream.read_pos + read_len) % stream.capacity;
                stream.used -= read_len;
            }
            source_eos = stream.producer_done && stream.used == 0;
            source_error = stream.producer_done && stream.producer_error;
        }
        stream.cv.notify_all();

        // Decode the previous block only after a newer block arrives (or
        // HTTP EOS is known). This preserves a stable input buffer and lets
        // the actual final block carry raw.eos=true without a zero-length
        // decoder call.
        size_t decode_len = 0;
        bool decode_eos = false;
        uint8_t* decode_buffer = nullptr;
        if (read_len > 0) {
            if (pending_len > 0) {
                // Swap buffers: read_buf now owns the previous pending block,
                // while pending_buf retains the newly received block.
                pending_buf.swap(read_buf);
                decode_len = pending_len;
                decode_buffer = read_buf.data();
                pending_len = read_len;
            } else {
                pending_buf.swap(read_buf);
                pending_len = read_len;
                continue;
            }
        } else if (source_eos) {
            if (pending_len > 0) {
                decode_len = pending_len;
                decode_eos = true;
                decode_buffer = pending_buf.data();
                pending_len = 0;
                ESP_LOGI(TAG, "MP3 ring buffer drained; final block carries EOS");
            } else {
                if (source_error) {
                    ESP_LOGE(TAG, "HTTP producer reported an error");
                    decode_failed = true;
                }
                break;
            }
        } else {
            continue;
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = decode_buffer;
        raw.len = static_cast<uint32_t>(decode_len);
        raw.eos = decode_eos;
        raw.consumed = 0;

        if (raw.eos) {
            ESP_LOGI(TAG, "HTTP response complete, sending MP3 EOS");
        }

        
        while (raw.len > 0 && !url_playback_abort_.load()) {
            if (!WaitForUrlResume()) {
                break;
            }

            esp_audio_simple_dec_out_t out = {};
            out.buffer = reinterpret_cast<uint8_t*>(pcm_raw.data());
            out.len = static_cast<uint32_t>(
            pcm_raw.size() * sizeof(int16_t)
            );
            out.decoded_size = 0;
            out.needed_size = 0;

            // 每次解碼前清除 consumed
            raw.consumed = 0;

            esp_audio_err_t ret =
            esp_audio_simple_dec_process(simple_dec, &raw, &out);

            // =====================================================
            // 1. PCM 輸出緩衝區不足：擴大後重試相同輸入資料
            // =====================================================
        if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {

            const uint32_t needed = out.needed_size;
            const uint32_t current = out.len;

            if (needed <= current || needed > 64 * 1024) {
                ESP_LOGE(
                TAG,
                "Invalid MP3 output buffer size: needed=%lu current=%lu",
                (unsigned long)needed,
                (unsigned long)current
                );

                decode_failed = true;
                break;
            }

            ESP_LOGW(
                TAG,
                "Growing MP3 PCM buffer: %lu -> %lu bytes",
                (unsigned long)current,
                (unsigned long)needed
            );

            pcm_raw.resize(
                (needed + sizeof(int16_t) - 1) / sizeof(int16_t)
            );

            // 注意：不能移動 raw.buffer，也不能扣除 raw.len
            // 必須使用相同輸入資料重新解碼
            continue;
    }

    // =====================================================
    // 2. 其他解碼錯誤
    // =====================================================
   if (ret != ESP_AUDIO_ERR_OK) {

        ESP_LOGE(
            TAG,
            "MP3 decoder failed: ret=0x%x, raw_len=%lu",
            ret,
            (unsigned long)raw.len
        );
        decode_failed = true;
        break;
    }

    // =====================================================
    // 3. 有成功解碼 PCM
    // =====================================================
    if (out.decoded_size > 0) {

        esp_audio_simple_dec_info_t info = {};
        esp_audio_simple_dec_get_info(simple_dec, &info);

        size_t samples =
            out.decoded_size / sizeof(int16_t);

        int src_rate =
            info.sample_rate > 0 ? (int)info.sample_rate : hw_rate;

        int src_ch =
            info.channel > 0 ? (int)info.channel : 1;

        std::vector<int16_t> mono;

        if (src_ch == 2 && samples >= 2) {

            mono.resize(samples / 2);

            for (size_t i = 0; i < mono.size(); ++i) {
                mono[i] = static_cast<int16_t>(
                    (pcm_raw[i * 2] + pcm_raw[i * 2 + 1]) / 2
                );
            }

        } else {

            mono.assign(
                pcm_raw.begin(),
                pcm_raw.begin() + samples
            );
        }

        std::vector<int16_t> final_pcm;

        if (src_rate != hw_rate) {

            if (url_resampler == nullptr ||
                url_resampler_src_rate != src_rate) {

                if (url_resampler != nullptr) {
                    esp_ae_rate_cvt_close(url_resampler);
                    url_resampler = nullptr;
                }

                esp_ae_rate_cvt_cfg_t cfg =
                    RATE_CVT_CFG(
                        src_rate,
                        hw_rate,
                        ESP_AUDIO_MONO
                    );

                esp_ae_rate_cvt_open(&cfg, &url_resampler);

                url_resampler_src_rate = src_rate;

                ESP_LOGI(
                    TAG,
                    "URL resampler created: %d -> %d Hz",
                    src_rate,
                    hw_rate
                );
            }

            if (url_resampler != nullptr) {

                uint32_t max_out = 0;

                esp_ae_rate_cvt_get_max_out_sample_num(
                    url_resampler,
                    static_cast<uint32_t>(mono.size()),
                    &max_out
                );

                final_pcm.resize(max_out);

                uint32_t actual = max_out;

                esp_ae_rate_cvt_process(
                    url_resampler,
                    (esp_ae_sample_t)mono.data(),
                    static_cast<uint32_t>(mono.size()),
                    (esp_ae_sample_t)final_pcm.data(),
                    &actual
                );

                final_pcm.resize(actual);

            } else {

                final_pcm = std::move(mono);
            }

        } else {

            final_pcm = std::move(mono);
        }

        if (!final_pcm.empty()) {
            PlayPcm(std::move(final_pcm), hw_rate, true);
        }
}

    // =====================================================
    // 4. 成功處理後才消耗輸入資料
    // =====================================================
    if (raw.consumed > 0) {

        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;

    } else if (out.decoded_size == 0) {

        // 沒有消耗輸入，也沒有輸出 PCM，避免無限迴圈
        ESP_LOGE(TAG, "MP3 decoder made no progress");

        decode_failed = true;
        break;
    }

}
        // 解碼失敗時停止整個 HTTP 串流
    if (decode_failed) {
        ESP_LOGE(TAG, "Stopping URL stream due to MP3 decode failure");
        break;
    }

    // 最後一批資料已經解碼完成
    if (raw.eos && raw.len == 0) {
        ESP_LOGI(TAG, "MP3 stream decoding completed");
        break;
    }
    
}   // ← 關閉 HTTP 讀取 while 迴圈
    // ---- 5. 清理：要求 HTTP producer 結束後才釋放共享 ring buffer ----
    if (decode_failed) {
        url_playback_abort_.store(true);
    }
    stream.cv.notify_all();
    {
        std::unique_lock<std::mutex> lock(stream.mutex);
        while (!stream.producer_done) {
            stream.cv.wait_for(lock, std::chrono::milliseconds(100));
        }
    }
    stream.cv.notify_all();
    if (url_resampler != nullptr) {
        esp_ae_rate_cvt_close(url_resampler);
    }
    esp_audio_simple_dec_close(simple_dec);
    heap_caps_free(stream.data);
    stream.data = nullptr;

    ESP_LOGI(TAG,
    "Audio memory: PSRAM free=%u KB, largest=%u KB, internal free=%u KB",
    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) / 1024),
    (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) / 1024),
    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));

    ESP_LOGI(TAG, "UrlDecodeTask stopped");
    finish_stream();
}
// =====================================================================
// 以下为原有代码，保持不变
// =====================================================================

void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;
    codec_->Start();


// Register default audio decoders once (MP3, Opus, etc.)
static bool default_decoders_registered = false;

if (!default_decoders_registered) {
    esp_audio_err_t default_ret = esp_audio_dec_register_default();

    if (default_ret == ESP_AUDIO_ERR_OK) {
        default_decoders_registered = true;
        ESP_LOGI(TAG, "Default audio decoders registered");
    } else {
        ESP_LOGE(TAG,
                 "Default audio decoder registration failed: 0x%x",
                 default_ret);
    }
}

    // Register custom MP3 Simple Decoder once
    static bool mp3_decoder_registered = false;

    if (!mp3_decoder_registered) {
         esp_audio_simple_dec_reg_info_t mp3_reg_info = {
        .decoder_ops = ESP_MP3_DEC_DEFAULT_OPS(),
        .parser = simple_mp3_parse,
        .free = nullptr,
         };

        esp_audio_err_t mp3_reg_ret =
        esp_audio_simple_dec_register(
            ESP_AUDIO_SIMPLE_DEC_TYPE_MP3,
            &mp3_reg_info
        );

        if (mp3_reg_ret == ESP_AUDIO_ERR_OK) {
          mp3_decoder_registered = true;
          ESP_LOGI(TAG, "MP3 Simple Decoder registered");
        } else {
         ESP_LOGE(TAG,
                 "MP3 Simple Decoder registration failed: 0x%x",
                 mp3_reg_ret);
        }
    }


    esp_opus_dec_cfg_t opus_dec_cfg =
        OPUS_DEC_CFG(codec->output_sample_rate(), OPUS_FRAME_DURATION_MS);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
    } else {
        decoder_sample_rate_ = codec->output_sample_rate();
        decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        decoder_frame_size_ = decoder_sample_rate_ / 1000 * OPUS_FRAME_DURATION_MS;
    }
    esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
    ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &opus_encoder_);
    if (opus_encoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
    } else {
        encoder_sample_rate_ = 16000;
        encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        esp_opus_enc_get_frame_size(opus_encoder_, &encoder_frame_size_, &encoder_outbuf_size_);
        encoder_frame_size_ = encoder_frame_size_ / sizeof(int16_t);
    }

    if (codec->input_sample_rate() != 16000) {
        esp_ae_rate_cvt_cfg_t input_resampler_cfg = RATE_CVT_CFG(
            codec->input_sample_rate(), ESP_AUDIO_SAMPLE_RATE_16K, codec->input_channels());
        auto resampler_ret = esp_ae_rate_cvt_open(&input_resampler_cfg, &input_resampler_);
        if (input_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create input resampler, error code: %d", resampler_ret);
        }
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
    audio_engine_ = std::make_unique<AfeAudioEngine>();
#else
    audio_engine_ = std::make_unique<LiteAudioEngine>();
#endif
    audio_engine_->OnOutput([this](std::vector<int16_t>&& data) {
        mic_diag_.afe_output_frames.fetch_add(1, std::memory_order_relaxed);
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
    });
    audio_engine_->OnVadStateChange([this](bool speaking) {
        mic_diag_.vad_speaking_events.fetch_add(1, std::memory_order_relaxed);
        const bool previous = mic_diag_.vad_last_state.exchange(speaking, std::memory_order_relaxed);
        if (previous != speaking) {
            ESP_LOGI(TAG, "MIC_PIPE_VAD speaking=%s bits=0x%lx",
                     speaking ? "true" : "false",
                     (unsigned long)xEventGroupGetBits(event_group_));
        }
        // Microphone/VAD is an independent uplink pipeline. URL playback state
        // must never suppress microphone speech detection.
        voice_detected_ = speaking;
        if (callbacks_.on_vad_change) {
            callbacks_.on_vad_change(speaking);
        }
    });

    audio_engine_->OnWakeWordDetected([this](const std::string& wake_word) {
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        if (callbacks_.on_wake_word_detected) {
            callbacks_.on_wake_word_detected(wake_word);
        }
    });

    esp_timer_create_args_t audio_power_timer_args = {
        .callback =
            [](void* arg) {
                AudioService* audio_service = (AudioService*)arg;
                audio_service->CheckAndUpdateAudioPowerState();
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_power_timer_args, &audio_power_timer_);
}

void AudioService::UrlVisualizerTask() {
    UrlVisualizerFrame frame;
    while (!service_stopped_.load()) {
        if (url_visualizer_queue_ == nullptr ||
            xQueueReceive(url_visualizer_queue_, &frame, pdMS_TO_TICKS(100)) != pdTRUE) {
            continue;
        }

        // Discard stale frames and process only the newest spectrum snapshot.
        while (xQueueReceive(url_visualizer_queue_, &frame, 0) == pdTRUE) {
        }
        if (service_stopped_.load()) {
            break;
        }

        const auto levels = CalculateUrlMusicSpectrum(frame.samples, frame.sample_rate);
        if (url_music_active_.load() && callbacks_.on_url_music_spectrum) {
            callbacks_.on_url_music_spectrum(levels);
        }
        // Cap LVGL updates to ~10 FPS. Audio playback has a higher task priority.
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    url_visualizer_task_handle_ = nullptr;
    vTaskDelete(nullptr);
}

void AudioService::Start() {
    service_stopped_.store(false);
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                           AS_EVENT_AUDIO_PROCESSOR_RUNNING |
                                           AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

    esp_timer_start_periodic(audio_power_timer_, 1000000);

    if (url_visualizer_queue_ != nullptr && url_visualizer_task_handle_ == nullptr) {
        xTaskCreate(
            [](void* arg) {
                static_cast<AudioService*>(arg)->UrlVisualizerTask();
            },
            "url_visualizer", 3072, this, 1, &url_visualizer_task_handle_);
    }

#if CONFIG_USE_AUDIO_PROCESSOR
    xTaskCreatePinnedToCore(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 3, this, 8, &audio_input_task_handle_, 0);

    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048 * 2, this, 4, &audio_output_task_handle_);
#else
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 2, this, 8, &audio_input_task_handle_);

    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048, this, 4, &audio_output_task_handle_);
#endif

    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->OpusCodecTask();
            vTaskDelete(NULL);
        },
        "opus_codec", 2048 * 12, this, 2, &opus_codec_task_handle_);
}

void AudioService::Stop() {
    esp_timer_stop(audio_power_timer_);

    bool notify_drained = false;

    {
        // 與 PlayUrl 使用相同的鎖定順序
        std::lock_guard<std::mutex> url_lock(url_task_mutex_);

        service_stopped_.store(true);
        url_playback_abort_.store(true);
        if (url_visualizer_queue_ != nullptr) {
            UrlVisualizerFrame wake_frame;
            xQueueOverwrite(url_visualizer_queue_, &wake_frame);
        }

        // 讓尚未輸出的舊 YouTube PCM 任務失效
        url_playback_generation_.fetch_add(1);

        audio_queue_cv_.notify_all();

        xEventGroupSetBits(event_group_,
                           AS_EVENT_AUDIO_TESTING_RUNNING |
                           AS_EVENT_WAKE_WORD_RUNNING |
                           AS_EVENT_AUDIO_PROCESSOR_RUNNING);

        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);

            ++playback_generation_;

            audio_encode_queue_.clear();
            audio_decode_queue_.clear();
            audio_playback_queue_.clear();
            url_playback_queue_.clear();
            url_pending_output_count_ = url_output_in_flight_ ? 1 : 0;
            audio_testing_queue_.clear();

            notify_drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
        }
    }

    // 不持有 url_task_mutex_ 或 audio_queue_mutex_ 時才呼叫 callback
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
    if (callbacks_.on_url_music_state) {
        callbacks_.on_url_music_state(false);
    }
}


bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (!codec_->input_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableInput(true);
    }

    if (codec_->input_sample_rate() != sample_rate) {
        data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
        if (input_resampler_ != nullptr) {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            uint32_t in_sample_num = data.size() / codec_->input_channels();
            uint32_t output_samples = 0;
            esp_ae_rate_cvt_get_max_out_sample_num(input_resampler_, in_sample_num,
                                                   &output_samples);
            auto resampled = std::vector<int16_t>(output_samples * codec_->input_channels());
            uint32_t actual_output = output_samples;
            esp_ae_rate_cvt_process(input_resampler_, (esp_ae_sample_t)data.data(), in_sample_num,
                                    (esp_ae_sample_t)resampled.data(), &actual_output);
            resampled.resize(actual_output * codec_->input_channels());
            data = std::move(resampled);
        }
    } else {
        data.resize(samples * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
    }

    last_input_time_ = std::chrono::steady_clock::now();
    debug_statistics_.input_count++;

#if CONFIG_USE_AUDIO_DEBUGGER
    if (audio_debugger_ == nullptr) {
        audio_debugger_ = std::make_unique<AudioDebugger>();
    }
    audio_debugger_->Feed(data);
#endif

    return true;
}

void AudioService::AudioInputTask() {
    constexpr EventBits_t kAudioInputActiveBits = AS_EVENT_AUDIO_TESTING_RUNNING |
                                                  AS_EVENT_WAKE_WORD_RUNNING |
                                                  AS_EVENT_AUDIO_PROCESSOR_RUNNING;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            event_group_, kAudioInputActiveBits | AS_EVENT_AUDIO_INPUT_STOP_REQUEST, pdFALSE,
            pdFALSE, portMAX_DELAY);

        if (service_stopped_.load()) {
            if (codec_->input_enabled()) {
                codec_->EnableInput(false);
            }
            break;
        }

        if (bits & AS_EVENT_AUDIO_INPUT_STOP_REQUEST) {
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

            bits = xEventGroupGetBits(event_group_);
            if ((bits & kAudioInputActiveBits) == 0) {
                // YouTube 播放期間保留麥克風電源，讓喚醒詞監聽可隨時重新啟動；
                // 但不代表要在沒有 WAKE_WORD / AUDIO_PROCESSOR event 時持續讀取資料。
                if (!url_music_active_.load() && codec_->input_enabled()) {
                    codec_->EnableInput(false);
                }
                continue;
            }
        }

        if (audio_input_need_warmup_.exchange(false)) {
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }

        if (bits & AS_EVENT_AUDIO_TESTING_RUNNING) {
            bool testing_queue_full = false;
            {
                std::lock_guard<std::mutex> lock(audio_queue_mutex_);
                testing_queue_full = audio_testing_queue_.full();
            }
            if (testing_queue_full) {
                ESP_LOGW(TAG, "Audio testing queue is full, stopping audio testing");
                EnableAudioTesting(false);
                continue;
            }
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            if (ReadAudioData(data, 16000, samples)) {
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToTestingQueue, std::move(data));
                continue;
            }
        }

        if (bits & (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
            int samples = 160;
            std::vector<int16_t> data;
            if (ReadAudioData(data, 16000, samples)) {
                mic_diag_.capture_frames.fetch_add(1, std::memory_order_relaxed);
                audio_engine_->Feed(std::move(data));

                // Low-rate diagnostic snapshot; no per-frame logging in the audio hot path.
                const int64_t now_us = esp_timer_get_time();
                int64_t last_us = mic_diag_.last_report_us.load(std::memory_order_relaxed);
                if (now_us - last_us >= 5000000 &&
                    mic_diag_.last_report_us.compare_exchange_strong(
                        last_us, now_us, std::memory_order_relaxed)) {
                    ESP_LOGI(TAG,
                             "MIC_PIPE bits=0x%lx capture=%lu read_fail=%lu afe_out=%lu vad_events=%lu opus=%lu enc_drop=%lu send_drop=%lu",
                             (unsigned long)xEventGroupGetBits(event_group_),
                             (unsigned long)mic_diag_.capture_frames.load(),
                             (unsigned long)mic_diag_.capture_read_failures.load(),
                             (unsigned long)mic_diag_.afe_output_frames.load(),
                             (unsigned long)mic_diag_.vad_speaking_events.load(),
                             (unsigned long)mic_diag_.opus_encoded_frames.load(),
                             (unsigned long)mic_diag_.encode_queue_drops.load(),
                             (unsigned long)mic_diag_.send_queue_drops.load());
                }
                continue;
            }
            mic_diag_.capture_read_failures.fetch_add(1, std::memory_order_relaxed);
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGW(TAG, "Audio input task stopped");
}

void AudioService::AudioOutputTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
            const bool voice_processing =
                (xEventGroupGetBits(event_group_) & AS_EVENT_AUDIO_PROCESSOR_RUNNING) != 0;
            const bool url_output_allowed = url_playback_paused_.load() || !voice_processing;
            return service_stopped_.load() || !audio_playback_queue_.empty() ||
                   (!url_playback_queue_.empty() && url_output_allowed);
        });
        if (service_stopped_.load()) {
            break;
        }

        // One physical I2S speaker: assistant/server playback has priority.
        // URL PCM remains in its own queue and is selected when the priority
        // queue is empty. Paused URL frames already queued are drained so
        // PauseUrl() can acknowledge a clean pause boundary.
        AudioTask task;
        if (!audio_playback_queue_.empty()) {
            task = std::move(audio_playback_queue_.front());
            audio_playback_queue_.pop_front();
        } else {
            task = std::move(url_playback_queue_.front());
            url_playback_queue_.pop_front();
        }
        output_in_flight_ = true;
        url_output_in_flight_ = task.is_url_music;
        audio_queue_cv_.notify_all();

        const bool stale_url_task = task.is_url_music &&
            task.url_generation != url_playback_generation_.load();
        if (task.is_url_music) {
            ESP_LOGD(TAG, "YouTube PCM frame=%lu generation=%lu",
                     (unsigned long)task.url_frame_sequence,
                     (unsigned long)task.url_generation);
        }
        lock.unlock();

        if (!stale_url_task) {
            if (!codec_->output_enabled()) {
                esp_timer_stop(audio_power_timer_);
                esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
                codec_->EnableOutput(true);
            }
            if (!task.is_url_music && task.playback_id != 0 && callbacks_.on_playback_progress) {
                callbacks_.on_playback_progress(task.playback_id, task.media_position_ms);
            }
            codec_->OutputData(task.pcm);
            if (task.is_url_music && !task.pcm.empty()) {
                // Advance from PCM actually submitted to I2S, never from HTTP/decoder
                // progress. Since this code runs only for an output frame, paused
                // buffering does not advance the lyric clock.
                const int sample_rate = codec_->output_sample_rate();
                if (sample_rate > 0) {
                    const uint32_t frame_ms = static_cast<uint32_t>(
                        (static_cast<uint64_t>(task.pcm.size()) * 1000ULL) /
                        static_cast<uint32_t>(sample_rate));
                    const uint32_t position_ms = url_playback_position_ms_.fetch_add(
                        frame_ms, std::memory_order_acq_rel) + frame_ms;
                    if (callbacks_.on_url_music_progress) {
                        callbacks_.on_url_music_progress(position_ms);
                    }
                    UpdateUrlMusicLyrics(position_ms);
                }
            }
            if (task.is_url_music && url_visualizer_queue_ != nullptr && !task.pcm.empty()) {
                UrlVisualizerFrame visual_frame;
                visual_frame.sample_rate = codec_->output_sample_rate();
                const size_t count = std::min(task.pcm.size(), visual_frame.samples.size());
                const size_t source_start = task.pcm.size() - count;
                const size_t target_start = visual_frame.samples.size() - count;
                std::copy(task.pcm.begin() + source_start, task.pcm.end(),
                          visual_frame.samples.begin() + target_start);
                // Non-blocking, latest-frame-wins. Never wait for display or analysis.
                xQueueOverwrite(url_visualizer_queue_, &visual_frame);
            }
            last_output_time_ = std::chrono::steady_clock::now();
            debug_statistics_.playback_count++;
        } else {
            ESP_LOGI(TAG, "Skip stale YouTube PCM: task=%lu current=%lu",
                     (unsigned long)task.url_generation,
                     (unsigned long)url_playback_generation_.load());
        }

        bool notify_drained = false;
        lock.lock();
#if CONFIG_USE_SERVER_AEC
        // Server AEC timestamps belong only to server-originated playback.
        // Never mix local YouTube PCM into the microphone/server timestamp FIFO.
        if (!task.is_url_music && task.timestamp > 0) {
            if (timestamp_queue_.full()) {
                timestamp_queue_.pop_front();
            }
            timestamp_queue_.push_back(task.timestamp);
        }
#endif
        output_in_flight_ = false;
        if (task.is_url_music) {
            url_output_in_flight_ = false;
            if (task.url_generation == url_playback_generation_.load() &&
                url_pending_output_count_ > 0) {
                --url_pending_output_count_;
            }
        }
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (notify_drained) {
            if (callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            if (callbacks_.on_url_music_state) {
                callbacks_.on_url_music_state(false);
            }
        }

    }
    ESP_LOGW(TAG, "Audio output task stopped");
}

void AudioService::OpusCodecTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
            return service_stopped_.load() || !audio_encode_queue_.empty() ||
                   (!audio_decode_queue_.empty() &&
                    audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE);
        });
        if (service_stopped_.load()) {
            break;
        }

        if (!audio_decode_queue_.empty() &&
            audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE) {
            auto packet = std::move(audio_decode_queue_.front());
            audio_decode_queue_.pop_front();
            decode_in_flight_ = true;
            const uint32_t generation = playback_generation_;
            audio_queue_cv_.notify_all();
            lock.unlock();

            AudioTask task;
            task.type = kAudioTaskTypeDecodeToPlaybackQueue;
            task.timestamp = packet->timestamp;
            task.playback_id = packet->playback_id;
            task.media_position_ms = packet->media_position_ms;

            SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
            bool decoded = false;
            if (opus_decoder_ != nullptr) {
                task.pcm.resize(decoder_frame_size_);
                esp_audio_dec_in_raw_t raw = {
                    .buffer = (uint8_t*)(packet->payload.data()),
                    .len = (uint32_t)(packet->payload.size()),
                    .consumed = 0,
                    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                };
                esp_audio_dec_out_frame_t out_frame = {
                    .buffer = (uint8_t*)(task.pcm.data()),
                    .len = (uint32_t)(task.pcm.size() * sizeof(int16_t)),
                    .decoded_size = 0,
                };
                esp_audio_dec_info_t dec_info = {};
                std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
                auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                decoder_lock.unlock();
                if (ret == ESP_AUDIO_ERR_OK) {
                    task.pcm.resize(out_frame.decoded_size / sizeof(int16_t));
                    if (decoder_sample_rate_ != codec_->output_sample_rate() &&
                        output_resampler_ != nullptr) {
                        uint32_t target_size = 0;
                        esp_ae_rate_cvt_get_max_out_sample_num(output_resampler_, task.pcm.size(),
                                                               &target_size);
                        std::vector<int16_t> resampled(target_size);
                        uint32_t actual_output = target_size;
                        esp_ae_rate_cvt_process(output_resampler_, (esp_ae_sample_t)task.pcm.data(),
                                                task.pcm.size(), (esp_ae_sample_t)resampled.data(),
                                                &actual_output);
                        resampled.resize(actual_output);
                        task.pcm = std::move(resampled);
                    }
                    decoded = true;
                } else {
                    ESP_LOGE(TAG, "Failed to decode audio after resize, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Audio decoder is not configured");
            }

            lock.lock();
            if (decoded && generation == playback_generation_ && !service_stopped_.load()) {
                audio_playback_queue_.push_back(std::move(task));
            }
            decode_in_flight_ = false;
            debug_statistics_.decode_count++;
            const bool notify_drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
            lock.unlock();
            if (notify_drained && callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            lock.lock();
        }
        if (!audio_encode_queue_.empty()) {
            auto task = std::move(audio_encode_queue_.front());
            audio_encode_queue_.pop_front();
            audio_queue_cv_.notify_all();
            lock.unlock();

            auto packet = std::make_unique<AudioStreamPacket>();
            packet->frame_duration = OPUS_FRAME_DURATION_MS;
            packet->sample_rate = 16000;
            packet->timestamp = task.timestamp;

            if (opus_encoder_ != nullptr && task.pcm.size() == encoder_frame_size_) {
                packet->payload.resize(encoder_outbuf_size_);
                esp_audio_enc_in_frame_t in = {
                    .buffer = (uint8_t*)(task.pcm.data()),
                    .len = (uint32_t)(encoder_frame_size_ * sizeof(int16_t)),
                };
                esp_audio_enc_out_frame_t out = {
                    .buffer = packet->payload.data(),
                    .len = (uint32_t)encoder_outbuf_size_,
                    .encoded_bytes = 0,
                };
                auto ret = esp_opus_enc_process(opus_encoder_, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    packet->payload.resize(out.encoded_bytes);

                    if (task.type == kAudioTaskTypeEncodeToSendQueue) {
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            if (audio_send_queue_.size() >= MAX_SEND_PACKETS_IN_QUEUE) {
                                audio_send_queue_.pop_front();
                                mic_diag_.send_queue_drops.fetch_add(1, std::memory_order_relaxed);
                            }
                            audio_send_queue_.push_back(std::move(packet));
                        }
                        if (callbacks_.on_send_queue_available) {
                            callbacks_.on_send_queue_available();
                        }
                    } else if (task.type == kAudioTaskTypeEncodeToTestingQueue) {
                        bool testing_queue_full = false;
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            testing_queue_full = !audio_testing_queue_.push_back(std::move(packet));
                        }
                        if (testing_queue_full && callbacks_.on_audio_testing_queue_full) {
                            callbacks_.on_audio_testing_queue_full();
                        }
                    }
                    debug_statistics_.encode_count++;
                    if (task.type == kAudioTaskTypeEncodeToSendQueue) {
                        mic_diag_.opus_encoded_frames.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG,
                         "Failed to encode audio: encoder not configured or invalid frame size "
                         "(got %u, expected %u)",
                         task.pcm.size(), encoder_frame_size_);
            }
            lock.lock();
        }
    }

    ESP_LOGW(TAG, "Opus codec task stopped");
}

void AudioService::SetDecodeSampleRate(int sample_rate, int frame_duration) {
    if (decoder_sample_rate_ == sample_rate && decoder_duration_ms_ == frame_duration) {
        return;
    }
    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
        opus_decoder_ = nullptr;
    }
    decoder_lock.unlock();
    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(sample_rate, frame_duration);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
        return;
    }
    decoder_sample_rate_ = sample_rate;
    decoder_duration_ms_ = frame_duration;
    decoder_frame_size_ = decoder_sample_rate_ / 1000 * frame_duration;

    auto codec = Board::GetInstance().GetAudioCodec();
    if (decoder_sample_rate_ != codec->output_sample_rate()) {
        ESP_LOGI(TAG, "Resampling audio from %d to %d", decoder_sample_rate_,
                 codec->output_sample_rate());
        if (output_resampler_ != nullptr) {
            esp_ae_rate_cvt_close(output_resampler_);
            output_resampler_ = nullptr;
        }
        esp_ae_rate_cvt_cfg_t output_resampler_cfg =
            RATE_CVT_CFG(decoder_sample_rate_, codec->output_sample_rate(), ESP_AUDIO_MONO);
        auto resampler_ret = esp_ae_rate_cvt_open(&output_resampler_cfg, &output_resampler_);
        if (output_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create output resampler, error code: %d", resampler_ret);
        }
    }
}

void AudioService::PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm) {
    AudioTask task;
    task.type = type;
    task.pcm = std::move(pcm);

    uint32_t dropped_total = 0;
    {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);

        if (type == kAudioTaskTypeEncodeToSendQueue && !timestamp_queue_.empty()) {
            task.timestamp = timestamp_queue_.front();
            timestamp_queue_.pop_front();
        }

        // Microphone uplink is independent of YouTube playback. Its lifetime
        // is controlled by the audio processor/state machine, not URL state.



        if (audio_encode_queue_.size() >= MAX_ENCODE_TASKS_IN_QUEUE) {
            audio_encode_queue_.pop_front();
            dropped_total = ++debug_statistics_.encode_drop_count;
            if (type == kAudioTaskTypeEncodeToSendQueue) {
                mic_diag_.encode_queue_drops.fetch_add(1, std::memory_order_relaxed);
            }
        }
        audio_encode_queue_.push_back(std::move(task));
        audio_queue_cv_.notify_all();
    }

    if (dropped_total > 0) {
        int64_t now = esp_timer_get_time();
        if (now - last_encode_drop_log_time_ >= 1000000) {
            last_encode_drop_log_time_ = now;
            ESP_LOGW(TAG, "Encode queue is full, dropping oldest frame (dropped %lu so far)",
                     (unsigned long)dropped_total);
        }
    }
}

bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait) {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    const uint32_t generation = playback_generation_;
    if (audio_decode_queue_.size() >= MAX_DECODE_PACKETS_IN_QUEUE) {
        if (wait) {
            audio_queue_cv_.wait(lock, [this, generation]() {
                return service_stopped_.load() || generation != playback_generation_ ||
                       audio_decode_queue_.size() < MAX_DECODE_PACKETS_IN_QUEUE;
            });
        } else {
            return false;
        }
    }
    if (service_stopped_.load() || generation != playback_generation_) {
        return false;
    }
    playback_drained_notified_ = false;
    audio_decode_queue_.push_back(std::move(packet));
    audio_queue_cv_.notify_all();
    return true;
}

bool AudioService::PlayPcm(std::vector<int16_t>&& pcm, int sample_rate, bool wait) {
    if (pcm.empty() || codec_ == nullptr) {
        return false;
    }
    if (sample_rate != codec_->output_sample_rate()) {
        ESP_LOGE(TAG, "PlayPcm sample-rate mismatch: got %d, expected %d", sample_rate,
                 codec_->output_sample_rate());
        return false;
    }

    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    const uint32_t url_generation = url_playback_generation_.load();

    // Keep decoded URL PCM in the URL-only queue while paused. HTTP/MP3 state
    // remains owned by UrlDecodeTask and is resumed without restarting it.
    // Use one wait loop for both pause handling and queue backpressure.
    while (!service_stopped_.load() && !url_playback_abort_.load() &&
           url_generation == url_playback_generation_.load()) {
        if (url_playback_paused_.load()) {
            url_decoder_paused_ = true;
            audio_queue_cv_.notify_all();
            if (callbacks_.on_playback_activity_changed) {
                callbacks_.on_playback_activity_changed();
            }
            audio_queue_cv_.wait(lock, [this, url_generation]() {
                return !url_playback_paused_.load() || service_stopped_.load() ||
                       url_playback_abort_.load() ||
                       url_generation != url_playback_generation_.load();
            });
            continue;
        }

        url_decoder_paused_ = false;
        if (!url_playback_queue_.full()) {
            break;
        }
        if (!wait) {
            return false;
        }

        audio_queue_cv_.wait(lock, [this, url_generation]() {
            return service_stopped_.load() || url_playback_abort_.load() ||
                   url_playback_paused_.load() ||
                   url_generation != url_playback_generation_.load() ||
                   !url_playback_queue_.full();
        });
    }
    url_decoder_paused_ = false;

    if (service_stopped_.load() || url_playback_abort_.load() ||
        url_generation != url_playback_generation_.load() || !url_stream_active_.load()) {
        return false;
    }

    AudioTask task;
    task.type = kAudioTaskTypePcmPlayback;
    task.pcm = std::move(pcm);
    task.is_url_music = true;
    task.url_generation = url_generation;
    task.url_frame_sequence = url_next_frame_sequence_++;
    if (!url_playback_queue_.push_back(std::move(task))) {
        return false;
    }
    ++url_pending_output_count_;
    playback_drained_notified_ = false;
    audio_queue_cv_.notify_all();
    return true;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (audio_send_queue_.empty()) {
        return nullptr;
    }
    auto packet = std::move(audio_send_queue_.front());
    audio_send_queue_.pop_front();
    audio_queue_cv_.notify_all();
    return packet;
}

void AudioService::EncodeWakeWord() {
    if (audio_engine_) {
        audio_engine_->EncodeWakeWordData();
    }
}

const std::string& AudioService::GetLastWakeWord() const {
    static const std::string empty;
    return audio_engine_ ? audio_engine_->GetLastDetectedWakeWord() : empty;
}

std::vector<std::string> AudioService::GetWakeWords() const {
    return audio_engine_initialized_ ? audio_engine_->GetWakeWords() : std::vector<std::string>{};
}

std::unique_ptr<AudioStreamPacket> AudioService::PopWakeWordPacket() {
    auto packet = std::make_unique<AudioStreamPacket>();
    if (audio_engine_ && audio_engine_->GetWakeWordOpus(packet->payload)) {
        return packet;
    }
    return nullptr;
}

void AudioService::EnableWakeWordDetection(bool enable) {
    ESP_LOGD(TAG, "%s wake word detection", enable ? "Enabling" : "Disabling");
    if (enable) {
        if (!InitializeAudioEngine()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
#if !(CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31)
        auto* lite_engine = static_cast<LiteAudioEngine*>(audio_engine_.get());
        if (!lite_engine->RestoreWakeWordResources()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
#endif
        if (!audio_engine_->HasWakeWord()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableWakeWordDetection(true);
        xEventGroupSetBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableWakeWordDetection(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    }
}

void AudioService::ReleaseWakeWordResources() {
#if !(CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31)
    if (!audio_engine_initialized_) {
        return;
    }
    if (xEventGroupGetBits(event_group_) &
        (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
        ESP_LOGW(TAG, "Cannot release WakeNet while the audio engine is active");
        return;
    }
    static_cast<LiteAudioEngine*>(audio_engine_.get())->ReleaseWakeWordResources();
#endif
}

void AudioService::EnableVoiceProcessing(bool enable) {
    ESP_LOGI(TAG, "MIC_PIPE processor_request=%s bits_before=0x%lx",
             enable ? "ON" : "OFF",
             (unsigned long)xEventGroupGetBits(event_group_));
    ESP_LOGD(TAG, "%s voice processing", enable ? "Enabling" : "Disabling");

    if (enable) {
        if (!InitializeAudioEngine()) {
            ESP_LOGE(TAG, "MIC_PIPE processor_init_failed");
            return;
        }
        ResetDecoder();
        audio_input_need_warmup_ = true;
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableVoiceProcessing(true);
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
        ESP_LOGI(TAG, "MIC_PIPE processor_event=ON bits=0x%lx",
                 (unsigned long)xEventGroupGetBits(event_group_));
        audio_queue_cv_.notify_all();
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableVoiceProcessing(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
        ESP_LOGI(TAG, "MIC_PIPE processor_event=OFF bits=0x%lx",
                 (unsigned long)xEventGroupGetBits(event_group_));
        audio_queue_cv_.notify_all();
    }
}

void AudioService::EnableAudioTesting(bool enable) {
    ESP_LOGI(TAG, "%s audio testing", enable ? "Enabling" : "Disabling");
    if (enable) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        audio_decode_queue_.clear();
        audio_decode_queue_.swap(audio_testing_queue_);
        if (!audio_decode_queue_.empty()) {
            playback_drained_notified_ = false;
        }
        audio_queue_cv_.notify_all();
    }
}

void AudioService::EnableDeviceAec(bool enable) {
    ESP_LOGI(TAG, "%s device AEC", enable ? "Enabling" : "Disabling");
    device_aec_enabled_ = enable;

    if (audio_engine_initialized_) {
        audio_engine_->EnableDeviceAec(enable);
    } else {
        ESP_LOGI(TAG, "Deferring AEC change until the audio engine is initialized");
    }
}

void AudioService::SetCallbacks(AudioServiceCallbacks& callbacks) { callbacks_ = callbacks; }

void AudioService::PlaySound(const std::string_view& ogg) {
    if (!codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableOutput(true);
    }

    const auto* buf = reinterpret_cast<const uint8_t*>(ogg.data());
    size_t size = ogg.size();

    auto demuxer = std::make_unique<OggDemuxer>();
    demuxer->OnPacket(
        [this](const uint8_t* data, int sample_rate, int frame_duration_ms, size_t size) {
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = frame_duration_ms;
            packet->payload.resize(size);
            std::memcpy(packet->payload.data(), data, size);
            PushPacketToDecodeQueue(std::move(packet), true);
        });
    demuxer->Reset();
    demuxer->Process(buf, size);
}

bool AudioService::IsIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.empty() && IsPlaybackDrainedLocked() && audio_testing_queue_.empty();
}

bool AudioService::IsPlaybackIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return IsPlaybackDrainedLocked();
}

bool AudioService::IsPlaybackIdleForListening() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return IsPlaybackIdleForListeningLocked();
}

void AudioService::ResetDecoder() {
    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
        std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
        if (opus_decoder_ != nullptr) {
            esp_opus_dec_reset(opus_decoder_);
        }
        decoder_lock.unlock();
        timestamp_queue_.clear();
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        // URL queue and its generation/counters are independent of the
        // incoming Opus decoder reset.
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::IsPlaybackDrainedLocked() const {
    return audio_decode_queue_.empty() &&
           audio_playback_queue_.empty() &&
           url_playback_queue_.empty() &&
           !decode_in_flight_ &&
           !output_in_flight_ &&
           !url_stream_active_.load();
}

bool AudioService::IsPlaybackIdleForListeningLocked() const {
    // The URL stream may stay alive for pause/resume. It is safe to restart
    // microphone processing only after the decoder has acknowledged pause
    // and every URL PCM frame has left the queue and speaker output path.
    const bool url_quiescent =
        !url_stream_active_.load() ||
        (url_playback_paused_.load() &&
         url_decoder_paused_ &&
         url_playback_queue_.empty() &&
         url_pending_output_count_ == 0 &&
         !url_output_in_flight_);

    return audio_decode_queue_.empty() &&
           audio_playback_queue_.empty() &&
           url_playback_queue_.empty() &&
           !decode_in_flight_ &&
           !output_in_flight_ &&
           url_pending_output_count_ == 0 &&
           url_quiescent;
}

bool AudioService::MarkPlaybackDrainedLocked() {
    if (!IsPlaybackDrainedLocked()) {
        return false;
    }

    // URL 解碼已結束，而且最後一段 PCM 已經播放完成。
    url_music_active_.store(false);

    if (playback_drained_notified_) {
        return false;
    }

    playback_drained_notified_ = true;
    return true;
}

void AudioService::CheckAndUpdateAudioPowerState() {
    auto now = std::chrono::steady_clock::now();
    auto input_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time_).count();
    auto output_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_output_time_).count();
    // YouTube 播放期間需保留麥克風電源供喚醒詞使用；
    // 但 AudioInputTask 仍只依 WAKE_WORD / AUDIO_PROCESSOR event 決定何時讀取。
    if (!url_music_active_.load() &&
        input_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->input_enabled()) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);
    }
    if (output_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->output_enabled()) {
        if (!(codec_->duplex() && codec_->input_enabled())) {
            codec_->EnableOutput(false);
        }
    }
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
    }
}

void AudioService::SetModelsList(srmodel_list_t* models_list) {
    if (audio_engine_initialized_ && models_list_ != models_list) {
        ESP_LOGW(TAG, "Ignoring speech model replacement after audio engine initialization");
        return;
    }
    models_list_ = models_list;
}

bool AudioService::IsAfeWakeWord() {
    return audio_engine_initialized_ && audio_engine_->IsAfeWakeWord();
}

bool AudioService::HasAecReference() const {
    return codec_ != nullptr && codec_->input_reference();
}

bool AudioService::InitializeAudioEngine() {
    if (!audio_engine_) {
        return false;
    }
    if (audio_engine_initialized_) {
        return true;
    }
    if (!audio_engine_->Initialize(codec_, OPUS_FRAME_DURATION_MS, models_list_)) {
        ESP_LOGE(TAG, "Failed to initialize audio engine");
        return false;
    }
    audio_engine_initialized_ = true;
    audio_engine_->EnableDeviceAec(device_aec_enabled_);
    return true;
}