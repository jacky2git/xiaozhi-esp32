#include "alarm/alarm_mcp_tools.h"

#include <ctime>
#include <string>

#include <cJSON.h>

#include "alarm/alarm_manager.h"
#include "alarm/alarm_schedule.h"
#include "cjson_utils.h"
#include "mcp_server.h"

namespace {

cJSON* AlarmToJsonObject(const Alarm& alarm) {
    cJSON* json = cJSON_CreateObject();
    if (json == nullptr) {
        return nullptr;
    }
    cJSON_AddNumberToObject(json, "id", alarm.id);
    cJSON_AddStringToObject(
        json, "time", alarm_sched::FormatTimeOfDay(alarm.hour, alarm.minute).c_str());
    cJSON_AddStringToObject(json, "name", alarm.name.c_str());
    cJSON_AddStringToObject(json, "message", alarm.message.c_str());
    cJSON_AddStringToObject(json, "repeat_days",
                            alarm_sched::RepeatDaysToString(alarm.repeat_mask).c_str());
    cJSON_AddBoolToObject(json, "enabled", alarm.enabled);
    cJSON_AddNumberToObject(json, "ring_repeat_count", alarm.ring_repeat_count);
    cJSON_AddNumberToObject(json, "ring_interval_seconds", alarm.ring_interval_seconds);
    cJSON_AddNumberToObject(json, "snooze_minutes", alarm.snooze_minutes);
    cJSON_AddBoolToObject(json, "has_audio_url", !alarm.audio_url.empty());
    int64_t next = alarm.snooze_until_epoch != 0 ? alarm.snooze_until_epoch
                                                 : alarm.next_trigger_epoch;
    if (next != 0) {
        cJSON_AddStringToObject(json, "next_trigger_local",
                                alarm_sched::FormatLocal(next).c_str());
        cJSON_AddNumberToObject(json, "next_trigger_epoch", static_cast<double>(next));
    } else {
        cJSON_AddNullToObject(json, "next_trigger_local");
    }
    cJSON_AddBoolToObject(json, "snoozed", alarm.snooze_until_epoch != 0);
    return json;
}

std::string JsonToString(cJSON* json) {
    CJsonUniquePtr owner(json);
    if (!owner) {
        return "{}";
    }
    CJsonStringUniquePtr text(cJSON_PrintUnformatted(owner.get()));
    return text ? std::string(text.get()) : std::string("{}");
}

int64_t NowEpoch() { return static_cast<int64_t>(std::time(nullptr)); }

}  // namespace

void RegisterAlarmMcpTools(AlarmManager& manager) {
    auto& mcp = McpServer::GetInstance();

    // Built incrementally: a 9-element Property initializer list would
    // put ~1 KB of temporaries in one stack frame.
    PropertyList create_properties;
    create_properties.AddProperty(Property("hour", kPropertyTypeInteger, 0, 23));
    create_properties.AddProperty(Property("minute", kPropertyTypeInteger, 0, 59));
    create_properties.AddProperty(Property("name", kPropertyTypeString, std::string("")));
    create_properties.AddProperty(
        Property("message", kPropertyTypeString, std::string("")));
    create_properties.AddProperty(
        Property("repeat_days", kPropertyTypeString, std::string("")));
    create_properties.AddProperty(
        Property("ring_repeat_count", kPropertyTypeInteger, 12, 1, 60));
    create_properties.AddProperty(
        Property("ring_interval_seconds", kPropertyTypeInteger, 8, 1, 60));
    create_properties.AddProperty(
        Property("snooze_minutes", kPropertyTypeInteger, 5, 1, 120));
    create_properties.AddProperty(
        Property("audio_url", kPropertyTypeString, std::string("")));

    mcp.AddTool(
        "self.alarm.create",
        "Create an alarm or reminder on this device (Asia/Taipei time). Use when the user "
        "asks to set an alarm/reminder, e.g. wake-up, medicine, meeting. The alarm is stored "
        "on the device and rings locally even if the network is down.\n"
        "Args:\n"
        "  hour: 0-23, minute: 0-59 (24-hour local time)\n"
        "  name: short label such as the purpose\n"
        "  message: reminder text shown on screen\n"
        "  repeat_days: \"\" or \"once\" for one-shot, \"daily\", \"weekdays\", \"weekend\", or a "
        "list like \"Mon,Tue,Wed,Thu,Fri\"\n"
        "  audio_url: optional Ogg Opus URL (e.g. returned by the alarm server tool) played "
        "through the notify channel at trigger time; leave empty for local ringing only\n"
        "Returns the alarm id and next trigger time; confirm both to the user.",
        create_properties,
        [&manager](const PropertyList& properties) -> ToolResult {
            bool ok = false;
            uint8_t mask = alarm_sched::ParseRepeatDays(
                properties["repeat_days"].value<std::string>(), ok);
            if (!ok) {
                return std::unexpected(
                    "invalid repeat_days; use once/daily/weekdays/weekend or Mon,Tue,...");
            }
            Alarm alarm;
            alarm.hour = static_cast<uint8_t>(properties["hour"].value<int>());
            alarm.minute = static_cast<uint8_t>(properties["minute"].value<int>());
            alarm.name = properties["name"].value<std::string>();
            alarm.message = properties["message"].value<std::string>();
            alarm.audio_url = properties["audio_url"].value<std::string>();
            alarm.repeat_mask = mask;
            alarm.ring_repeat_count =
                static_cast<uint8_t>(properties["ring_repeat_count"].value<int>());
            alarm.ring_interval_seconds =
                static_cast<uint16_t>(properties["ring_interval_seconds"].value<int>());
            alarm.snooze_minutes =
                static_cast<uint16_t>(properties["snooze_minutes"].value<int>());

            int64_t now = NowEpoch();
            std::string error;
            auto created = manager.Create(std::move(alarm), now, error);
            if (!created) {
                return std::unexpected(error);
            }
            cJSON* json = AlarmToJsonObject(*created);
            cJSON_AddBoolToObject(json, "ok", true);
            cJSON_AddStringToObject(json, "timezone", "Asia/Taipei");
            cJSON_AddBoolToObject(json, "time_synced", alarm_sched::IsTimeValid(now));
            if (!alarm_sched::IsTimeValid(now)) {
                cJSON_AddStringToObject(
                    json, "warning",
                    "device time not synced yet; next trigger resolves after sync");
            }
            return JsonToString(json);
        });

    mcp.AddTool(
        "self.alarm.list",
        "List all alarms/reminders stored on this device with ids, times, repeat pattern "
        "and next trigger (Asia/Taipei). Call before deleting when the id is unknown.",
        PropertyList(), [&manager](const PropertyList&) -> ToolResult {
            int64_t now = NowEpoch();
            cJSON* json = cJSON_CreateObject();
            cJSON_AddStringToObject(json, "timezone", "Asia/Taipei");
            cJSON_AddBoolToObject(json, "time_synced", alarm_sched::IsTimeValid(now));
            cJSON_AddStringToObject(json, "current_local",
                                    alarm_sched::FormatLocal(now).c_str());
            cJSON_AddNumberToObject(json, "ringing_id", manager.ActiveAlarmId());
            cJSON* array = cJSON_CreateArray();
            for (const auto& alarm : manager.List()) {
                cJSON_AddItemToArray(array, AlarmToJsonObject(alarm));
            }
            cJSON_AddItemToObject(json, "alarms", array);
            return JsonToString(json);
        });

    mcp.AddTool(
        "self.alarm.delete",
        "Delete an alarm/reminder by id, or by keyword matching its name/message. "
        "If the keyword matches several alarms, nothing is deleted unless delete_all=true; "
        "the error lists matching ids so you can ask the user or delete by id.",
        PropertyList({
            Property("id", kPropertyTypeInteger, 0, 0, 1000000),
            Property("keyword", kPropertyTypeString, std::string("")),
            Property("delete_all", kPropertyTypeBoolean, false),
        }),
        [&manager](const PropertyList& properties) -> ToolResult {
            int id = properties["id"].value<int>();
            std::string keyword = properties["keyword"].value<std::string>();
            std::vector<uint32_t> deleted;
            std::string error;
            if (id > 0) {
                if (!manager.DeleteById(static_cast<uint32_t>(id), error)) {
                    return std::unexpected(error);
                }
                deleted.push_back(static_cast<uint32_t>(id));
            } else if (!keyword.empty()) {
                if (!manager.DeleteByKeyword(keyword,
                                             properties["delete_all"].value<bool>(), deleted,
                                             error)) {
                    return std::unexpected(error);
                }
            } else {
                return std::unexpected("provide id or keyword");
            }
            cJSON* json = cJSON_CreateObject();
            cJSON_AddBoolToObject(json, "ok", true);
            cJSON* array = cJSON_CreateArray();
            for (uint32_t deleted_id : deleted) {
                cJSON_AddItemToArray(array, cJSON_CreateNumber(deleted_id));
            }
            cJSON_AddItemToObject(json, "deleted_ids", array);
            return JsonToString(json);
        });

    mcp.AddTool(
        "self.alarm.control",
        "Control alarms: action=\"stop\" stops the currently ringing alarm, "
        "\"snooze\" snoozes it (minutes=0 uses its configured snooze), "
        "\"enable\"/\"disable\" toggles the alarm with the given id without deleting it.",
        PropertyList({
            Property("action", kPropertyTypeString),
            Property("id", kPropertyTypeInteger, 0, 0, 1000000),
            Property("minutes", kPropertyTypeInteger, 0, 0, 120),
        }),
        [&manager](const PropertyList& properties) -> ToolResult {
            std::string action =
                alarm_sched::ToLowerAscii(properties["action"].value<std::string>());
            int id = properties["id"].value<int>();
            std::string error;
            bool ok = false;
            if (action == "stop") {
                ok = manager.StopRinging();
                if (!ok) {
                    error = "no alarm is ringing";
                }
            } else if (action == "snooze") {
                ok = manager.Snooze(properties["minutes"].value<int>(), NowEpoch(), error);
            } else if (action == "enable" || action == "disable") {
                if (id <= 0) {
                    return std::unexpected("id is required for enable/disable");
                }
                ok = manager.SetEnabled(static_cast<uint32_t>(id), action == "enable",
                                        NowEpoch(), error);
            } else {
                return std::unexpected("action must be stop, snooze, enable or disable");
            }
            if (!ok) {
                return std::unexpected(error);
            }
            cJSON* json = cJSON_CreateObject();
            cJSON_AddBoolToObject(json, "ok", true);
            cJSON_AddStringToObject(json, "action", action.c_str());
            return JsonToString(json);
        });
}
