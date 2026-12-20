#include <array>
#include "application.h"
#include "alarm/alarm_mcp_tools.h"
#include "alarm/alarm_schedule.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "mqtt_protocol.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"

#include <driver/gpio.h>
#include "esp_psram.h"
#include "esp_heap_caps.h"
#include <esp_log.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <ctime>

#define TAG "Application"

// Docker alarm server base URL. Used to fetch a spoken reminder when an
// alarm was created device-side only (no audio_url from alarm_create).
// Change this if the Docker host LAN IP differs.
static constexpr const char* kAlarmTtsBaseUrl = "http://192.168.8.188:8090";

static std::string BuildAlarmTtsUrl(const Alarm& alarm);

static std::string UrlEncode(const std::string& input) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size() * 3);
    for (unsigned char ch : input) {
        if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('%');
            out.push_back(kHex[ch >> 4]);
            out.push_back(kHex[ch & 0x0F]);
        }
    }
    return out;
}

static std::string BuildAlarmTtsUrl(const Alarm& alarm) {
    std::string spoken = !alarm.message.empty() ? alarm.message : alarm.name;
    if (spoken.empty()) {
        spoken = "鬧鐘時間到了";
    }
    return std::string(kAlarmTtsBaseUrl) + "/alarm/tts.ogg?text=" +
           UrlEncode("鬧鐘提醒，" + spoken + "。現在時間" +
                     std::to_string(alarm.hour) + "點" +
                     std::to_string(alarm.minute) + "分。");
}

static std::string NormalizeYoutubeGuardAsrText(const std::string& input) {
    std::string result;
    result.reserve(input.size());
    for (unsigned char ch : input) {
        if (ch < 0x80) {
            if (std::isalnum(ch)) {
                result.push_back(static_cast<char>(std::tolower(ch)));
            }
        } else {
            result.push_back(static_cast<char>(ch));
        }
    }

    // Remove common Chinese punctuation so "小芳同學。" still matches the
    // wake phrase and short noise/filler transcripts are compared consistently.
    const char* punctuation[] = {
        "，", "。", "！", "？", "、", "；", "：", "「", "」",
        "『", "』", "（", "）", "【", "】", "…", "—"
    };
    for (const char* mark : punctuation) {
        size_t pos = 0;
        const size_t mark_len = std::strlen(mark);
        while ((pos = result.find(mark, pos)) != std::string::npos) {
            result.erase(pos, mark_len);
        }
    }
    return result;
}


static bool IsYoutubeStopCommand(const std::string& transcript) {
    const std::string text =
        NormalizeYoutubeGuardAsrText(transcript);

    static const char* commands[] = {
        "停止",
        "停止音樂",
        "音樂停止",
        "音乐停止",
        "音乐停止播放",
        "音樂停止播放",
        "停播",
        "停止播放",
        "停止播放音樂",
        "停止播放音乐",
        "不要播放",
        "不要再播放",
        "關掉音樂",
        "关闭音乐",
        "音樂停了",
        "音乐停了",
        "音樂停一下",
        "音乐停一下"
    };

    for (const char* command : commands) {
        if (text == command) {
            return true;
        }
    }

    return false;
}


static size_t CountUtf8CodePoints(const std::string& text) {
    size_t count = 0;
    for (unsigned char ch : text) {
        if ((ch & 0xC0) != 0x80) {
            ++count;
        }
    }
    return count;
}

static bool IsLikelyYoutubeWakeUserUtterance(
    const std::string& transcript,
    const std::string& wake_word) {
    const std::string normalized = NormalizeYoutubeGuardAsrText(transcript);
    if (normalized.empty()) {
        return false;
    }

    const std::string normalized_wake_word =
        NormalizeYoutubeGuardAsrText(wake_word);
    if (!normalized_wake_word.empty() && normalized == normalized_wake_word) {
        return false;
    }

    // The configured wake phrase may be stored as a model command ID or
    // romanized label on some boards. Always reject the visible wake phrase.
    static const char* kWakeWordAliases[] = {
        "小芳同學", "小芳同学"
    };
    for (const char* alias : kWakeWordAliases) {
        if (normalized == alias) {
            return false;
        }
    }

    // Short acknowledgements and vocal fillers are common false ASR results
    // caused by ambient sounds. They are not treated as a user command.
    static const char* kNonCommandTranscripts[] = {
        "嗯", "啊", "喔", "哦", "欸", "诶", "喂", "在", "好", "好的"
    };
    for (const char* filler : kNonCommandTranscripts) {
        if (normalized == filler) {
            return false;
        }
    }

    // A one-character transcript is too weak to distinguish speech from noise.
    // Two or more UTF-8 characters allow short commands such as "播放".
    return CountUtf8CodePoints(normalized) >= 2;
}



void PrintPsramInfo()
{
    size_t psram_size = esp_psram_get_size();

    size_t total = heap_caps_get_total_size(
        MALLOC_CAP_SPIRAM
    );

    size_t free = heap_caps_get_free_size(
        MALLOC_CAP_SPIRAM
    );

    size_t largest = heap_caps_get_largest_free_block(
        MALLOC_CAP_SPIRAM
    );

    ESP_LOGI(TAG, "Physical PSRAM: %u KB",
        (unsigned)(psram_size / 1024));

    ESP_LOGI(TAG, "Total PSRAM: %u KB",
        (unsigned)(total / 1024));

    ESP_LOGI(TAG, "Free PSRAM: %u KB",
        (unsigned)(free / 1024));

    ESP_LOGI(TAG, "Largest block: %u KB",
        (unsigned)(largest / 1024));
}

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

PrintPsramInfo();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);

    // A wake acknowledgement should not leave an empty conversation open
    // indefinitely. The timer starts only after the acknowledgement TTS ends.
    esp_timer_create_args_t youtube_wake_timeout_args = {
        .callback = [](void* arg) {
            auto* app = static_cast<Application*>(arg);
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_YOUTUBE_WAKE_TIMEOUT);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "youtube_wake_timeout",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&youtube_wake_timeout_args, &youtube_wake_timeout_timer_);

    // Normal conversation: do not leave the device listening forever when no
    // STT transcript is returned by the server. The timeout starts only after
    // microphone listening has actually been enabled.
    esp_timer_create_args_t listening_no_stt_timeout_args = {
        .callback = [](void* arg) {
            auto* app = static_cast<Application*>(arg);
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_LISTENING_NO_STT_TIMEOUT);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "listen_no_stt_timeout",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&listening_no_stt_timeout_args, &listening_no_stt_timeout_timer_);

    // Some server sessions omit tts/stop. Once wake-ack audio has arrived,
    // periodically check whether its decoded/output queues have drained.
    esp_timer_create_args_t youtube_wake_ack_drain_args = {
        .callback = [](void* arg) {
            auto* app = static_cast<Application*>(arg);
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_YOUTUBE_WAKE_ACK_DRAIN_CHECK);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "yt_wake_ack_drain",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&youtube_wake_ack_drain_args, &youtube_wake_ack_drain_timer_);
}

Application::~Application() {
    notify_player_.Stop();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    if (youtube_wake_timeout_timer_ != nullptr) {
        esp_timer_stop(youtube_wake_timeout_timer_);
        esp_timer_delete(youtube_wake_timeout_timer_);
    }
    if (listening_no_stt_timeout_timer_ != nullptr) {
        esp_timer_stop(listening_no_stt_timeout_timer_);
        esp_timer_delete(listening_no_stt_timeout_timer_);
    }
    if (youtube_wake_ack_drain_timer_ != nullptr) {
        esp_timer_stop(youtube_wake_ack_drain_timer_);
        esp_timer_delete(youtube_wake_ack_drain_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Pins Asia/Taipei and restores persisted alarms before anything
    // renders local time or the clock timer starts ticking.
    alarm_manager_.Load();
    alarm_manager_.SetCallbacks({
        .on_start = [this](const Alarm& alarm) { return HandleAlarmStart(alarm); },
        .on_ring_repeat =
            [this](const Alarm& alarm, int ring_index) {
                HandleAlarmRingRepeat(alarm, ring_index);
            },
        .on_finished =
            [this](const Alarm& alarm, AlarmFinishReason reason) {
                HandleAlarmFinished(alarm, reason);
            },
    });

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_activity_changed = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    callbacks.on_url_music_spectrum = [](const std::array<uint8_t, 12>& levels) {
        auto display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
            display->SetMusicVisualizer(levels, true);
        }
    };
    callbacks.on_url_music_lyrics = [](const std::string& current, const std::string& next) {
        auto display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
            // This board's chat label is single-line scrolling
            // (CONFIG_USE_MULTILINE_CHAT_MESSAGE off, fixed-height
            // bottom bar), so a "current\nnext" string would clip
            // the second line. Show the current cue; before the
            // first cue, preview the upcoming line instead.
            const std::string& line = current.empty() ? next : current;
            display->SetChatMessage("system", line.c_str());
        }
    };
    callbacks.on_url_music_state = [](bool active) {
        auto display = Board::GetInstance().GetDisplay();

        if (display != nullptr) {
            static const std::array<uint8_t, 12> empty_levels{};

            // 控制頻譜顯示
            display->SetMusicVisualizer(empty_levels, active);

            // 音樂停止時清除歌名
            if (!active) {
                display->SetChatMessage("system", "");
            }
        }
    };
    audio_service_.SetCallbacks(callbacks);

    // Load local fonts, images and speech models before starting the network. A pending
    // update must finish first: these resources can reference the partition being rewritten.
    {
        Settings settings("assets", false);
        if (settings.GetString("download_url").empty()) {
            CheckAssetsVersion();
        }
    }

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        state_changed_from_.store(old_state);
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
    RegisterAlarmMcpTools(alarm_manager_);
    // Registration is complete here, so this is the only place the whole inventory exists.
    // It is logged because a server that accepts a bounded number of tools drops the rest
    // quietly: the only sign on this device was an alert at boot and a sad face, which is
    // easy to see and hard to connect to a tool list.
    mcp_server.LogToolInventory();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    main_task_handle_ = xTaskGetCurrentTaskHandle();
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT |
        MAIN_EVENT_PROTOCOL_PENDING | MAIN_EVENT_YOUTUBE_WAKE_ASR_VALID |
        MAIN_EVENT_YOUTUBE_WAKE_TIMEOUT | MAIN_EVENT_LISTENING_NO_STT_TIMEOUT |
        MAIN_EVENT_YOUTUBE_WAKE_ACK_DRAIN_CHECK;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            if (GetDeviceState() == kDeviceStateNotifying && !alarm_manager_.IsRinging()) {
                StopNotification();
            }
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
                // MQTT 已關閉，而且 YouTube 播放佇列已完全清空
                if (youtube_waiting_for_drain_.load() &&
                    (!protocol_ || !protocol_->IsAudioChannelOpened())) {

                    youtube_waiting_for_drain_.store(false);

                    ESP_LOGI(TAG, "YouTube playback drained, restore WiFi LOW_POWER");
                    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                }
            }
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdleForListening()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if ((bits & MAIN_EVENT_PROTOCOL_PENDING) && protocol_) {
            protocol_->ProcessPending();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
                    // Drop the remaining packets. Leaving them in the queue would
                    // stall the Opus codec task (it waits for queue space), which in
                    // turn deadlocks the whole audio input pipeline, as no new
                    // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        // A valid server ASR transcript takes priority over a timeout event
        // received in the same event-loop iteration.
        if (bits & MAIN_EVENT_YOUTUBE_WAKE_ASR_VALID) {
            if (youtube_wake_guard_active_.load() && youtube_wake_asr_valid_.load()) {
                ESP_LOGI(TAG, "YouTube wake guard cancelled: valid ASR text received");
                StopYoutubeWakeGuard();
            }
        }

        if (bits & MAIN_EVENT_YOUTUBE_WAKE_TIMEOUT) {
            HandleYoutubeWakeTimeout();
        }

        if (bits & MAIN_EVENT_YOUTUBE_WAKE_ACK_DRAIN_CHECK) {
            HandleYoutubeWakeAckDrainCheck();
        }

        if (bits & MAIN_EVENT_LISTENING_NO_STT_TIMEOUT) {
            HandleListeningNoSttTimeout();
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            // Deferred listening start may miss its PLAYBACK_DRAINED
            // event when music is paused (queue already empty, no new
            // drain event fires), leaving the mic off for the whole
            // wake-guard window. Re-check once a second.
            if (pending_listening_start_ &&
                GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdleForListening()) {
                pending_listening_start_ = false;
                ESP_LOGI(TAG, "Deferred listening start (clock tick recheck)");
                StartListeningAudio();
            }
            alarm_manager_.Tick(static_cast<int64_t>(std::time(nullptr)),
                                esp_timer_get_time() / 1000000);
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();
            // Pre-warm the server TTS cache ~2 minutes before an alarm
            // is due, so the due-time fetch is instant instead of
            // waiting seconds for edge-tts generation.
            {
                const int64_t now_epoch = static_cast<int64_t>(std::time(nullptr));
                for (const auto& alarm : alarm_manager_.List()) {
                    const int64_t trigger = alarm.snooze_until_epoch != 0
                                                ? alarm.snooze_until_epoch
                                                : alarm.next_trigger_epoch;
                    if (!alarm.enabled || !alarm.audio_url.empty() || trigger == 0 ||
                        trigger - now_epoch > 150 || trigger <= now_epoch ||
                        alarm_warmed_[alarm.id] == trigger) {
                        continue;
                    }
                    alarm_warmed_[alarm.id] = trigger;
                    struct WarmRequest { Application* app; uint32_t id; std::string url; };
                    auto* url = new WarmRequest{this, alarm.id, BuildAlarmTtsUrl(alarm)};
                    ESP_LOGI(TAG, "Pre-warming TTS for alarm %lu",
                             static_cast<unsigned long>(alarm.id));
                    xTaskCreate(
                        [](void* arg) {
                            auto* req = static_cast<WarmRequest*>(arg);
                            auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
                            if (http) {
                                http->SetTimeout(30000);
                                if (http->Open("GET", req->url)) {
                                    std::string bytes;
                                    std::array<char, 1024> buffer;
                                    while (bytes.size() < 256 * 1024) {
                                        auto size = http->Read(buffer.data(), buffer.size());
                                        if (!size || *size == 0) {
                                            break;
                                        }
                                        bytes.append(buffer.data(), *size);
                                    }
                                    if (!bytes.empty()) {
                                        std::lock_guard<std::mutex> lock(
                                            req->app->alarm_tts_cache_mutex_);
                                        req->app->alarm_tts_cache_[req->id] = std::move(bytes);
                                        ESP_LOGI(TAG, "Cached TTS for alarm %lu (%u bytes)",
                                                 static_cast<unsigned long>(req->id),
                                                 static_cast<unsigned>(
                                                     req->app->alarm_tts_cache_[req->id].size()));
                                    }
                                }
                                http->Close();
                            }
                            delete req;
                            vTaskDelete(nullptr);
                        },
                        "alarm_tts_warm", 4096, url, 1, nullptr);
                }
            }
            // Watchdog: alarm TTS must never wedge the Notifying state
            // (a stuck fetch/playback once blocked a second alarm for
            // minutes). Force the local-ring fallback after 45 s.
            if (alarm_notification_active_ && alarm_notification_started_ != 0 &&
                esp_timer_get_time() / 1000000 - alarm_notification_started_ > 45) {
                ESP_LOGW(TAG, "Alarm TTS watchdog fired; falling back to local ring");
                alarm_notification_started_ = 0;
                notify_player_.Stop();
                audio_service_.ResetDecoder();
                HandleNotificationFinished(notification_playback_id_, false);
            }
            if (alarm_manager_.IsActive() || alarm_notification_active_) {
                // Alarm animation: blink the status and emotion each
                // second so the ringing state is obvious at a glance.
                const bool phase = (clock_ticks_ % 2) == 0;
                display->SetStatus(phase ? "!! 鬧鐘 !!" : "鬧鐘");
            }

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
            }
        }
        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    // SNTP keeps the alarm clock correct across reboots; OTA server_time
    // remains as a fallback if SNTP is unreachable.
    alarm_manager_.StartTimeSync();
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected. A locally
    // ringing alarm deliberately keeps ringing: it is the offline fallback.
    auto state = GetDeviceState();
    if (state == kDeviceStateNotifying && notify_player_.IsBusy() &&
        !alarm_manager_.IsRinging()) {
        StopNotification();
    }
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    // Protocol start may have already raised MAIN_EVENT_ERROR. Do not replace
    // that alert with the "ready" UI/sound — the main loop can process both
    // events back-to-back because the activation task is lower priority.
    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
    if (!has_error) {
        auto display = Board::GetInstance().GetDisplay();
        std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
    }

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!has_error) {
        Schedule([this]() {
            // Play the success sound to indicate the device is ready
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    // "robot_2" is declared only by a board shipping its own pack: esp-vocat maps it to
    // neutral.eaf, and the rgb-matrix display special-cases the string. None of the shared
    // esp_emote_assets packs (320_240, 360_360, 1024_600) declares it, so on every board that
    // uses one this call fails, logs two errors and leaves whatever face was already up.
    // Fall back to an emotion all three packs do declare.
    if (!display->SetEmotion("robot_2")) {
        display->SetEmotion("neutral");
    }
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10;  // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        auto check = ota_->CheckVersion();
        if (!check) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            const auto& err = check.error();
            char error_message[160];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "%s", err.ToString().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "%s", err.Message());
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "%s", err.Message());
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay,
                     retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2;  // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10;  // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;  // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() { DismissAlert(); });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (GetDeviceState() == kDeviceStateSpeaking) {
            const bool is_youtube_wake_ack = youtube_wake_guard_active_.load() &&
                                             youtube_wake_ack_pending_.load();
            if (audio_service_.PushPacketToDecodeQueue(std::move(packet)) &&
                is_youtube_wake_ack) {
                youtube_wake_ack_audio_seen_.store(true);
                youtube_wake_ack_last_audio_us_.store(esp_timer_get_time());
                if (youtube_wake_ack_drain_timer_ != nullptr &&
                    !esp_timer_is_active(youtube_wake_ack_drain_timer_)) {
                    const esp_err_t timer_err = esp_timer_start_periodic(
                        youtube_wake_ack_drain_timer_, 250 * 1000);
                    if (timer_err != ESP_OK) {
                        ESP_LOGE(TAG, "Failed to start YouTube wake ACK drain watcher: %s",
                                 esp_err_to_name(timer_err));
                    } else {
                        ESP_LOGI(TAG,
                            "YouTube wake ACK audio received; monitor playback drain as tts/stop fallback");
                    }
                }
            }
        }
    });

    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol_->OnAudioChannelClosed([this, &board]() {

        youtube_play_reply_pending_.store(false);
        // 先設定旗標，避免歌曲剛好播完時漏掉完成事件
        youtube_waiting_for_drain_.store(true);

        if (audio_service_.IsUrlMusicActive()) {
            // YouTube 還在播放，維持 Wi-Fi 全速模式
            ESP_LOGI(TAG, "YouTube still playing, keep WiFi PERFORMANCE");
            board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        } else {
            // YouTube 已經播完，不必繼續維持全速
            youtube_waiting_for_drain_.store(false);
            ESP_LOGI(TAG, "YouTube already drained, restore WiFi LOW_POWER");
            board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        }

        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            // 對話通道關閉時，若 YouTube 仍在播放，保留歌曲資訊。
            // 歌曲結束後由 on_url_music_state(false) 負責清除。
            if (!audio_service_.IsUrlMusicActive()) {
                display->SetChatMessage("system", "");
            }
            SetDeviceState(kDeviceStateIdle);
        });
    });

    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
        if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            // Optional alarm_id links this server-pushed reminder to a
            // device alarm so the local ring does not announce it twice.
            uint32_t alarm_id = 0;
            auto alarm_id_json = cJSON_GetObjectItem(root, "alarm_id");
            if (cJSON_IsNumber(alarm_id_json) && alarm_id_json->valuedouble > 0 &&
                alarm_id_json->valuedouble <=
                    static_cast<double>(std::numeric_limits<uint32_t>::max())) {
                alarm_id = static_cast<uint32_t>(alarm_id_json->valuedouble);
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles), alarm_id]() mutable {
                // Server TTS takes priority over a local ring already in
                // progress for the same alarm.
                if (alarm_id != 0 && alarm_manager_.IsRinging() &&
                    alarm_manager_.ActiveAlarmId() == alarm_id) {
                    alarm_manager_.StopRinging(AlarmFinishReason::kServerAudio);
                }
                if (StartNotification(std::move(url), std::move(subtitles), alarm_id) &&
                    alarm_id != 0) {
                    alarm_manager_.MarkServerNotified(
                        alarm_id, static_cast<int64_t>(std::time(nullptr)));
                }
            });
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                return;
            }
            // Allow the initial server acknowledgement after the wake phrase.
            // Later TTS stays blocked until a real user utterance is recognized.
            if (youtube_wake_guard_active_.load() &&
                !youtube_wake_asr_valid_.load() &&
                !youtube_wake_ack_pending_.load()) {
                ESP_LOGW(TAG,
                    "YouTube wake guard: suppressing TTS after wake acknowledgement");
                return;
            }
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this]() {
                    aborted_ = false;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {

                    // YouTube MCP 已成功啟動歌曲；確認語音播完就結束本次 AI 對話。
                    // CloseAudioChannel 只關閉 MQTT/UDP 對話通道，不會停止 URL 音樂解碼與播放。
                    if (youtube_play_reply_pending_.exchange(false)) {
                        if (audio_service_.IsUrlMusicActive() && protocol_ &&
                            protocol_->IsAudioChannelOpened()) {
                            ESP_LOGI(TAG,
                                "YouTube playback acknowledgement finished; close conversation, keep music playing");
                            StopYoutubeWakeGuard();
                            protocol_->CloseAudioChannel(true);
                            return;
                        }
                        ESP_LOGW(TAG,
                            "YouTube playback reply finished but music/channel is no longer active; use normal TTS stop");
                    }

                    // Prefer the server's tts/stop event. If it was omitted,
                    // HandleYoutubeWakeAckDrainCheck() completes the same transition
                    // after the received TTS audio has actually drained.
                    const bool completed_youtube_ack = CompleteYoutubeWakeAcknowledgement();

                    // 一般對話維持原本行為；YouTube ACK helper 已完成時也沿用相同狀態規則。
                    if (!completed_youtube_ack && GetDeviceState() == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp]() {
                        display->AddTextGlyphs(glyphs, bpp);
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");

            if (!cJSON_IsString(text)) {
                ESP_LOGW(TAG, "STT_RX_ERROR: missing or invalid text field");
                return;
            }

            const std::string recognized_text(text->valuestring);

            // =====================================================
            // YouTube STOP 語音指令
            // 必須在 Wake Guard 提前 return 之前執行
            // =====================================================
            if (audio_service_.IsUrlMusicActive() &&
                IsYoutubeStopCommand(recognized_text)) {

                ESP_LOGW(TAG, "YOUTUBE_STOP_COMMAND: %s",
                        recognized_text.c_str());

                audio_service_.StopUrl();

                youtube_play_reply_pending_.store(false);
                youtube_waiting_for_drain_.store(false);

                Schedule([display, message = recognized_text]() {
                    display->SetChatMessage("user", message.c_str());
                });

                return;
            }

            if (!recognized_text.empty()) {
                youtube_play_reply_pending_.store(false);
            }
            const bool has_valid_asr_text = IsLikelyYoutubeWakeUserUtterance(
                recognized_text, youtube_wake_word_text_);
            if (!recognized_text.empty() &&
                (!youtube_wake_guard_active_.load() || has_valid_asr_text)) {
                listening_no_stt_asr_received_.store(true);
                if (listening_no_stt_timeout_timer_ != nullptr) {
                    esp_timer_stop(listening_no_stt_timeout_timer_);
                }
                ESP_LOGI(TAG, "LISTEN_NO_STT: cancelled by STT transcript");
            }
            ESP_LOGI(TAG, "STT_RX: text_len=%u youtube_guard_candidate=%d",
                (unsigned)recognized_text.size(), has_valid_asr_text ? 1 : 0);

            // A wake-word transcript or a short filler/noise-like result must
            // not cancel the guard. Only a plausible user utterance from server
            // ASR is accepted; VAD events alone do not count as user input.
            if (youtube_wake_guard_active_.load() && !has_valid_asr_text) {
                if (youtube_wake_ack_pending_.load()) {
                    ESP_LOGI(TAG,
                        "YouTube wake guard: ignored wake-word ASR; keep acknowledgement");
                } else {
                    ESP_LOGW(TAG,
                        "YouTube wake guard: rejected noise ASR; aborting server reply");
                    if (protocol_ && protocol_->IsAudioChannelOpened()) {
                        protocol_->SendAbortSpeaking(kAbortReasonWakeWordDetected);
                    }
                }
                return; // Do not display or treat this transcript as user input.
            }

            if (has_valid_asr_text && youtube_wake_guard_active_.load()) {
                youtube_wake_asr_valid_.store(true);
                youtube_wake_ack_pending_.store(false);
                youtube_wake_ack_audio_seen_.store(false);
                if (youtube_wake_ack_drain_timer_ != nullptr) {
                    esp_timer_stop(youtube_wake_ack_drain_timer_);
                }
                xEventGroupSetBits(event_group_, MAIN_EVENT_YOUTUBE_WAKE_ASR_VALID);
            }

            {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    display->AddTextGlyphs(glyphs, bpp);
                    display->SetChatMessage("user", message.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            CJsonStringUniquePtr root_json(cJSON_PrintUnformatted(root));
            ESP_LOGI(TAG, "Received custom message: %s", root_json ? root_json.get() : "");
            if (cJSON_IsObject(payload)) {
                CJsonStringUniquePtr payload_json(cJSON_PrintUnformatted(payload));
                if (payload_json) {
                    Schedule([this, display, payload_str = std::string(payload_json.get())]() {
                        display->SetChatMessage("system", payload_str.c_str());
                    });
                }
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error)
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() { ContinueOpenAudioChannel(kListeningModeManualStop); });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (!protocol_) {
        // Offline: there is no conversation to start, but the wake word
        // must still silence a ringing alarm.
        if (GetDeviceState() == kDeviceStateNotifying && alarm_manager_.IsActive()) {
            ESP_LOGI(TAG, "Wake word stops alarm (offline, no protocol)");
            StopNotification();
        }
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    // During YouTube playback, keep the wake-word conversation open until the
    // user provides a valid utterance. No automatic six-second timeout.
    const bool woke_during_url_music = audio_service_.IsUrlMusicActive();
    if (woke_during_url_music) {
        youtube_wake_word_text_ = wake_word;
        youtube_wake_asr_valid_.store(false);
        youtube_wake_ack_pending_.store(true);
        youtube_wake_guard_active_.store(true);
        audio_service_.PauseUrl();
        ESP_LOGI(TAG, "YouTube wake guard armed; wait for valid user utterance, 15-second timeout starts after acknowledgement");
    }

    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening) {
            protocol_->SendStartListening(GetDefaultListeningMode());
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    // Must run in the main task with the device in idle state
    audio_service_.EncodeWakeWord();

    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error), and
            // wake word detection is re-enabled by the idle state handler.
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    state_changed_from_.exchange(kDeviceStateUnknown);
    clock_ticks_ = 0;

    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;
    if (new_state != kDeviceStateListening && listening_no_stt_timeout_timer_ != nullptr) {
        esp_timer_stop(listening_no_stt_timeout_timer_);
    }

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            StopYoutubeWakeGuard();
            // Keep a just-raised network error visible. SetDeviceState(idle)
            // queues STATE_CHANGED after Alert(), and the idle handler would
            // otherwise wipe the status, emotion, and chat message.
            if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion(
                    "neutral");  // Then set emotion (wechat mode checks child count)
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            // 對話結束回到待機後，從原本的 URL/解碼位置繼續播放。
            audio_service_.ResumeUrl();
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:{
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");

            // Non-realtime modes disable voice processing while speaking, so
            // they must explicitly re-enter StartListeningAudio() even if the
            // AudioService event bit is stale and still reports RUNNING.
            const bool processor_running = audio_service_.IsAudioProcessorRunning();
            ESP_LOGI(TAG, "MIC_PIPE listening_entry mode=%d processor_running=%d",
                     static_cast<int>(listening_mode_), processor_running ? 1 : 0);
            if (play_popup_on_listening_ ||
                listening_mode_ != kListeningModeRealtime ||
                !processor_running) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                if (listening_mode_ == kListeningModeAutoStop &&
                    !audio_service_.IsPlaybackIdleForListening()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        }
        case kDeviceStateSpeaking: {
            display->SetStatus(Lang::Strings::SPEAKING);

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
            }

            // Wake-word barge-in during speaker playback is safe only when the
            // codec provides a playback-reference channel for AEC. The
            // CompactWifiBoardLCD uses NoAudioCodecSimplex without that channel;
            // its microphone hears the assistant's own TTS and can trigger a
            // false second wake-word event, aborting the reply.
            const bool wake_word_barge_in = audio_service_.IsAfeWakeWord() &&
                                            audio_service_.HasAecReference();
            if (audio_service_.IsAfeWakeWord() && !audio_service_.HasAecReference()) {
                ESP_LOGW(TAG, "Wake-word barge-in disabled during speaker playback: no AEC reference channel");
            }
            audio_service_.EnableWakeWordDetection(wake_word_barge_in);
            audio_service_.ResetDecoder();
            break;
        }
        case kDeviceStateNotifying: {
            const bool alarm_active =
                alarm_manager_.IsActive() || alarm_notification_active_;
            // An alarm is not "speaking": this handler runs after
            // HandleAlarmStart(), so it must not overwrite the alarm
            // status with the speaking status.
            display->SetStatus(alarm_active ? "鬧鐘" : Lang::Strings::SPEAKING);
            if (alarm_active) {
                display->SetEmotion("alarm");
            }
            audio_service_.EnableVoiceProcessing(false);
            // A ringing alarm must stay stoppable by voice. The ring tone
            // is not speech, so self-triggering is unlikely; without this,
            // custom (non-AFE) wake word boards cannot wake during an
            // alarm at all. Plain notifications keep the AEC-gated rule.
            audio_service_.EnableWakeWordDetection(
                alarm_active || (audio_service_.IsAfeWakeWord() &&
                                 audio_service_.HasAecReference()));
            break;
        }
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::ShowStartupWakeWordHint() {
    // A coalesced activation/state event can queue another idle UI cleanup.
    // Wait for it before adding the hint, or ClearChatMessages() would erase it.
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        ESP_LOGI(TAG, "Startup wake word hint skipped (state=%d, wake word running=%d, error=%d)",
                 static_cast<int>(state), wake_word_running, !last_error_message_.empty());
        return;
    }

    const auto wake_words = audio_service_.GetWakeWords();
    std::string words;
    for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
        if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
            continue;
        }
        if (!words.empty()) {
            words += " / ";
        }
        words += *it;
    }
    if (words.empty()) {
        ESP_LOGW(TAG, "Startup wake word hint skipped: no available wake words");
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        ESP_LOGE(TAG, "Startup wake word hint skipped: invalid message template");
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    ESP_LOGI(TAG, "Startup wake word hint: %s", message.c_str());
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    // A conversation or alert may have replaced the hint while its timer was running.
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StopYoutubeWakeGuard() {
    // Disable the temporary YouTube wake-word ASR filter and cancel any
    // pending no-speech timeout.
    youtube_wake_guard_active_.store(false);
    youtube_wake_asr_valid_.store(false);
    youtube_wake_ack_pending_.store(false);
    youtube_wake_ack_audio_seen_.store(false);
    if (youtube_wake_ack_drain_timer_ != nullptr) {
        esp_timer_stop(youtube_wake_ack_drain_timer_);
    }
    if (youtube_wake_timeout_timer_ != nullptr) {
        esp_timer_stop(youtube_wake_timeout_timer_);
    }
}

bool Application::CompleteYoutubeWakeAcknowledgement() {
    if (!youtube_wake_guard_active_.load() ||
        !youtube_wake_ack_pending_.exchange(false)) {
        return false;
    }

    if (youtube_wake_ack_drain_timer_ != nullptr) {
        esp_timer_stop(youtube_wake_ack_drain_timer_);
    }
    youtube_wake_ack_audio_seen_.store(false);

    constexpr uint64_t kYoutubeWakeNoSpeechTimeoutUs = 15ULL * 1000 * 1000;
    if (youtube_wake_timeout_timer_ != nullptr) {
        esp_timer_stop(youtube_wake_timeout_timer_);
        const esp_err_t timer_err = esp_timer_start_once(
            youtube_wake_timeout_timer_, kYoutubeWakeNoSpeechTimeoutUs);
        if (timer_err == ESP_OK) {
            ESP_LOGI(TAG,
                "YouTube wake acknowledgement completed; start 15-second no-ASR timeout");
        } else {
            ESP_LOGE(TAG, "Failed to start YouTube wake timeout: %s",
                     esp_err_to_name(timer_err));
        }
    }

    if (GetDeviceState() == kDeviceStateSpeaking) {
        if (listening_mode_ == kListeningModeManualStop) {
            SetDeviceState(kDeviceStateIdle);
        } else {
            SetDeviceState(kDeviceStateListening);
        }
    }
    return true;
}

void Application::HandleYoutubeWakeAckDrainCheck() {
    if (!youtube_wake_guard_active_.load() ||
        !youtube_wake_ack_pending_.load() ||
        !youtube_wake_ack_audio_seen_.load() ||
        GetDeviceState() != kDeviceStateSpeaking) {
        return;
    }

    // Require a quiet tail before accepting an empty queue, so a brief UDP
    // packet gap cannot be mistaken for the end of the acknowledgement.
    constexpr int64_t kYoutubeWakeAckQuietUs = 1500 * 1000;
    const int64_t last_audio_us = youtube_wake_ack_last_audio_us_.load();
    if (last_audio_us <= 0 || esp_timer_get_time() - last_audio_us < kYoutubeWakeAckQuietUs) {
        return;
    }

    if (!audio_service_.IsPlaybackIdleForListening()) {
        return;
    }

    ESP_LOGW(TAG,
        "YouTube wake ACK playback drained without tts/stop; completing speaking-to-listening fallback");
    CompleteYoutubeWakeAcknowledgement();
}

void Application::HandleYoutubeWakeTimeout() {
    // A valid transcript may have arrived in the same event-loop cycle as the
    // timer event. Never close a conversation that already has user input.
    if (!youtube_wake_guard_active_.load() ||
        youtube_wake_asr_valid_.load() ||
        youtube_wake_ack_pending_.load()) {
        return;
    }

    ESP_LOGW(TAG,
        "YouTube wake conversation timed out: no valid ASR within 15 seconds; close conversation and resume music");
    StopYoutubeWakeGuard();

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel(true);
    }
    if (GetDeviceState() != kDeviceStateIdle) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleListeningNoSttTimeout() {
    // A transcript or a state transition may race with the timer event.
    if (youtube_wake_guard_active_.load() ||
        GetDeviceState() != kDeviceStateListening ||
        listening_no_stt_asr_received_.load()) {
        return;
    }

    ESP_LOGW(TAG,
        "LISTEN_NO_STT: no STT transcript for 10 seconds; close conversation and return to idle");
    if (listening_no_stt_timeout_timer_ != nullptr) {
        esp_timer_stop(listening_no_stt_timeout_timer_);
    }
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel(true);
    }
    SetDeviceState(kDeviceStateIdle);
}

void Application::StartListeningAudio() {
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }

    // Send the start listening command
    protocol_->SendStartListening(listening_mode_);
    audio_service_.EnableVoiceProcessing(true);

    // The YouTube wake guard has its own timeout, started after the wake
    // acknowledgement. Use this timer for ordinary conversation turns only.
    if (listening_no_stt_timeout_timer_ != nullptr) {
        esp_timer_stop(listening_no_stt_timeout_timer_);
        listening_no_stt_asr_received_.store(false);
        if (!youtube_wake_guard_active_.load()) {
            constexpr uint64_t kListeningNoSttTimeoutUs = 10ULL * 1000 * 1000;
            const esp_err_t timer_err = esp_timer_start_once(
                listening_no_stt_timeout_timer_, kListeningNoSttTimeoutUs);
            if (timer_err == ESP_OK) {
                ESP_LOGI(TAG,
                    "LISTEN_NO_STT: start 10-second timeout; close conversation if no STT arrives");
            } else {
                ESP_LOGE(TAG, "LISTEN_NO_STT: failed to start timeout: %s",
                         esp_err_to_name(timer_err));
            }
        } else {
            ESP_LOGI(TAG, "LISTEN_NO_STT: skipped; YouTube wake guard owns timeout");
        }
    }

    ConfigureWakeWordForListening();


    // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

bool Application::StartNotification(std::string audio_url,
                                    std::vector<NotifySubtitle> subtitles, uint32_t alarm_id) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return false;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    if (alarm_id != 0) {
        // Keep the wake word alive so the user can stop/snooze by voice.
        audio_service_.EnableWakeWordDetection(true);
    } else {
        audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
        audio_service_.ReleaseWakeWordResources();
    }
    while (audio_service_.PopPacketFromSendQueue()) {
        // Discard microphone audio left over from a previous conversation.
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return false;
    }
    if (alarm_id != 0) {
        alarm_notification_active_ = true;
        alarm_notification_started_ = esp_timer_get_time() / 1000000;
        audio_service_.PauseUrl();
        BoostAlarmVolume();
        // Remember the alarm so a failed fetch can fall back to ringing.
        alarm_notification_alarm_.reset();
        for (const auto& alarm : alarm_manager_.List()) {
            if (alarm.id == alarm_id) {
                alarm_notification_alarm_ = alarm;
                break;
            }
        }
    }

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    // Alarm: ring immediately so the due time is audible even while the
    // TTS is still being generated/fetched; voice follows in the queue.
    audio_service_.PlaySound(alarm_id != 0 ? Lang::Sounds::OGG_ALARM1
                                           : Lang::Sounds::OGG_POPUP);

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        });

    if (!started) {
        ESP_LOGE(TAG, "Failed to start notification playback");
        StopNotification(false);
        return false;
    }
    return true;
}

void Application::StopNotification(bool stop_alarm) {
    // Wake word / button / MCP stop all funnel through here, so this is
    // also where a locally ringing alarm is silenced.
    if (stop_alarm) {
        alarm_manager_.StopRinging();
    }
    alarm_notification_active_ = false;
    alarm_notification_started_ = 0;
    alarm_notification_alarm_.reset();
    RestoreAlarmVolume();
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    if (alarm_notification_alarm_.has_value()) {
        // Voice first, then ring: after the spoken reminder (or if the
        // TTS fetch failed), keep the Notifying state and ring locally
        // with alarm1 until stopped/snoozed or repeats run out.
        Alarm alarm = *alarm_notification_alarm_;
        alarm_notification_alarm_.reset();
        alarm_notification_active_ = false;
        notify_player_.Stop();
        audio_service_.ResetDecoder();
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus("鬧鐘");
        std::string text = alarm.name.empty() ? std::string("鬧鐘提醒") : alarm.name;
        if (!alarm.message.empty()) {
            text += "\n" + alarm.message;
        }
        display->SetChatMessage("assistant", text.c_str());
        if (alarm_manager_.StartFallbackRing(alarm, esp_timer_get_time() / 1000000)) {
            alarm_notification_started_ = 0;
            return;
        }
        alarm_manager_.ClearServerAudio(alarm.id);
    }
    StopNotification(false);
}

// --- Alarm ringing (local fallback) ---

void Application::BoostAlarmVolume() {
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        return;
    }
    if (alarm_saved_volume_ < 0) {
        alarm_saved_volume_ = codec->output_volume();
    }
    if (codec->output_volume() < 60) {
        codec->SetOutputVolume(60);
    }
}

void Application::RestoreAlarmVolume() {
    if (alarm_saved_volume_ < 0) {
        return;
    }
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec != nullptr && codec->output_volume() != alarm_saved_volume_) {
        codec->SetOutputVolume(alarm_saved_volume_);
    }
    alarm_saved_volume_ = -1;
}

AlarmStartResult Application::HandleAlarmStart(const Alarm& alarm) {
    if (GetDeviceState() != kDeviceStateIdle) {
        return AlarmStartResult::kBusyRetry;
    }

    // Preferred path: dynamic server TTS through the independent notify
    // channel. This never goes through the wake-word/ASR/LLM path.
    // Alarms created device-side only have no audio_url; build one from
    // the Docker TTS endpoint so they still get a spoken reminder. If
    // the server is unreachable, HandleNotificationFinished() falls
    // back to local ringing.
    std::string cached_tts;
    {
        std::lock_guard<std::mutex> lock(alarm_tts_cache_mutex_);
        auto it = alarm_tts_cache_.find(alarm.id);
        if (it != alarm_tts_cache_.end()) {
            cached_tts = it->second;
        }
    }
    std::string audio_url = alarm.audio_url;
    if (!cached_tts.empty()) {
        ESP_LOGI(TAG, "Alarm %lu using cached TTS (%u bytes), no HTTP fetch",
                 static_cast<unsigned long>(alarm.id),
                 static_cast<unsigned>(cached_tts.size()));
    } else if (audio_url.empty()) {
        audio_url = BuildAlarmTtsUrl(alarm);
        ESP_LOGI(TAG, "Alarm %lu has no audio_url; fetching TTS from %s",
                 static_cast<unsigned long>(alarm.id), kAlarmTtsBaseUrl);
    }
    if (cached_tts.empty()) {
        std::string text = !alarm.message.empty() ? alarm.message : alarm.name;
        std::vector<NotifySubtitle> subtitles;
        if (!text.empty()) {
            subtitles.push_back({.start_ms = 0, .text = text});
        }
        if (StartNotification(audio_url, std::move(subtitles), alarm.id)) {
            return AlarmStartResult::kServerAudioStarted;
        }
        ESP_LOGW(TAG, "Alarm %lu server audio unavailable; ringing locally",
                 static_cast<unsigned long>(alarm.id));
        if (GetDeviceState() != kDeviceStateIdle) {
            return AlarmStartResult::kBusyRetry;
        }
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.PauseUrl();
    audio_service_.EnableVoiceProcessing(false);
    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return AlarmStartResult::kBusyRetry;
    }
    BoostAlarmVolume();
    audio_service_.EnableWakeWordDetection(true);
    auto display = board.GetDisplay();
    display->SetStatus("鬧鐘");
    display->SetEmotion("alarm");
    std::string text = alarm.name.empty()
                           ? alarm_sched::FormatTimeOfDay(alarm.hour, alarm.minute)
                           : alarm.name;
    text += "\n說喚醒詞可停止";
    display->SetChatMessage("assistant", text.c_str());
    // Embedded alarm1 ring tone (4 s mono Ogg Opus, ~18 KB), then the
    // cached spoken reminder if we have one.
    audio_service_.PlaySound(Lang::Sounds::OGG_ALARM1);
    if (!cached_tts.empty()) {
        audio_service_.PlaySound(std::string_view(cached_tts));
    }
    return AlarmStartResult::kLocalRinging;
}

void Application::HandleAlarmRingRepeat(const Alarm& alarm, int ring_index) {
    (void)alarm;
    (void)ring_index;
    if (GetDeviceState() == kDeviceStateNotifying && !notify_player_.IsBusy()) {
        audio_service_.PlaySound(Lang::Sounds::OGG_ALARM1);
    }
}

void Application::HandleAlarmFinished(const Alarm& alarm, AlarmFinishReason reason) {
    // Stop/snooze/delete can arrive from the MCP task; UI and state
    // changes belong in the main task.
    if (main_task_handle_ != nullptr &&
        xTaskGetCurrentTaskHandle() != main_task_handle_) {
        Schedule([this, alarm, reason]() { HandleAlarmFinished(alarm, reason); });
        return;
    }
    ESP_LOGI(TAG, "Alarm %lu finished (reason=%d)", static_cast<unsigned long>(alarm.id),
             static_cast<int>(reason));
    if (reason == AlarmFinishReason::kServerAudio && notify_player_.IsBusy()) {
        return;  // Notify playback owns the UI and volume now.
    }
    if (reason == AlarmFinishReason::kMissed) {
        std::string text = "錯過鬧鐘";
        if (!alarm.name.empty()) {
            text += "：" + alarm.name;
        }
        Board::GetInstance().GetDisplay()->ShowNotification(text, 10000);
    }
    alarm_notification_active_ = false;
    alarm_notification_started_ = 0;
    alarm_notification_alarm_.reset();
    RestoreAlarmVolume();
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateNotifying && !notify_player_.IsBusy()) {
        // Idle handler restores standby UI, wake word and paused music.
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);  // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        if (GetDeviceState() == kDeviceStateNotifying && alarm_manager_.IsActive()) {
            Schedule([this]() { StopNotification(); });
        }
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (alarm_manager_.IsActive()) {
        return false;
    }
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::ResetProtocol() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}
