#ifndef ALARM_ALARM_MANAGER_H_
#define ALARM_ALARM_MANAGER_H_

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// One alarm/reminder. The field set is deliberately complete up front:
// schedule, identity, repeat pattern, ringing behaviour and the optional
// server-audio URL, so voice interactions never need a schema migration.
struct Alarm {
    uint32_t id = 0;
    uint8_t hour = 0;
    uint8_t minute = 0;
    std::string name;      // Short label, e.g. "吃藥".
    std::string message;   // Reminder text shown on screen / spoken by TTS.
    // Optional Ogg Opus URL played through the independent notify channel
    // at trigger time (e.g. the Docker alarm server's TTS endpoint).
    // Empty means ring locally only. If fetching it fails or the device is
    // offline, the local ring is the fallback.
    std::string audio_url;
    uint8_t repeat_mask = 0;  // alarm_sched bits; 0 = one-shot.
    uint8_t ring_repeat_count = 12;
    uint16_t ring_interval_seconds = 8;
    uint16_t snooze_minutes = 5;
    bool enabled = true;
    int64_t next_trigger_epoch = 0;  // 0 while the clock is not synced yet.
    int64_t snooze_until_epoch = 0;
    int64_t last_fired_epoch = 0;
};

enum class AlarmStartResult {
    kLocalRinging,        // Application entered the ringing UI/sound state.
    kServerAudioStarted,  // Notify-channel audio is playing; no local ring.
    kBusyRetry,           // Conversation/upgrade in progress; retry shortly.
};

enum class AlarmFinishReason {
    kCompleted,    // Rang the configured number of times.
    kStopped,      // User stopped it (wake word, button, MCP tool).
    kSnoozed,
    kServerAudio,  // Server notify audio took over from the local ring.
    kMissed,       // Stayed busy past the retry window.
    kDeleted,
};

struct AlarmCallbacks {
    // Called once when an alarm becomes due (and again on each retry while
    // the device is busy). Runs in the caller's task; Tick() is driven from
    // the application main task, so UI/state changes are safe here.
    std::function<AlarmStartResult(const Alarm&)> on_start;
    // Called for ring 2..N of a local ring (ring 1 is part of on_start).
    std::function<void(const Alarm&, int ring_index)> on_ring_repeat;
    std::function<void(const Alarm&, AlarmFinishReason)> on_finished;
};

// Persistent alarm scheduler.
//
// Design notes:
// - The device is the authoritative scheduler and the offline fallback:
//   alarms live in NVS and ring locally with a lightweight embedded sound
//   even with no network at all.
// - Dynamic spoken content never goes through the wake-word/ASR/LLM path.
//   It arrives either as an audio_url fetched through the notify channel
//   at trigger time, or as a server-pushed {"type":"notify",...} message
//   carrying alarm_id, which suppresses the local ring for that occurrence.
// - Wall-clock time is pinned to Asia/Taipei. System time itself is stored
//   as true UTC epoch (see ota.cc); only interpretation is local.
class AlarmManager {
public:
    static constexpr size_t kMaxAlarms = 16;
    // Fire late if the device was off/busy briefly; skip stale occurrences.
    static constexpr int64_t kMissedGraceSeconds = 600;
    // How long a due alarm waits for a conversation to finish.
    static constexpr int64_t kBusyRetryWindowSeconds = 300;

    AlarmManager() = default;
    AlarmManager(const AlarmManager&) = delete;
    AlarmManager& operator=(const AlarmManager&) = delete;

    // Pins the timezone and loads alarms from NVS. Call once at startup,
    // before anything displays local time.
    void Load();
    void SetCallbacks(AlarmCallbacks callbacks);
    // Starts SNTP (pool.ntp.org) so alarms can fire after a reboot even
    // before/without the OTA server-time check. Safe to call repeatedly;
    // only the first call initialises SNTP. Failure is non-fatal: the OTA
    // server_time path still sets the clock.
    void StartTimeSync();

    std::optional<Alarm> Create(Alarm alarm, int64_t now_epoch, std::string& error);
    std::vector<Alarm> List() const;
    bool DeleteById(uint32_t id, std::string& error);
    // Deletes alarms whose name or message contains keyword. With several
    // matches and delete_all=false nothing is deleted and error lists the
    // matching ids, so a vague voice command cannot wipe every alarm.
    bool DeleteByKeyword(const std::string& keyword, bool delete_all,
                         std::vector<uint32_t>& deleted_ids, std::string& error);
    bool SetEnabled(uint32_t id, bool enabled, int64_t now_epoch, std::string& error);

    bool StopRinging(AlarmFinishReason reason = AlarmFinishReason::kStopped);
    // Enters the local ringing state immediately. Used when server audio
    // for a due alarm fails to fetch/play, so the reminder still rings.
    bool StartFallbackRing(const Alarm& alarm, int64_t monotonic_seconds);
    // minutes <= 0 uses the ringing alarm's own snooze_minutes.
    bool Snooze(int minutes, int64_t now_epoch, std::string& error);
    bool IsRinging() const;
    bool IsPending() const;
    // True while server TTS for the active alarm is playing. The alarm
    // stays active through this phase so a second due alarm queues
    // behind it instead of stealing the active slot.
    bool IsServerAudio() const;
    bool IsActive() const { return IsRinging() || IsPending() || IsServerAudio(); }
    // Clears a server-audio active alarm that will not ring locally
    // (e.g. it was deleted while its TTS was playing).
    void ClearServerAudio(uint32_t id);
    uint32_t ActiveAlarmId() const;
    // Earliest upcoming trigger (including snooze), or 0 if none/unsynced.
    int64_t NextTriggerEpoch() const;

    // A server-pushed notify message for this alarm started playing.
    // Suppresses the local ring for the current/next occurrence so the
    // reminder is not announced twice. Returns false if the alarm is not
    // due around now (the notify then plays as a plain notification).
    bool MarkServerNotified(uint32_t id, int64_t now_epoch);

    // Drive from a 1-second timer in the main task. monotonic_seconds only
    // needs to be monotonic (esp_timer), it paces ring repeats/retries
    // independently of wall-clock jumps during time sync.
    void Tick(int64_t now_epoch, int64_t monotonic_seconds);

private:
    mutable std::mutex mutex_;
    std::vector<Alarm> alarms_;
    uint32_t next_id_ = 1;
    AlarmCallbacks callbacks_;
    bool loaded_ = false;
    bool sntp_started_ = false;

    // Active (ringing or waiting-for-idle) occurrence.
    uint32_t active_id_ = 0;
    uint64_t active_generation_ = 0;
    bool ringing_ = false;
    bool pending_ = false;
    bool server_audio_ = false;
    int rings_done_ = 0;
    int64_t next_ring_monotonic_ = 0;
    int64_t next_retry_monotonic_ = 0;
    int64_t pending_deadline_epoch_ = 0;

    Alarm* FindLocked(uint32_t id);
    bool SaveLocked(std::string& error);
    // Advances/disables an alarm after its occurrence at `occurrence_epoch`
    // has been handled. Caller holds mutex_ and saves afterwards.
    void AdvanceAfterFiringLocked(Alarm& alarm, int64_t occurrence_epoch, bool was_snooze);
    void ClearActiveLocked();
};

#endif  // ALARM_ALARM_MANAGER_H_
