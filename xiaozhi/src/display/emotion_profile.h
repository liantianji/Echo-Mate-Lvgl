#ifndef ZHI_EYE_DISPLAY_EMOTION_PROFILE_H
#define ZHI_EYE_DISPLAY_EMOTION_PROFILE_H

// 小智服务器在 `llm` 消息中以简短 ASCII 名称发送情绪。让渲染数据独立于 LVGL，
// 这样显示层和可选执行器（例如头部电机驱动）都能使用相同的规范名称。

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace zhi {
namespace display {

struct EmotionProfile {
    const char* name;
    uint32_t face_color;  // RGB888；由渲染器转换为 lv_color_t。
    uint8_t eye_width_percent;
    uint8_t eye_height_percent;
    uint8_t left_eye_height_percent;
    uint8_t right_eye_height_percent;
    int8_t eye_y_percent;
    uint8_t mouth_width_percent;
    uint8_t mouth_height_percent;
    int8_t mouth_y_percent;
    uint8_t mouth_radius_percent;
    bool wink_left;
    bool wink_right;
    uint16_t blink_period_ms;
    uint16_t blink_duration_ms;
};

// 当前小智官方资源使用的 18 个表情名称，以及一些常见的 LLM 扩展。
// `neutral` 仅用于静态回退姿态；`idle`、`low_battery` 等官方状态动画尚未
// 接入此渲染器。
inline constexpr EmotionProfile kEmotionProfiles[] = {
    // 名称          脸色      眼宽 眼高 左眼 右眼 眼Y  嘴宽  嘴高  嘴Y  圆角 左眨 右眨 周期  时长
    {"neutral",      0xf4c95d, 10,   8,    8,    8,   -10,   25,     5,    14,  100, false, false,    0,   0},
    {"happy",        0xf4d35e, 11,   7,    5,    5,   -9,    28,     5,    13,  100, false, false, 1800, 120},
    // 大笑使用更开阔的弧形眼和较浅的嘴型，避免旧版张口过大造成惊吓感。
    {"laughing",     0xffcf5a, 13,   7,    6,    6,   -10,   34,     8,    15,  100, false, false, 1050, 130},
    {"funny",        0xffb347, 11,   8,    8,    6,   -9,    27,     8,    14,  100, false, false, 1500, 120},
    {"loving",       0xf09ab0, 9,    7,    7,    7,   -10,   29,     7,    14,  100, false, false, 1800, 120},
    {"embarrassed",  0xe9a36f, 10,   6,    5,    5,   -8,    22,     4,    15,  100, false, false, 2100, 100},
    {"confident",    0x8bd17c, 12,   6,    5,    5,   -9,    29,     6,    14,  100, false, false, 1900, 110},
    {"delicious",    0xf4b942, 10,   7,    6,    6,   -9,    30,     9,    14,  100, false, false, 1300, 120},
    {"sad",          0x739bd0, 10,   7,    6,    6,   -8,    20,     4,    17,   75, false, false, 2600, 120},
    {"crying",       0x4f8bb8, 10,   6,    5,    5,   -7,    16,     5,    17,  100, false, false, 1300, 170},
    {"sleepy",       0x8e86b8, 11,   4,    3,    3,   -5,    19,     3,    16,   65, false, false, 3000, 180},
    {"silly",        0xc0a3e5, 12,   7,    7,    5,   -9,    28,     7,    14,  100, false, true,  1250, 130},
    {"angry",        0xe66a5b, 11,   6,    5,    5,   -9,    22,     5,    16,   65, false, false, 1000, 100},
    {"surprised",    0xf3b562, 12,   9,    9,    9,   -10,   15,     9,    15,  100, false, false,    0,   0},
    {"shocked",      0xf09b78, 13,  10,   10,   10,  -11,   18,    11,    15,  100, false, false, 1100, 120},
    {"thinking",     0x89a6cf, 10,   8,   10,    5,   -9,    21,     5,    15,   75, false, false, 2400, 140},
    {"winking",      0xf4c95d, 11,   8,    8,    8,   -10,   25,     5,    14,  100, true,  false, 1800, 180},
    {"relaxed",      0x8ec7a5, 11,   5,    4,    4,   -6,    24,     4,    15,   80, false, false, 2600, 150},
    {"confused",     0xb89ecb, 11,   8,    6,   10,   -9,    20,     5,    15,   70, false, false, 1400, 100},

    // 常见的服务器/LLM 扩展。将它们作为独立配置，而不是静默折叠到 neutral，
    // 这样未来服务开始使用这些名称时无需更新固件。
    {"disappointed", 0x6685a8, 10,   6,    5,    5,   -7,    17,     4,    17,   75, false, false,    0,   0},
    {"scared",       0xd47783, 13,  10,   10,   10,  -11,   15,    12,    15,  100, false, false,  800, 100},
    {"worried",      0xd39b6a, 11,   7,    5,    8,   -8,    19,     4,    16,   70, false, false, 1600, 120},
    {"excited",      0xffa94d, 12,  10,   10,   10,  -10,   29,     9,    14,  100, false, false,  900, 110},
    {"disgusted",    0x8ca36b, 10,   6,    6,    4,   -7,    19,     4,    16,   65, false, false, 1800, 100},
};

struct EmotionAlias {
    const char* alias;
    const char* canonical;
};

inline constexpr EmotionAlias kEmotionAliases[] = {
    {"idle", "neutral"},       {"standby", "neutral"},   {"default", "neutral"},
    {"normal", "neutral"},     {"robot", "neutral"},     {"robot_2", "neutral"},
    {"staticstate", "neutral"},{"wake", "neutral"},     {"awake", "neutral"},
    {"joy", "happy"},          {"joyful", "happy"},      {"cheerful", "happy"},
    {"smile", "happy"},         {"smiling", "happy"},     {"happiness", "happy"},
    {"laugh", "laughing"},      {"lol", "laughing"},      {"amused", "funny"},
    {"love", "loving"},         {"affectionate", "loving"},{"heart", "loving"},
    {"shy", "embarrassed"},     {"blushing", "embarrassed"},
    {"proud", "confident"},     {"self_assured", "confident"},
    {"confidence", "confident"}, {"self_confident", "confident"}, {"自信", "confident"},
    {"tasty", "delicious"},     {"yummy", "delicious"},   {"yum", "delicious"},
    {"unhappy", "sad"},         {"sorrow", "sad"},        {"sorrowful", "sad"},
    {"gloomy", "sad"},          {"down", "sad"},
    {"tears", "crying"},        {"tearful", "crying"},
    {"tired", "sleepy"},        {"drowsy", "sleepy"},     {"asleep", "sleepy"},
    {"goofy", "silly"},         {"playful", "silly"},     {"mischievous", "silly"},
    {"joking", "silly"},        {"teasing", "silly"},      {"mischief", "silly"},
    {"humor", "silly"},         {"goof", "silly"},         {"funny_face", "silly"},
    {"naughty", "silly"},       {"cheeky", "silly"},       {"顽皮", "silly"},
    {"调皮", "silly"},         {"鬼脸", "silly"},         {"吐舌头", "silly"},
    {"mad", "angry"},           {"furious", "angry"},     {"irritated", "angry"},
    {"frustrated", "angry"},
    {"surprise", "surprised"},  {"astonished", "surprised"},{"amazed", "surprised"},
    {"stunned", "shocked"},     {"startled", "shocked"},  {"panic", "shocked"},
    {"pondering", "thinking"},  {"considering", "thinking"}, {"curious", "thinking"},
    {"wink", "winking"},        {"blink", "winking"},
    {"calm", "relaxed"},        {"serene", "relaxed"},    {"chill", "relaxed"},
    {"puzzled", "confused"},    {"uncertain", "confused"},
    {"anxious", "worried"},     {"nervous", "worried"},   {"concerned", "worried"},
    {"afraid", "scared"},       {"fearful", "scared"},    {"fear", "scared"},
};

// 将标点和大小写变体（例如 "Happy"、"happy-face"、"happy face"）转换为稳定
// 的键。情绪值属于协议数据，因此格式错误或过长的输入直接按未知情绪处理。
inline std::string NormalizeEmotionKey(std::string_view emotion) {
    std::string key;
    if (emotion.size() > 128) return key;
    key.reserve(emotion.size());
    for (unsigned char c : emotion) {
        if (std::isalnum(c)) {
            key.push_back(static_cast<char>(std::tolower(c)));
        } else if (c == '_' || c == '-' || std::isspace(c)) {
            if (!key.empty() && key.back() != '_') key.push_back('_');
        }
    }
    while (!key.empty() && key.back() == '_') key.pop_back();
    for (const std::string suffix : {"_face", "_emotion"}) {
        if (key.size() > suffix.size() && key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0)
            key.resize(key.size() - suffix.size());
    }
    return key;
}

inline std::string KnownEmotion(std::string_view emotion) {
    for (const auto& alias : kEmotionAliases) {
        if (emotion == alias.alias) return alias.canonical;
    }
    const std::string key = NormalizeEmotionKey(emotion);
    for (const auto& profile : kEmotionProfiles) {
        if (key == profile.name) return profile.name;
    }
    for (const auto& alias : kEmotionAliases) {
        if (key == alias.alias) return alias.canonical;
    }
    return {};
}

inline std::string CanonicalEmotion(std::string_view emotion) {
    const std::string known = KnownEmotion(emotion);
    return known.empty() ? "neutral" : known;
}

// Only explicit requests trigger a local expression; ordinary sentiment stays with the server.
inline std::string RequestedEmotion(std::string_view text) {
    for (const char* negative : {"不要", "别", "不想", "don't", "do not"})
        if (text.find(negative) != std::string_view::npos) return {};
    for (const char* phrase : {"做个鬼脸", "做一个鬼脸", "做鬼脸", "吐舌头", "调皮一点", "顽皮一点", "silly", "Silly"})
        if (text.find(phrase) != std::string_view::npos) return "silly";
    for (const char* phrase : {"自信的表情", "自信表情", "自信一点", "confident", "confidence"})
        if (text.find(phrase) != std::string_view::npos) return "confident";
    return {};
}

inline const EmotionProfile& EmotionProfileFor(std::string_view emotion) {
    const std::string canonical = CanonicalEmotion(emotion);
    for (const auto& profile : kEmotionProfiles) {
        if (canonical == profile.name) return profile;
    }
    // 保留防御性回退，以防表格被错误修改。
    return kEmotionProfiles[0];
}

inline bool EmotionRequiresHeadShake(std::string_view emotion) {
    const std::string canonical = CanonicalEmotion(emotion);
    return canonical == "sad" || canonical == "crying" ||
           canonical == "disappointed" || canonical == "worried";
}

}  // namespace display
}  // namespace zhi

#endif  // ZHI_EYE_DISPLAY_EMOTION_PROFILE_H
