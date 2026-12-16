#ifndef ALARM_ALARM_SCHEDULE_H_
#define ALARM_ALARM_SCHEDULE_H_

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <string_view>

// Pure scheduling helpers for the alarm feature. Kept free of ESP-IDF
// dependencies so the same logic can be unit-tested on a host machine.
// All wall-clock interpretation uses the process timezone, which the
// application pins to Asia/Taipei (POSIX "CST-8", no daylight saving).
namespace alarm_sched {

// Epoch seconds before this are treated as "clock not synced yet"
// (2024-01-01T00:00:00Z). A freshly booted ESP32 starts near 1970.
inline constexpr int64_t kMinValidEpoch = 1704067200;

inline bool IsTimeValid(int64_t epoch) { return epoch >= kMinValidEpoch; }

// Repeat mask bits follow struct tm::tm_wday: bit 0 = Sunday .. bit 6 =
// Saturday. A mask of 0 means a one-shot alarm.
inline constexpr uint8_t kMaskWeekdays = 0b0111110;  // Mon..Fri
inline constexpr uint8_t kMaskWeekend = 0b1000001;   // Sun + Sat
inline constexpr uint8_t kMaskDaily = 0b1111111;

inline std::string Trim(std::string_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

inline std::string ToLowerAscii(std::string_view text) {
    std::string result(text);
    for (char& ch : result) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return result;
}

// Parses values such as "", "once", "daily", "weekdays", "weekend",
// "Mon,Tue,Wed", "星期一、星期三、星期五", "每天", "平日", "週末".
// Sets ok=false for an unrecognised token instead of guessing.
inline uint8_t ParseRepeatDays(std::string_view input, bool& ok) {
    ok = true;
    std::string text = Trim(input);
    if (text.empty()) {
        return 0;
    }

    // Normalise separators (including full-width ones) to commas.
    std::string normalised;
    normalised.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        // 、 ， ； are three-byte UTF-8 sequences.
        if (i + 2 < text.size() && static_cast<unsigned char>(text[i]) == 0xE3 &&
            static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            static_cast<unsigned char>(text[i + 2]) == 0x81) {
            normalised.push_back(',');
            i += 3;
        } else if (i + 2 < text.size() && static_cast<unsigned char>(text[i]) == 0xEF &&
                   static_cast<unsigned char>(text[i + 1]) == 0xBC &&
                   (static_cast<unsigned char>(text[i + 2]) == 0x8C ||
                    static_cast<unsigned char>(text[i + 2]) == 0x9B)) {
            normalised.push_back(',');
            i += 3;
        } else if (text[i] == ';' || text[i] == '/' || text[i] == '|' || text[i] == ' ') {
            normalised.push_back(',');
            ++i;
        } else {
            normalised.push_back(text[i]);
            ++i;
        }
    }

    uint8_t mask = 0;
    size_t start = 0;
    while (start <= normalised.size()) {
        size_t comma = normalised.find(',', start);
        std::string token = Trim(std::string_view(normalised).substr(
            start, comma == std::string::npos ? std::string::npos : comma - start));
        start = comma == std::string::npos ? normalised.size() + 1 : comma + 1;
        if (token.empty()) {
            continue;
        }
        std::string lower = ToLowerAscii(token);

        if (lower == "once" || lower == "one-shot" || lower == "oneshot" || token == "單次" ||
            token == "一次" || token == "不重複") {
            continue;
        } else if (lower == "daily" || lower == "everyday" || lower == "every_day" ||
                   lower == "every-day" || token == "每天" || token == "每日") {
            mask |= kMaskDaily;
        } else if (lower == "weekdays" || lower == "weekday" || token == "平日" ||
                   token == "工作日") {
            mask |= kMaskWeekdays;
        } else if (lower == "weekend" || token == "週末" || token == "周末") {
            mask |= kMaskWeekend;
        } else if (lower == "sun" || lower == "sunday" || token == "星期日" ||
                   token == "星期天" || token == "週日" || token == "周日" || token == "日") {
            mask |= static_cast<uint8_t>(1u << 0);
        } else if (lower == "mon" || lower == "monday" || token == "星期一" ||
                   token == "週一" || token == "周一" || token == "一") {
            mask |= static_cast<uint8_t>(1u << 1);
        } else if (lower == "tue" || lower == "tues" || lower == "tuesday" ||
                   token == "星期二" || token == "週二" || token == "周二" || token == "二") {
            mask |= static_cast<uint8_t>(1u << 2);
        } else if (lower == "wed" || lower == "wednesday" || token == "星期三" ||
                   token == "週三" || token == "周三" || token == "三") {
            mask |= static_cast<uint8_t>(1u << 3);
        } else if (lower == "thu" || lower == "thur" || lower == "thurs" ||
                   lower == "thursday" || token == "星期四" || token == "週四" ||
                   token == "周四" || token == "四") {
            mask |= static_cast<uint8_t>(1u << 4);
        } else if (lower == "fri" || lower == "friday" || token == "星期五" ||
                   token == "週五" || token == "周五" || token == "五") {
            mask |= static_cast<uint8_t>(1u << 5);
        } else if (lower == "sat" || lower == "saturday" || token == "星期六" ||
                   token == "週六" || token == "周六" || token == "六") {
            mask |= static_cast<uint8_t>(1u << 6);
        } else {
            ok = false;
            return 0;
        }
    }
    return mask;
}

inline std::string RepeatDaysToString(uint8_t mask) {
    if (mask == 0) {
        return "once";
    }
    if (mask == kMaskDaily) {
        return "daily";
    }
    if (mask == kMaskWeekdays) {
        return "weekdays";
    }
    if (mask == kMaskWeekend) {
        return "weekend";
    }
    static const char* kNames[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    std::string result;
    for (int day = 0; day < 7; ++day) {
        if (mask & (1u << day)) {
            if (!result.empty()) {
                result += ",";
            }
            result += kNames[day];
        }
    }
    return result;
}

// First occurrence of hour:minute strictly after `after_epoch`, honouring
// the repeat mask (0 = any day, i.e. one-shot). Returns 0 on failure.
// Strictly-after matters both at creation time (setting 07:00 at exactly
// 07:00:00 means tomorrow) and when advancing a repeating alarm past the
// occurrence that just fired.
inline int64_t NextTrigger(int hour, int minute, uint8_t repeat_mask, int64_t after_epoch) {
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || !IsTimeValid(after_epoch)) {
        return 0;
    }
    std::time_t after = static_cast<std::time_t>(after_epoch);
    std::tm base{};
    if (localtime_r(&after, &base) == nullptr) {
        return 0;
    }
    for (int offset = 0; offset <= 8; ++offset) {
        std::tm candidate = base;
        candidate.tm_mday += offset;
        candidate.tm_hour = hour;
        candidate.tm_min = minute;
        candidate.tm_sec = 0;
        candidate.tm_isdst = -1;
        std::time_t epoch = std::mktime(&candidate);  // normalises mday/wday
        if (epoch == static_cast<std::time_t>(-1) ||
            static_cast<int64_t>(epoch) <= after_epoch) {
            continue;
        }
        if (repeat_mask != 0 && !(repeat_mask & (1u << candidate.tm_wday))) {
            continue;
        }
        return static_cast<int64_t>(epoch);
    }
    return 0;
}

inline std::string FormatLocal(int64_t epoch) {
    if (!IsTimeValid(epoch)) {
        return "";
    }
    std::time_t value = static_cast<std::time_t>(epoch);
    std::tm local{};
    if (localtime_r(&value, &local) == nullptr) {
        return "";
    }
    char buffer[32];
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local) == 0) {
        return "";
    }
    return buffer;
}

inline std::string FormatTimeOfDay(int hour, int minute) {
    char buffer[8];
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d", hour, minute);
    return buffer;
}

// ASCII case-insensitive substring search. UTF-8 keywords still match
// byte-for-byte, which is what Chinese name/message search needs.
inline bool ContainsKeyword(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return false;
    }
    std::string hay = ToLowerAscii(haystack);
    std::string need = ToLowerAscii(Trim(needle));
    return !need.empty() && hay.find(need) != std::string::npos;
}

}  // namespace alarm_sched

#endif  // ALARM_ALARM_SCHEDULE_H_
