#include "alarm/alarm_manager.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <nvs.h>

#include "alarm/alarm_schedule.h"
#include "cjson_utils.h"

namespace {
const char* TAG = "Alarm";
constexpr const char* kNvsNamespace = "alarm";
// POSIX TZ for Asia/Taipei: UTC+8, no daylight saving. The sign is
// inverted in POSIX notation, hence CST-8 rather than CST+8.
constexpr const char* kTimezone = "CST-8";
constexpr size_t kMaxNameBytes = 64;
constexpr size_t kMaxMessageBytes = 256;
constexpr size_t kMaxAudioUrlBytes = 384;

void EnsureTimezone() {
    static bool applied = false;
    if (!applied) {
        setenv("TZ", kTimezone, 1);
        tzset();
        applied = true;
        ESP_LOGI(TAG, "Timezone pinned to Asia/Taipei (%s)", kTimezone);
    }
}

std::string AlarmToJson(const Alarm& alarm) {
    CJsonUniquePtr root(cJSON_CreateObject());
    if (!root) {
        return "";
    }
    cJSON_AddNumberToObject(root.get(), "id", alarm.id);
    cJSON_AddNumberToObject(root.get(), "hour", alarm.hour);
    cJSON_AddNumberToObject(root.get(), "minute", alarm.minute);
    cJSON_AddStringToObject(root.get(), "name", alarm.name.c_str());
    cJSON_AddStringToObject(root.get(), "message", alarm.message.c_str());
    cJSON_AddStringToObject(root.get(), "audio_url", alarm.audio_url.c_str());
    cJSON_AddNumberToObject(root.get(), "repeat_mask", alarm.repeat_mask);
    cJSON_AddNumberToObject(root.get(), "ring_repeat_count", alarm.ring_repeat_count);
    cJSON_AddNumberToObject(root.get(), "ring_interval_seconds", alarm.ring_interval_seconds);
    cJSON_AddNumberToObject(root.get(), "snooze_minutes", alarm.snooze_minutes);
    cJSON_AddBoolToObject(root.get(), "enabled", alarm.enabled);
    // Epochs exceed 32 bits; cJSON numbers are doubles, exact for integers
    // up to 2^53, so this round-trips safely.
    cJSON_AddNumberToObject(root.get(), "next_trigger_epoch",
                            static_cast<double>(alarm.next_trigger_epoch));
    cJSON_AddNumberToObject(root.get(), "snooze_until_epoch",
                            static_cast<double>(alarm.snooze_until_epoch));
    cJSON_AddNumberToObject(root.get(), "last_fired_epoch",
                            static_cast<double>(alarm.last_fired_epoch));
    CJsonStringUniquePtr text(cJSON_PrintUnformatted(root.get()));
    return text ? std::string(text.get()) : std::string();
}

int64_t JsonInt64(const cJSON* root, const char* key, int64_t fallback = 0) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsNumber(item) ? static_cast<int64_t>(item->valuedouble) : fallback;
}

std::string JsonString(const cJSON* root, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) && item->valuestring != nullptr ? item->valuestring : "";
}

bool AlarmFromJson(const std::string& text, Alarm& alarm) {
    CJsonUniquePtr root(cJSON_Parse(text.c_str()));
    if (!root || !cJSON_IsObject(root.get())) {
        return false;
    }
    alarm.id = static_cast<uint32_t>(JsonInt64(root.get(), "id"));
    alarm.hour = static_cast<uint8_t>(JsonInt64(root.get(), "hour"));
    alarm.minute = static_cast<uint8_t>(JsonInt64(root.get(), "minute"));
    alarm.name = JsonString(root.get(), "name");
    alarm.message = JsonString(root.get(), "message");
    alarm.audio_url = JsonString(root.get(), "audio_url");
    alarm.repeat_mask = static_cast<uint8_t>(JsonInt64(root.get(), "repeat_mask") & 0x7F);
    alarm.ring_repeat_count =
        static_cast<uint8_t>(std::clamp<int64_t>(JsonInt64(root.get(), "ring_repeat_count", 12),
                                                 1, 60));
    alarm.ring_interval_seconds = static_cast<uint16_t>(
        std::clamp<int64_t>(JsonInt64(root.get(), "ring_interval_seconds", 8), 1, 60));
    alarm.snooze_minutes = static_cast<uint16_t>(
        std::clamp<int64_t>(JsonInt64(root.get(), "snooze_minutes", 5), 1, 120));
    const cJSON* enabled = cJSON_GetObjectItemCaseSensitive(root.get(), "enabled");
    alarm.enabled = !cJSON_IsBool(enabled) || cJSON_IsTrue(enabled);
    alarm.next_trigger_epoch = JsonInt64(root.get(), "next_trigger_epoch");
    alarm.snooze_until_epoch = JsonInt64(root.get(), "snooze_until_epoch");
    alarm.last_fired_epoch = JsonInt64(root.get(), "last_fired_epoch");
    return alarm.id != 0 && alarm.hour <= 23 && alarm.minute <= 59;
}
}  // namespace

void AlarmManager::Load() {
    EnsureTimezone();
    std::lock_guard<std::mutex> lock(mutex_);
    if (loaded_) {
        return;
    }
    loaded_ = true;

    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "No stored alarms yet (%s)", esp_err_to_name(err));
        return;
    }
    uint32_t stored_next_id = 1;
    if (nvs_get_u32(handle, "next_id", &stored_next_id) == ESP_OK && stored_next_id != 0) {
        next_id_ = stored_next_id;
    }
    for (size_t slot = 0; slot < kMaxAlarms; ++slot) {
        char key[8];
        std::snprintf(key, sizeof(key), "a%u", static_cast<unsigned>(slot));
        size_t length = 0;
        if (nvs_get_str(handle, key, nullptr, &length) != ESP_OK || length == 0) {
            continue;
        }
        std::string text(length, '\0');
        if (nvs_get_str(handle, key, text.data(), &length) != ESP_OK) {
            continue;
        }
        while (!text.empty() && text.back() == '\0') {
            text.pop_back();
        }
        Alarm alarm;
        if (AlarmFromJson(text, alarm)) {
            next_id_ = std::max(next_id_, alarm.id + 1);
            alarms_.push_back(std::move(alarm));
        } else {
            ESP_LOGW(TAG, "Ignoring corrupt stored alarm in slot %u",
                     static_cast<unsigned>(slot));
        }
    }
    nvs_close(handle);
    ESP_LOGI(TAG, "Loaded %u alarm(s)", static_cast<unsigned>(alarms_.size()));
}

void AlarmManager::SetCallbacks(AlarmCallbacks callbacks) {
    std::lock_guard<std::mutex> lock(mutex_);
    callbacks_ = std::move(callbacks);
}

void AlarmManager::StartTimeSync() {
    EnsureTimezone();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sntp_started_) {
            return;
        }
        sntp_started_ = true;
    }
    // IDF >= 6: the config type is esp_sntp_config_t (not
    // esp_netif_sntp_config_t), and the default config starts the
    // service inside esp_netif_sntp_init().
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        // Non-fatal: OTA server_time still sets the clock, and alarms
        // simply wait for a valid time before firing.
        ESP_LOGW(TAG, "SNTP start failed (%s); relying on server time",
                 esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "SNTP started (pool.ntp.org, Asia/Taipei)");
    }
}

Alarm* AlarmManager::FindLocked(uint32_t id) {
    for (auto& alarm : alarms_) {
        if (alarm.id == id) {
            return &alarm;
        }
    }
    return nullptr;
}

bool AlarmManager::SaveLocked(std::string& error) {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        error = std::string("cannot open alarm storage: ") + esp_err_to_name(err);
        return false;
    }
    // One NVS entry per alarm keeps each value small and lets a single
    // corrupt entry be skipped at load instead of losing every alarm.
    for (size_t slot = 0; slot < kMaxAlarms && err == ESP_OK; ++slot) {
        char key[8];
        std::snprintf(key, sizeof(key), "a%u", static_cast<unsigned>(slot));
        if (slot < alarms_.size()) {
            std::string text = AlarmToJson(alarms_[slot]);
            err = text.empty() ? ESP_ERR_NO_MEM : nvs_set_str(handle, key, text.c_str());
        } else {
            err = nvs_erase_key(handle, key);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                err = ESP_OK;
            }
        }
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(handle, "next_id", next_id_);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        error = std::string("cannot save alarms: ") + esp_err_to_name(err);
        ESP_LOGE(TAG, "%s", error.c_str());
        return false;
    }
    return true;
}

std::optional<Alarm> AlarmManager::Create(Alarm alarm, int64_t now_epoch, std::string& error) {
    EnsureTimezone();
    if (alarm.hour > 23 || alarm.minute > 59) {
        error = "hour must be 0-23 and minute 0-59";
        return std::nullopt;
    }
    if (alarm.name.size() > kMaxNameBytes || alarm.message.size() > kMaxMessageBytes ||
        alarm.audio_url.size() > kMaxAudioUrlBytes) {
        error = "name/message/audio_url too long";
        return std::nullopt;
    }
    if (!alarm.audio_url.empty() && alarm.audio_url.rfind("http://", 0) != 0 &&
        alarm.audio_url.rfind("https://", 0) != 0) {
        error = "audio_url must start with http:// or https://";
        return std::nullopt;
    }
    alarm.repeat_mask &= 0x7F;
    alarm.ring_repeat_count = std::clamp<uint8_t>(alarm.ring_repeat_count, 1, 60);
    alarm.ring_interval_seconds = std::clamp<uint16_t>(alarm.ring_interval_seconds, 1, 60);
    alarm.snooze_minutes = std::clamp<uint16_t>(alarm.snooze_minutes, 1, 120);
    alarm.enabled = true;
    alarm.snooze_until_epoch = 0;
    alarm.last_fired_epoch = 0;
    alarm.next_trigger_epoch =
        alarm_sched::IsTimeValid(now_epoch)
            ? alarm_sched::NextTrigger(alarm.hour, alarm.minute, alarm.repeat_mask, now_epoch)
            : 0;

    std::lock_guard<std::mutex> lock(mutex_);
    if (alarms_.size() >= kMaxAlarms) {
        error = "alarm limit reached (16); delete one first";
        return std::nullopt;
    }
    for (const auto& existing : alarms_) {
        if (existing.enabled && existing.hour == alarm.hour &&
            existing.minute == alarm.minute && existing.repeat_mask == alarm.repeat_mask &&
            existing.name == alarm.name && existing.message == alarm.message) {
            error = "identical alarm already exists with id " + std::to_string(existing.id);
            return std::nullopt;
        }
    }
    alarm.id = next_id_++;
    alarms_.push_back(alarm);
    if (!SaveLocked(error)) {
        alarms_.pop_back();
        return std::nullopt;
    }
    ESP_LOGI(TAG, "Created alarm %lu at %s (%s) next=%s",
             static_cast<unsigned long>(alarm.id),
             alarm_sched::FormatTimeOfDay(alarm.hour, alarm.minute).c_str(),
             alarm_sched::RepeatDaysToString(alarm.repeat_mask).c_str(),
             alarm_sched::FormatLocal(alarm.next_trigger_epoch).c_str());
    return alarm;
}

std::vector<Alarm> AlarmManager::List() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return alarms_;
}

void AlarmManager::ClearActiveLocked() {
    active_id_ = 0;
    ringing_ = false;
    pending_ = false;
    server_audio_ = false;
    rings_done_ = 0;
    ++active_generation_;
}

bool AlarmManager::DeleteById(uint32_t id, std::string& error) {
    std::optional<Alarm> deleted;
    AlarmCallbacks callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = std::find_if(alarms_.begin(), alarms_.end(),
                               [id](const Alarm& alarm) { return alarm.id == id; });
        if (it == alarms_.end()) {
            error = "no alarm with id " + std::to_string(id);
            return false;
        }
        deleted = *it;
        alarms_.erase(it);
        if (!SaveLocked(error)) {
            alarms_.push_back(*deleted);
            return false;
        }
        if (active_id_ == id) {
            ClearActiveLocked();
            callbacks = callbacks_;
        }
    }
    if (callbacks.on_finished) {
        callbacks.on_finished(*deleted, AlarmFinishReason::kDeleted);
    }
    ESP_LOGI(TAG, "Deleted alarm %lu", static_cast<unsigned long>(id));
    return true;
}

bool AlarmManager::DeleteByKeyword(const std::string& keyword, bool delete_all,
                                   std::vector<uint32_t>& deleted_ids, std::string& error) {
    deleted_ids.clear();
    std::vector<uint32_t> matches;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& alarm : alarms_) {
            if (alarm_sched::ContainsKeyword(alarm.name, keyword) ||
                alarm_sched::ContainsKeyword(alarm.message, keyword)) {
                matches.push_back(alarm.id);
            }
        }
    }
    if (matches.empty()) {
        error = "no alarm matches keyword: " + keyword;
        return false;
    }
    if (matches.size() > 1 && !delete_all) {
        error = "keyword matches multiple alarms (ids:";
        for (uint32_t id : matches) {
            error += " " + std::to_string(id);
        }
        error += "); delete by id or set delete_all=true";
        return false;
    }
    for (uint32_t id : matches) {
        std::string delete_error;
        if (DeleteById(id, delete_error)) {
            deleted_ids.push_back(id);
        } else {
            error = delete_error;
            return !deleted_ids.empty();
        }
    }
    return true;
}

bool AlarmManager::SetEnabled(uint32_t id, bool enabled, int64_t now_epoch,
                              std::string& error) {
    EnsureTimezone();
    std::optional<Alarm> stopped;
    AlarmCallbacks callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Alarm* alarm = FindLocked(id);
        if (alarm == nullptr) {
            error = "no alarm with id " + std::to_string(id);
            return false;
        }
        alarm->enabled = enabled;
        alarm->snooze_until_epoch = 0;
        alarm->next_trigger_epoch =
            enabled && alarm_sched::IsTimeValid(now_epoch)
                ? alarm_sched::NextTrigger(alarm->hour, alarm->minute, alarm->repeat_mask,
                                           now_epoch)
                : 0;
        if (!SaveLocked(error)) {
            return false;
        }
        if (!enabled && active_id_ == id) {
            stopped = *alarm;
            ClearActiveLocked();
            callbacks = callbacks_;
        }
    }
    if (stopped && callbacks.on_finished) {
        callbacks.on_finished(*stopped, AlarmFinishReason::kStopped);
    }
    return true;
}

bool AlarmManager::StopRinging(AlarmFinishReason reason) {
    std::optional<Alarm> active;
    AlarmCallbacks callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_id_ == 0) {
            return false;
        }
        if (Alarm* alarm = FindLocked(active_id_)) {
            active = *alarm;
        }
        ClearActiveLocked();
        callbacks = callbacks_;
    }
    if (active && callbacks.on_finished) {
        callbacks.on_finished(*active, reason);
    }
    return true;
}

bool AlarmManager::StartFallbackRing(const Alarm& alarm, int64_t monotonic_seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool own_server_audio = active_id_ == alarm.id && server_audio_;
    if ((active_id_ != 0 && !own_server_audio) || FindLocked(alarm.id) == nullptr) {
        return false;
    }
    active_id_ = alarm.id;
    ++active_generation_;
    pending_ = false;
    server_audio_ = false;
    ringing_ = true;
    rings_done_ = 0;
    // Ring on the next Tick (within a second) via the repeat path.
    next_ring_monotonic_ = monotonic_seconds;
    ESP_LOGW(TAG, "Alarm %lu falling back to local ring",
             static_cast<unsigned long>(alarm.id));
    return true;
}

bool AlarmManager::Snooze(int minutes, int64_t now_epoch, std::string& error) {
    if (!alarm_sched::IsTimeValid(now_epoch)) {
        error = "device time is not synced yet";
        return false;
    }
    std::optional<Alarm> active;
    AlarmCallbacks callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_id_ == 0) {
            error = "no alarm is ringing";
            return false;
        }
        Alarm* alarm = FindLocked(active_id_);
        if (alarm == nullptr) {
            ClearActiveLocked();
            error = "ringing alarm no longer exists";
            return false;
        }
        int effective = minutes > 0 ? minutes : alarm->snooze_minutes;
        effective = std::clamp(effective, 1, 120);
        alarm->snooze_until_epoch = now_epoch + effective * 60;
        if (!SaveLocked(error)) {
            alarm->snooze_until_epoch = 0;
            return false;
        }
        active = *alarm;
        ClearActiveLocked();
        callbacks = callbacks_;
        ESP_LOGI(TAG, "Alarm %lu snoozed %d minute(s) until %s",
                 static_cast<unsigned long>(active->id), effective,
                 alarm_sched::FormatLocal(active->snooze_until_epoch).c_str());
    }
    if (callbacks.on_finished) {
        callbacks.on_finished(*active, AlarmFinishReason::kSnoozed);
    }
    return true;
}

bool AlarmManager::IsRinging() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ringing_;
}

bool AlarmManager::IsPending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_;
}

bool AlarmManager::IsServerAudio() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return server_audio_;
}

void AlarmManager::ClearServerAudio(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_id_ == id && server_audio_) {
        ClearActiveLocked();
    }
}

uint32_t AlarmManager::ActiveAlarmId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_id_;
}

int64_t AlarmManager::NextTriggerEpoch() const {
    std::lock_guard<std::mutex> lock(mutex_);
    int64_t next = 0;
    for (const auto& alarm : alarms_) {
        for (int64_t candidate : {alarm.snooze_until_epoch,
                                  alarm.enabled ? alarm.next_trigger_epoch : int64_t{0}}) {
            if (candidate > 0 && (next == 0 || candidate < next)) {
                next = candidate;
            }
        }
    }
    return next;
}

void AlarmManager::AdvanceAfterFiringLocked(Alarm& alarm, int64_t occurrence_epoch,
                                            bool was_snooze) {
    alarm.last_fired_epoch = occurrence_epoch;
    if (was_snooze) {
        alarm.snooze_until_epoch = 0;
        return;
    }
    if (alarm.repeat_mask != 0) {
        alarm.next_trigger_epoch = alarm_sched::NextTrigger(
            alarm.hour, alarm.minute, alarm.repeat_mask, occurrence_epoch);
    } else {
        alarm.enabled = false;
        alarm.next_trigger_epoch = 0;
    }
}

bool AlarmManager::MarkServerNotified(uint32_t id, int64_t now_epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    Alarm* alarm = FindLocked(id);
    if (alarm == nullptr) {
        return false;
    }
    if (active_id_ != id) {
        if (active_id_ != 0) {
            return false;  // Another alarm owns the speaker right now.
        }
        // Server fired slightly early/late relative to the local
        // schedule: consume the occurrence so it does not ring again.
        bool consumed = false;
        if (alarm->snooze_until_epoch != 0 &&
            alarm->snooze_until_epoch >= now_epoch - kMissedGraceSeconds &&
            alarm->snooze_until_epoch <= now_epoch + kBusyRetryWindowSeconds) {
            AdvanceAfterFiringLocked(*alarm, alarm->snooze_until_epoch, true);
            consumed = true;
        } else if (alarm->enabled && alarm->next_trigger_epoch != 0 &&
                   alarm->next_trigger_epoch >= now_epoch - kMissedGraceSeconds &&
                   alarm->next_trigger_epoch <= now_epoch + kBusyRetryWindowSeconds) {
            AdvanceAfterFiringLocked(*alarm, alarm->next_trigger_epoch, false);
            consumed = true;
        }
        if (!consumed) {
            return false;
        }
        std::string error;
        SaveLocked(error);
        active_id_ = id;
        ++active_generation_;
    }
    // Stay active through the TTS phase so a second due alarm queues
    // behind this one; StartFallbackRing() transitions to local ringing.
    pending_ = false;
    ringing_ = false;
    server_audio_ = true;
    ESP_LOGI(TAG, "Alarm %lu handled by server notify audio",
             static_cast<unsigned long>(id));
    return true;
}

void AlarmManager::Tick(int64_t now_epoch, int64_t monotonic_seconds) {
    if (!alarm_sched::IsTimeValid(now_epoch)) {
        return;  // Never fire on an unsynced clock.
    }
    EnsureTimezone();

    enum class Action { kNone, kStart, kRepeat, kFinish };
    Action action = Action::kNone;
    std::optional<Alarm> action_alarm;
    int ring_index = 0;
    AlarmFinishReason finish_reason = AlarmFinishReason::kCompleted;
    uint64_t generation = 0;
    AlarmCallbacks callbacks;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        callbacks = callbacks_;

        // First tick after the clock becomes valid: resolve alarms that
        // were created/restored before time sync.
        bool resolved = false;
        for (auto& alarm : alarms_) {
            if (alarm.enabled && alarm.next_trigger_epoch == 0 &&
                alarm.snooze_until_epoch == 0) {
                alarm.next_trigger_epoch = alarm_sched::NextTrigger(
                    alarm.hour, alarm.minute, alarm.repeat_mask, now_epoch);
                resolved = true;
            }
        }
        if (resolved) {
            std::string error;
            SaveLocked(error);
        }

        if (ringing_) {
            if (monotonic_seconds >= next_ring_monotonic_) {
                Alarm* alarm = FindLocked(active_id_);
                if (alarm == nullptr) {
                    ClearActiveLocked();
                } else if (rings_done_ >= alarm->ring_repeat_count) {
                    action = Action::kFinish;
                    action_alarm = *alarm;
                    finish_reason = AlarmFinishReason::kCompleted;
                    ClearActiveLocked();
                } else {
                    ++rings_done_;
                    ring_index = rings_done_;
                    next_ring_monotonic_ = monotonic_seconds + alarm->ring_interval_seconds;
                    action = Action::kRepeat;
                    action_alarm = *alarm;
                }
            }
        } else if (server_audio_) {
            // TTS for the active alarm is playing; a second due alarm
            // remains due and fires right after this one finishes.
        } else if (pending_) {
            if (now_epoch > pending_deadline_epoch_) {
                if (Alarm* alarm = FindLocked(active_id_)) {
                    action_alarm = *alarm;
                }
                action = Action::kFinish;
                finish_reason = AlarmFinishReason::kMissed;
                ClearActiveLocked();
            } else if (monotonic_seconds >= next_retry_monotonic_) {
                if (Alarm* alarm = FindLocked(active_id_)) {
                    action = Action::kStart;
                    action_alarm = *alarm;
                    generation = active_generation_;
                } else {
                    ClearActiveLocked();
                }
            }
        } else {
            // Find the earliest due occurrence (snooze wins ties).
            Alarm* due = nullptr;
            int64_t due_epoch = 0;
            bool due_is_snooze = false;
            for (auto& alarm : alarms_) {
                if (alarm.snooze_until_epoch != 0 && alarm.snooze_until_epoch <= now_epoch &&
                    (due == nullptr || alarm.snooze_until_epoch < due_epoch)) {
                    due = &alarm;
                    due_epoch = alarm.snooze_until_epoch;
                    due_is_snooze = true;
                }
                if (alarm.enabled && alarm.next_trigger_epoch != 0 &&
                    alarm.next_trigger_epoch <= now_epoch &&
                    (due == nullptr || alarm.next_trigger_epoch < due_epoch)) {
                    due = &alarm;
                    due_epoch = alarm.next_trigger_epoch;
                    due_is_snooze = false;
                }
            }
            if (due != nullptr) {
                if (now_epoch - due_epoch > kMissedGraceSeconds) {
                    ESP_LOGW(TAG, "Alarm %lu missed by %lld s; skipping occurrence",
                             static_cast<unsigned long>(due->id),
                             static_cast<long long>(now_epoch - due_epoch));
                    if (due_is_snooze) {
                        due->snooze_until_epoch = 0;
                    } else if (due->repeat_mask != 0) {
                        due->next_trigger_epoch = alarm_sched::NextTrigger(
                            due->hour, due->minute, due->repeat_mask, now_epoch);
                    } else {
                        due->enabled = false;
                        due->next_trigger_epoch = 0;
                    }
                    std::string error;
                    SaveLocked(error);
                } else {
                    AdvanceAfterFiringLocked(*due, due_epoch, due_is_snooze);
                    std::string error;
                    SaveLocked(error);
                    active_id_ = due->id;
                    ++active_generation_;
                    generation = active_generation_;
                    pending_ = true;
                    ringing_ = false;
                    rings_done_ = 0;
                    pending_deadline_epoch_ = now_epoch + kBusyRetryWindowSeconds;
                    next_retry_monotonic_ = monotonic_seconds;
                    action = Action::kStart;
                    action_alarm = *due;
                    ESP_LOGI(TAG, "Alarm %lu due (%s): %s",
                             static_cast<unsigned long>(due->id),
                             alarm_sched::FormatLocal(due_epoch).c_str(),
                             due->name.c_str());
                }
            }
        }
    }

    if (action == Action::kNone || !action_alarm) {
        return;
    }
    if (action == Action::kRepeat) {
        if (callbacks.on_ring_repeat) {
            callbacks.on_ring_repeat(*action_alarm, ring_index);
        }
        return;
    }
    if (action == Action::kFinish) {
        if (callbacks.on_finished) {
            callbacks.on_finished(*action_alarm, finish_reason);
        }
        return;
    }

    // kStart: ask the application to ring locally or play server audio.
    AlarmStartResult result = AlarmStartResult::kBusyRetry;
    if (callbacks.on_start) {
        result = callbacks.on_start(*action_alarm);
    }
    bool superseded = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_id_ != action_alarm->id || active_generation_ != generation) {
            superseded = true;  // Stopped/deleted while on_start was running.
        } else if (result == AlarmStartResult::kLocalRinging) {
            pending_ = false;
            ringing_ = true;
            rings_done_ = 1;
            next_ring_monotonic_ = monotonic_seconds + action_alarm->ring_interval_seconds;
        } else if (result == AlarmStartResult::kServerAudioStarted) {
            pending_ = false;
            ringing_ = false;
            server_audio_ = true;
        } else {
            pending_ = true;
            ringing_ = false;
            next_retry_monotonic_ = monotonic_seconds + 2;
        }
    }
    if (superseded && result == AlarmStartResult::kLocalRinging && callbacks.on_finished) {
        // Undo the ringing UI the application just entered.
        callbacks.on_finished(*action_alarm, AlarmFinishReason::kStopped);
    }
}
