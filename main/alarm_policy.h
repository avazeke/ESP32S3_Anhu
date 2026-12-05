#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace AlarmPolicy {
constexpr int64_t kSecond = 1000000;
constexpr int64_t DurationUs(bool normal) { return (normal ? 10 : 60) * kSecond; }

template<size_t N>
inline bool ConsumeLongest(std::string_view& text, const std::string_view (&words)[N]) {
    size_t matched = 0;
    for (auto word : words) {
        if (word.size() > matched && text.substr(0, word.size()) == word) matched = word.size();
    }
    if (!matched) return false;
    text.remove_prefix(matched);
    return true;
}

inline bool IsStopPhrase(std::string text) {
    if (text.empty() || text.size() > 512) return false;
    // ASR may insert punctuation or join two short acknowledgements. Normalize
    // separators, then require the ENTIRE utterance to consist of stop clauses.
    constexpr std::string_view separators[] = {" ", "\t", "\r", "\n", "　", "，", "。", "！", "？", ",", ".", "!", "?", "：", ":", "；", ";", "、"};
    for (auto separator : separators) {
        for (size_t pos; (pos = text.find(separator)) != std::string::npos;) text.erase(pos, separator.size());
    }
    constexpr std::string_view prefixes[] = {"你好小智", "小智小智", "小智", "麻烦你", "麻烦", "请你", "请", "帮我", "你", "现在", "赶紧", "快点", "快"};
    constexpr std::string_view phrases[] = {
        "停", "停下", "停下来", "停一下", "停止", "停止一下", "别吵了",
        "收到", "收到了", "我收到了", "知道了", "我知道了", "已经知道了", "我已经知道了",
        "明白了", "我明白了", "听到了", "我听到了", "好了", "好啦", "可以了",
        "关闭闹钟", "停止闹钟", "关掉闹钟", "关闭提醒", "停止提醒", "关掉提醒",
        "停止播报", "关闭播报", "停止说话", "停止提醒我",
        "不用说了", "别说了", "不要说了", "别再说了", "不用再说了", "不要再说了",
        "不用提醒了", "别提醒了", "不要提醒了", "不用再提醒了", "别再提醒了", "不要再提醒了",
        "不用播报了", "别播报了", "不要播报了", "把闹钟关掉", "把提醒关掉", "把闹钟关闭", "把提醒关闭",
        "停止这个闹钟", "关闭这个闹钟", "关掉这个闹钟", "停止这个提醒", "关闭这个提醒"
    };
    constexpr std::string_view suffixes[] = {"谢谢你", "谢谢", "吧", "啊", "呀", "哦", "啦", "了"};
    std::string_view remaining = text;
    bool stopped = false;
    while (!remaining.empty()) {
        while (ConsumeLongest(remaining, prefixes)) {}
        if (!ConsumeLongest(remaining, phrases)) return false;
        stopped = true;
        while (ConsumeLongest(remaining, suffixes)) {}
    }
    return stopped;
}

// Fixed, timer-limited beeps leave a quiet window for the microphone. A raw VAD
// flag must not postpone them: buzzer pickup or background noise can hold it high.
class BuzzerPattern {
public:
    void Start(int64_t now, int64_t duration) {
        deadline_ = now + duration;
        next_beep_ = now;
    }
    // -1: no change; 0: silence now; >0: beep for that many milliseconds.
    int Tick(int64_t now) {
        if (now >= deadline_) return 0;
        if (now < next_beep_) return -1;
        next_beep_ = now + 2 * kSecond;
        return static_cast<int>(std::min<int64_t>(200, (deadline_ - now) / 1000));
    }
private:
    int64_t deadline_ = 0;
    int64_t next_beep_ = 0;
};
}
