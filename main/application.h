#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_timer.h>

#include <string>
#include <mutex>
#include <deque>
#include <memory>
#include <functional>
#include <atomic>
#include <cstdint>

#include <vector>
#include <map>

#include "protocol.h"
#include "ota.h"
#include "audio_service.h"
#include "device_state.h"
#include "device_state_machine.h"
#include "notify/notify_player.h"
#include "alarm/alarm_manager.h"

// Main event bits
#define MAIN_EVENT_SCHEDULE             (1 << 0)
#define MAIN_EVENT_SEND_AUDIO           (1 << 1)
#define MAIN_EVENT_WAKE_WORD_DETECTED   (1 << 2)
#define MAIN_EVENT_VAD_CHANGE           (1 << 3)
#define MAIN_EVENT_ERROR                (1 << 4)
#define MAIN_EVENT_ACTIVATION_DONE      (1 << 5)
#define MAIN_EVENT_CLOCK_TICK           (1 << 6)
#define MAIN_EVENT_NETWORK_CONNECTED    (1 << 7)
#define MAIN_EVENT_NETWORK_DISCONNECTED (1 << 8)
#define MAIN_EVENT_TOGGLE_CHAT          (1 << 9)
#define MAIN_EVENT_START_LISTENING      (1 << 10)
#define MAIN_EVENT_STOP_LISTENING       (1 << 11)
#define MAIN_EVENT_STATE_CHANGED        (1 << 12)
#define MAIN_EVENT_PLAYBACK_DRAINED     (1 << 13)
#define MAIN_EVENT_STARTUP_HINT_TIMEOUT (1 << 14)
#define MAIN_EVENT_PROTOCOL_PENDING (1 << 15)
#define MAIN_EVENT_YOUTUBE_WAKE_ASR_VALID (1 << 17)
#define MAIN_EVENT_YOUTUBE_WAKE_TIMEOUT (1 << 18)
#define MAIN_EVENT_LISTENING_NO_STT_TIMEOUT (1 << 19)
#define MAIN_EVENT_YOUTUBE_WAKE_ACK_DRAIN_CHECK (1 << 20)

enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
    kAecOnServerSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    /**
     * Initialize the application
     * This sets up display, audio, network callbacks, etc.
     * Network connection starts asynchronously.
     */
    void Initialize();

    /**
     * Run the main event loop
     * This function runs in the main task and never returns.
     * It handles all events including network, state changes, and user interactions.
     */
    void Run();

    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }
    
    /**
     * Request state transition
     * Returns true if transition was successful
     */
    bool SetDeviceState(DeviceState state);

    /**
     * Schedule a callback to be executed in the main task
     */
    void Schedule(std::function<void()>&& callback);
    void NotifyProtocolPending() { xEventGroupSetBits(event_group_, MAIN_EVENT_PROTOCOL_PENDING); }

    /**
     * Alert with status, message, emotion and optional sound
     */
    void Alert(const char* status, const char* message, const char* emotion = "", const std::string_view& sound = "");
    void DismissAlert();

    void AbortSpeaking(AbortReason reason);

    /**
     * Toggle chat state (event-based, thread-safe)
     * Sends MAIN_EVENT_TOGGLE_CHAT to be handled in Run()
     */
    void ToggleChatState();

    /**
     * Start listening (event-based, thread-safe)
     * Sends MAIN_EVENT_START_LISTENING to be handled in Run()
     */
    void StartListening();

    /**
     * Stop listening (event-based, thread-safe)
     * Sends MAIN_EVENT_STOP_LISTENING to be handled in Run()
     */
    void StopListening();

    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    bool UpgradeFirmware(const std::string& url, const std::string& version = "");
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
    void PlaySound(const std::string_view& sound);
    AudioService& GetAudioService() { return audio_service_; }
    AlarmManager& GetAlarmManager() { return alarm_manager_; }
    // Called after the YouTube MCP tool successfully starts playback.
    void MarkYoutubePlaybackReplyPending() { youtube_play_reply_pending_.store(true); }

    /**
     * Reset protocol resources (thread-safe)
     * Can be called from any task to release resources allocated after network connected
     * This includes closing audio channel, resetting protocol and ota objects
     */
    void ResetProtocol();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::unique_ptr<Protocol> protocol_;
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    esp_timer_handle_t startup_wake_word_hint_timer_ = nullptr;
    // Close an idle YouTube wake conversation if no valid ASR arrives.
    esp_timer_handle_t youtube_wake_timeout_timer_ = nullptr;
    // Close a normal listening turn if the server returns no STT transcript.
    esp_timer_handle_t listening_no_stt_timeout_timer_ = nullptr;
    std::atomic<bool> listening_no_stt_asr_received_{false};
    // Poll the server-TTS playback drain if the server omits its tts/stop event.
    esp_timer_handle_t youtube_wake_ack_drain_timer_ = nullptr;
    std::atomic<bool> youtube_wake_ack_audio_seen_{false};
    std::atomic<int64_t> youtube_wake_ack_last_audio_us_{0};
    std::atomic<DeviceState> state_changed_from_{kDeviceStateUnknown};
    DeviceStateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AecMode aec_mode_ = kAecOff;
    std::string last_error_message_;
    std::string startup_wake_word_hint_message_;
    AudioService audio_service_;
    NotifyPlayer notify_player_;
    AlarmManager alarm_manager_;
    uint32_t notification_playback_id_ = 0;
    // Volume saved while an alarm rings/plays, restored afterwards.
    int alarm_saved_volume_ = -1;
    bool alarm_notification_active_ = false;
    std::optional<Alarm> alarm_notification_alarm_;
    // Alarm occurrences whose TTS was pre-warmed on the server,
    // keyed by alarm id -> trigger epoch.
    std::map<uint32_t, int64_t> alarm_warmed_;
    // Pre-downloaded alarm TTS (Ogg Opus bytes) keyed by alarm id, so
    // the due-time reminder needs no HTTP fetch while music is playing
    // from the same server.
    std::map<uint32_t, std::string> alarm_tts_cache_;
    std::mutex alarm_tts_cache_mutex_;
    // Monotonic start of the current alarm TTS playback (watchdog).
    int64_t alarm_notification_started_ = 0;
    std::unique_ptr<Ota> ota_;

    std::function<void(const std::string&)> mcp_broadcast_callback_;

    bool has_server_time_ = false;
    bool startup_completed_ = false;
    bool pending_startup_wake_word_hint_ = false;
    bool aborted_ = false;
    bool assets_version_checked_ = false;
    bool play_popup_on_listening_ = false;  // Flag to play popup sound after state changes to listening
    bool pending_listening_start_ = false;  // Waiting for playback to drain before starting listening (auto mode)
    // MQTT 已關閉，等待 YouTube 音樂播放完成
    std::atomic<bool> youtube_waiting_for_drain_{false};
    // End the current AI conversation after the playback acknowledgement TTS finishes.
    std::atomic<bool> youtube_play_reply_pending_{false};
    // YouTube wake guard: ignore the initial wake-word transcript until real user speech arrives.
    std::atomic<bool> youtube_wake_guard_active_{false};
    std::atomic<bool> youtube_wake_asr_valid_{false};
    // Initial server acknowledgement; this is not a user command.
    std::atomic<bool> youtube_wake_ack_pending_{false};
    std::string youtube_wake_word_text_;
    int clock_ticks_ = 0;
    TaskHandle_t activation_task_handle_ = nullptr;
    TaskHandle_t main_task_handle_ = nullptr;


    // Event handlers
    void HandleStateChangedEvent();
    void HandleToggleChatEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void HandleNetworkConnectedEvent();
    void HandleNetworkDisconnectedEvent();
    void HandleActivationDoneEvent();
    void HandleWakeWordDetectedEvent();
    void StopYoutubeWakeGuard();
    void HandleYoutubeWakeTimeout();
    bool CompleteYoutubeWakeAcknowledgement();
    void HandleYoutubeWakeAckDrainCheck();
    void HandleListeningNoSttTimeout();
    void ContinueOpenAudioChannel(ListeningMode mode);
    void BeginWakeWordInvoke(const std::string& wake_word);
    void ContinueWakeWordInvoke(const std::string& wake_word);
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void ShowStartupWakeWordHint();
    void HideStartupWakeWordHint();
    // Returns false when the device is busy and the notification was dropped.
    bool StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles,
                           uint32_t alarm_id = 0);
    // stop_alarm=false for internal cleanup after a failed server-audio
    // attempt, where the alarm must stay pending so it can ring locally.
    void StopNotification(bool stop_alarm = true);
    AlarmStartResult HandleAlarmStart(const Alarm& alarm);
    void HandleAlarmRingRepeat(const Alarm& alarm, int ring_index);
    void HandleAlarmFinished(const Alarm& alarm, AlarmFinishReason reason);
    void BoostAlarmVolume();
    void RestoreAlarmVolume();
    void HandleNotificationFinished(uint32_t playback_id, bool success);

    // Activation task (runs in background)
    void ActivationTask();

    // Helper methods
    void CheckAssetsVersion();
    void CheckNewVersion();
    void InitializeProtocol();
    void ShowActivationCode(const std::string& code, const std::string& message);
    void SetListeningMode(ListeningMode mode);
    ListeningMode GetDefaultListeningMode() const;
    
    // State change handler called by state machine
    void OnStateChanged(DeviceState old_state, DeviceState new_state);
};


class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() {
        vTaskPrioritySet(NULL, original_priority_);
    }

private:
    BaseType_t original_priority_;
};

#endif // _APPLICATION_H_
