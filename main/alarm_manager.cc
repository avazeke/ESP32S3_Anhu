#include "alarm_manager.h"
#include "application.h"
#include "my_buzzer.h"
#include "mcp_server.h"
#include "settings.h"
#include "audio/local_tts.h"
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <climits>
#include <stdexcept>
#include <esp_log.h>
#include <esp_sntp.h>
#include <nvs.h>
#include <cJSON.h>

namespace {
constexpr char kTag[] = "Alarm";
constexpr size_t kMaxAlarms = 32;
constexpr int64_t kSecond = 1000000;
// [Co] 这是服务断开后的补偿窗口，不等同于蜂鸣器最长响铃时间。
constexpr int64_t kMissedAlarmGraceSeconds = 10 * 60;
constexpr int64_t kListenRetryIntervalUs = 5 * kSecond;

// [Co] NVS 使用带版本的 JSON，避免直接存 struct 的填充字节和 time_t ABI。
std::string Encode(const std::vector<Alarm>& alarms) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON* list = cJSON_AddArrayToObject(root, "alarms");
    for (const auto& a : alarms) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", a.id);
        cJSON_AddNumberToObject(item, "target_time", static_cast<double>(a.target_time));
        cJSON_AddBoolToObject(item, "is_relative", a.is_relative);
        cJSON_AddNumberToObject(item, "type", static_cast<int>(a.type));
        cJSON_AddStringToObject(item, "custom_text", a.custom_text);
        cJSON_AddBoolToObject(item, "repeat_daily", a.repeat_daily);
        cJSON_AddItemToArray(list, item);
    }
    char* json = cJSON_PrintUnformatted(root);
    if (!json) { cJSON_Delete(root); throw std::runtime_error("Alarm JSON allocation failed"); }
    std::string result(json);
    cJSON_free(json);
    cJSON_Delete(root);
    return result;
}
time_t NextDay(time_t target, time_t now) {
    tm local{};
    localtime_r(&target, &local);
    const int hour = local.tm_hour;
    const int minute = local.tm_min;
    const int second = local.tm_sec;
    localtime_r(&now, &local);
    local.tm_hour = hour; local.tm_min = minute; local.tm_sec = second; local.tm_isdst = -1;
    time_t next = mktime(&local);
    if (next <= now) { ++local.tm_mday; local.tm_isdst = -1; next = mktime(&local); }
    return next;
}
}

AlarmManager& AlarmManager::GetInstance() {
    // [Co] 与板级对象一样常驻，避免退出阶段与定时器/任务析构顺序冲突。
    static auto* instance = new AlarmManager;
    return *instance;
}

void AlarmManager::Init(MyBuzzer* buzzer) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_) return;
    if (!buzzer) throw std::runtime_error("Alarm buzzer unavailable");
    buzzer_ = buzzer;
    setenv("TZ", "CST-8", 1);
    tzset();
    try { LoadLocked(); }
    catch (const std::exception& e) {
        // [Co] 损坏的闹钟记录不应导致整机反复重启；保留 Flash 数据供排查。
        alarms_.clear(); ESP_LOGE(kTag, "Cannot restore alarms: %s", e.what());
    }
    // [Co] 保留升级前单闹钟；等首次 SNTP 后转换为 UTC 目标时间，仅迁移一次。
    Settings legacy("alarm", false);
    if (alarms_.empty() && legacy.GetBool("active", false)) {
        legacy_hour_ = legacy.GetInt("hour", -1);
        legacy_minute_ = legacy.GetInt("minute", -1);
    }
    esp_timer_create_args_t args{};
    args.callback = TimerCallback; args.arg = this; args.name = "alarm_next";
    ESP_ERROR_CHECK(esp_timer_create(&args, &timer_));
    if (xTaskCreate(WorkerEntry, "alarm_worker", 6144, this, 3, &worker_) != pdPASS) {
        throw std::runtime_error("Cannot create alarm worker");
    }
    ESP_LOGI(kTag, "Ready: %u saved alarms, timezone CST-8", static_cast<unsigned>(alarms_.size()));
}

void AlarmManager::StartTimeSync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sntp_started_) return;
    // [Co] 在网络连接事件后启动；未成功收到 SNTP 时间之前不接受新闹钟、不触发恢复闹钟。
    esp_sntp_set_time_sync_notification_cb([](timeval*) {
        auto& manager = GetInstance();
        manager.time_ready_.store(true);
        if (manager.worker_) xTaskNotifyGive(manager.worker_);
        ESP_LOGI(kTag, "SNTP synchronized (UTC)");
    });
    if (!esp_sntp_enabled()) {
        esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "ntp.aliyun.com");
        esp_sntp_setservername(1, "pool.ntp.org");
        esp_sntp_init();
    }
    sntp_started_ = true;
}

int AlarmManager::SetAlarm(int hour, int minute, int second, AlarmType type, const std::string& text,
                           bool relative, int duration_minutes, int duration_seconds,
                           bool repeat_daily) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!worker_ || !time_ready_.load()) throw std::runtime_error("SNTP time not synchronized; retry after network sync");
    const int64_t relative_seconds = static_cast<int64_t>(duration_minutes) * 60 + duration_seconds;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59 ||
        (relative && (duration_minutes < 0 || duration_minutes > 525600 ||
                      duration_seconds < 0 || duration_seconds > 59 ||
                      relative_seconds < 1 || relative_seconds > 525600LL * 60)) ||
        (relative && repeat_daily)) throw std::invalid_argument("Invalid time or relative daily repeat");
    if (type == AlarmType::CUSTOM && (text.empty() || text.size() >= sizeof(Alarm::custom_text))) {
        throw std::invalid_argument("custom_text must contain 1..31 UTF-8 bytes (about 10 Chinese characters)");
    }
    const time_t now = time(nullptr);
    Alarm alarm{};
    alarm.target_time = relative ? now + static_cast<time_t>(relative_seconds) : now;
    if (!relative) {
        tm local{}; localtime_r(&now, &local);
        local.tm_hour = hour; local.tm_min = minute; local.tm_sec = second; local.tm_isdst = -1;
        alarm.target_time = mktime(&local);
        if (alarm.target_time <= now) { ++local.tm_mday; local.tm_isdst = -1; alarm.target_time = mktime(&local); }
    }
    alarm.is_relative = relative; alarm.type = type; alarm.repeat_daily = repeat_daily;
    if (type == AlarmType::CUSTOM) std::memcpy(alarm.custom_text, text.c_str(), text.size() + 1);
    auto updated = alarms_;
    int next_id = 1;
    auto conflict = updated.end();
    for (auto it = updated.begin(); it != updated.end(); ++it) {
        next_id = std::max(next_id, it->id + 1);
        // [Co] 绝对闹钟按同一时间戳覆盖，相对闹钟保留精确到秒的目标时间。
        if (it->target_time == alarm.target_time) conflict = it;
    }
    alarm.id = conflict == updated.end() ? next_id : conflict->id;
    if (conflict != updated.end()) *conflict = alarm;
    else { if (updated.size() >= kMaxAlarms) throw std::runtime_error("Alarm limit reached (32)"); updated.push_back(alarm); }
    SaveLocked(updated);
    alarms_ = std::move(updated);
    ArmLocked();
    xTaskNotifyGive(worker_);
    // [Co] ESP32 的 nano printf 对此处的 long long 可变参数不可靠，time_t 使用 long 输出。
    ESP_LOGI(kTag, "Set id=%d target=%ld (%02d:%02d:%02d, relative=%d)", alarm.id,
        static_cast<long>(alarm.target_time), hour, minute, second, relative ? 1 : 0);
    return alarm.id;
}

int AlarmManager::DeleteAlarm(int hour, int minute) {
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) throw std::invalid_argument("Invalid hour/minute");
    std::lock_guard<std::mutex> lock(mutex_);
    auto updated = alarms_;
    updated.erase(std::remove_if(updated.begin(), updated.end(), [=](const Alarm& a) {
        tm local{}; localtime_r(&a.target_time, &local);
        return local.tm_hour == hour && local.tm_min == minute;
    }), updated.end());
    int count = static_cast<int>(alarms_.size() - updated.size());
    SaveLocked(updated); alarms_ = std::move(updated); ArmLocked();
    // [Co] 删除正在响铃的时间也解除本次警报；stop 不删除其他未来闹钟。
    if (state_ != AlarmState::IDLE) {
        tm local{}; localtime_r(&active_.target_time, &local);
        if (local.tm_hour == hour && local.tm_min == minute) { StopLocked("active alarm deleted"); if (count == 0) ++count; }
    }
    return count;
}

int AlarmManager::DeleteAlarmById(int id) {
    if (id < 1) throw std::invalid_argument("Invalid alarm id");
    std::lock_guard<std::mutex> lock(mutex_);
    auto updated = alarms_;
    updated.erase(std::remove_if(updated.begin(), updated.end(), [=](const Alarm& a) {
        return a.id == id;
    }), updated.end());
    int count = static_cast<int>(alarms_.size() - updated.size());
    SaveLocked(updated);
    alarms_ = std::move(updated);
    ArmLocked();
    if (state_ != AlarmState::IDLE && active_.id == id) {
        StopLocked("active alarm deleted");
        if (count == 0) ++count;
    }
    return count;
}

std::string AlarmManager::Query() {
    std::lock_guard<std::mutex> lock(mutex_);
    cJSON* root = cJSON_Parse(Encode(alarms_).c_str());
    cJSON_AddBoolToObject(root, "time_synced", time_ready_.load());
    cJSON_AddNumberToObject(root, "state", static_cast<int>(state_));
    cJSON_AddNumberToObject(root, "active_id", state_ == AlarmState::IDLE ? 0 : active_.id);
    cJSON* list = cJSON_GetObjectItem(root, "alarms");
    for (size_t i = 0; i < alarms_.size(); ++i) {
        tm local{}; localtime_r(&alarms_[i].target_time, &local);
        char formatted[32]; strftime(formatted, sizeof(formatted), "%Y-%m-%d %H:%M:%S", &local);
        cJSON_AddStringToObject(cJSON_GetArrayItem(list, i), "local_time", formatted);
    }
    char* json = cJSON_PrintUnformatted(root);
    if (!json) { cJSON_Delete(root); throw std::runtime_error("Alarm query allocation failed"); }
    std::string result(json); cJSON_free(json); cJSON_Delete(root); return result;
}

void AlarmManager::StopLocked(const char* reason) {
    const long elapsed_ms = state_ == AlarmState::IDLE ? 0 : static_cast<long>((esp_timer_get_time() - started_us_) / 1000);
    // Invalidate queued PCM immediately, even if the main-task stop is delayed.
    LocalTts::GetInstance().Cancel();
    buzzer_->Stop();
    state_ = AlarmState::IDLE; waiting_tts_ = false; stream_stopped_ = false;
    const uint32_t token = ++generation_;
    // [Co] 连续多次停止时，每次都投递最新代次，避免旧停止失效后没有新停止执行。
    Application::GetInstance().Schedule([this, token] {
        // [Co] 代次校验避免迟到的停止命令打断下一只闹钟。
        std::lock_guard<std::mutex> lock(mutex_);
        if (generation_ == token && state_ == AlarmState::IDLE) {
            Application::GetInstance().StopAlarmSpeech();
        }
    });
    ESP_LOGI(kTag, "Stopped; state=IDLE reason=%s elapsed_ms=%ld", reason, elapsed_ms);
}

void AlarmManager::StopAlarm() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (buzzer_) StopLocked("stop command");
}

bool AlarmManager::HandleVoiceInput(const std::string& text) {
    if (!AlarmPolicy::IsStopPhrase(text)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == AlarmState::IDLE) return false;
    ESP_LOGI(kTag, "Voice stop accepted: %s", text.c_str());
    StopLocked("voice stop"); return true;
}

void AlarmManager::OnTtsStopped() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (waiting_tts_) stream_stopped_ = true;
    if (worker_) xTaskNotifyGive(worker_);
}

bool AlarmManager::IsCurrent(uint32_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_ == generation && state_ == AlarmState::SPEAKING;
}

bool AlarmManager::IsActive() {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ != AlarmState::IDLE;
}

void AlarmManager::TimerCallback(void* arg) {
    // [Co] 定时器只通知工作任务，绝不在共享 esp_timer 任务里访问 NVS 或播报。
    auto* self = static_cast<AlarmManager*>(arg);
    if (self->worker_) xTaskNotifyGive(self->worker_);
}
void AlarmManager::WorkerEntry(void* arg) { static_cast<AlarmManager*>(arg)->Run(); }
void AlarmManager::Run() {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
        std::lock_guard<std::mutex> lock(mutex_);
        try { TickLocked(); ArmLocked(); }
        catch (const std::exception& e) { ESP_LOGE(kTag, "%s", e.what()); if (state_ != AlarmState::IDLE) StopLocked("alarm worker exception"); }
    }
}

void AlarmManager::ArmLocked() {
    if (!time_ready_.load() || alarms_.empty() || state_ != AlarmState::IDLE) {
        esp_timer_stop(timer_); armed_target_ = 0; return;
    }
    const auto next = std::min_element(alarms_.begin(), alarms_.end(), [](const Alarm& a, const Alarm& b) { return a.target_time < b.target_time; });
    const time_t now = time(nullptr);
    const int64_t offset = static_cast<int64_t>(now) - esp_timer_get_time() / kSecond;
    // [Co] 只有目标变化、校时明显跳变或定时器到期时才重新启动，避免轮询反复重置倒计时。
    if (armed_target_ == next->target_time && esp_timer_is_active(timer_) &&
        std::llabs(offset - armed_clock_offset_) <= 1) return;
    esp_timer_stop(timer_);
    armed_target_ = next->target_time; armed_clock_offset_ = offset;
    const int64_t seconds = static_cast<int64_t>(next->target_time - now);
    ESP_ERROR_CHECK(esp_timer_start_once(timer_, seconds <= 0 ? 1 : static_cast<uint64_t>(seconds) * kSecond));
}

void AlarmManager::TickLocked() {
    const int64_t monotonic = esp_timer_get_time();
    if (time_ready_.load() && legacy_hour_ >= 0 && legacy_hour_ <= 23 && legacy_minute_ >= 0 && legacy_minute_ <= 59) {
        const time_t now = time(nullptr);
        tm local{}; localtime_r(&now, &local);
        local.tm_hour = legacy_hour_; local.tm_min = legacy_minute_; local.tm_sec = 0; local.tm_isdst = -1;
        time_t target = mktime(&local);
        if (target <= now) { ++local.tm_mday; target = mktime(&local); }
        auto updated = alarms_;
        if (updated.empty()) {
            Alarm migrated{}; migrated.id = 1; migrated.target_time = target; migrated.type = AlarmType::NORMAL;
            updated.push_back(migrated); SaveLocked(updated); alarms_ = std::move(updated);
        }
        Settings legacy("alarm", true); legacy.SetBool("active", false);
        legacy_hour_ = -1; legacy_minute_ = -1;
        ESP_LOGI(kTag, "Migrated legacy alarm");
    }
    if (state_ == AlarmState::IDLE) {
        if (!time_ready_.load() || alarms_.empty()) return;
        auto it = std::min_element(alarms_.begin(), alarms_.end(), [](const Alarm& a, const Alarm& b) { return a.target_time < b.target_time; });
        const time_t now = time(nullptr);
        if (it->target_time > now) return;
        // [Co] 断电或服务断开后的补偿窗口为 10 分钟；每日闹钟仍顺延到下次。
        Alarm due = *it;
        auto updated = alarms_;
        const auto index = static_cast<size_t>(it - alarms_.begin());
        if (due.repeat_daily) updated[index].target_time = NextDay(due.target_time, now);
        else updated.erase(updated.begin() + index);
        SaveLocked(updated); alarms_ = std::move(updated);
        if (now - due.target_time > kMissedAlarmGraceSeconds) {
            ESP_LOGW(kTag, "Skipped stale id=%d (late %ld seconds)", due.id,
                static_cast<long>(now - due.target_time));
            return;
        }
        active_ = due; ++generation_; started_us_ = monotonic;
        state_ = AlarmState::RINGING_BUZZER;
        if (due.type == AlarmType::NORMAL) {
            normal_buzzer_.Start(monotonic, AlarmPolicy::DurationUs(true));
            const int beep_ms = normal_buzzer_.Tick(monotonic);
            buzzer_->BeepFor(beep_ms);
            ESP_LOGI(kTag, "Normal alarm beep id=%d elapsed_ms=0 duration_ms=%d", active_.id, beep_ms);
        } else {
            buzzer_->BeepFor(5000);
        }
        next_speech_us_ = monotonic + 5 * kSecond;
        next_listen_retry_us_ = monotonic;
        waiting_tts_ = false; stream_stopped_ = false;
        Application::GetInstance().StartAlarmListening();
        ESP_LOGI(kTag, "Triggered id=%d state=RINGING_BUZZER", active_.id);
        return;
    }
    // Monotonic deadlines: normal alarms end after ten seconds; speech alarms after sixty.
    if (monotonic - started_us_ >= AlarmPolicy::DurationUs(active_.type == AlarmType::NORMAL)) {
        StopLocked(active_.type == AlarmType::NORMAL ? "normal alarm 10s timeout" : "speech alarm 60s timeout");
        return;
    }
    // [Co] WebSocket 可能因空闲超时关闭；只要闹钟仍有效，就在空闲态重新打开监听。
    if (monotonic >= next_listen_retry_us_ &&
        Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
        Application::GetInstance().StartAlarmListening();
        next_listen_retry_us_ = monotonic + kListenRetryIntervalUs;
        ESP_LOGI(kTag, "Requesting listening channel retry during active alarm");
    }
    if (active_.type == AlarmType::NORMAL) {
        const int beep_ms = normal_buzzer_.Tick(monotonic);
        if (beep_ms == 0) buzzer_->Stop();
        else if (beep_ms > 0) {
            buzzer_->BeepFor(beep_ms);
            ESP_LOGI(kTag, "Normal alarm beep id=%d elapsed_ms=%ld duration_ms=%d",
                active_.id, static_cast<long>((monotonic - started_us_) / 1000), beep_ms);
        }
        return;
    }
    if (monotonic < next_speech_us_) return;
    state_ = AlarmState::SPEAKING;
    if (waiting_tts_) {
        if (stream_stopped_ && !LocalTts::GetInstance().IsBusy() && Application::GetInstance().GetAudioService().IsIdle()) {
            waiting_tts_ = false; next_speech_us_ = monotonic + 3 * kSecond;
            Application::GetInstance().StartAlarmListening();
        } else if (monotonic - tts_requested_us_ >= 20 * kSecond) {
            // [Co] 无完成事件时不叠加新 TTS 请求，安全终止并记录服务端兼容问题。
            ESP_LOGW(kTag, "TTS completion timeout; stopping alarm"); StopLocked("TTS completion timeout");
        }
        return;
    }
    std::string text = active_.type == AlarmType::WAKEUP ? "该起床了，该起床了" :
                       active_.type == AlarmType::MEDICINE ? "该吃药了，该吃药了" : active_.custom_text;
    waiting_tts_ = true; stream_stopped_ = false; tts_requested_us_ = monotonic;
    const uint32_t token = generation_;
    Application::GetInstance().Schedule([this, token, text] {
        if (!IsCurrent(token)) return;
        if (!Application::GetInstance().Speak(text, token)) {
            ESP_LOGW(kTag, "Local speech unavailable; retrying in 3 seconds");
            std::lock_guard<std::mutex> lock(mutex_);
            if (generation_ == token) {
                waiting_tts_ = false;
                next_speech_us_ = esp_timer_get_time() + 3 * kSecond;
            }
        }
    });
}

void AlarmManager::SaveLocked(const std::vector<Alarm>& alarms) {
    const std::string json = Encode(alarms);
    nvs_handle_t handle;
    esp_err_t err = nvs_open("alarms_v1", NVS_READWRITE, &handle);
    if (err != ESP_OK) throw std::runtime_error("Cannot open alarm NVS");
    err = nvs_set_str(handle, "data", json.c_str());
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) throw std::runtime_error("Alarm NVS commit failed");
}

void AlarmManager::LoadLocked() {
    nvs_handle_t handle;
    esp_err_t err = nvs_open("alarms_v1", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return;
    if (err != ESP_OK) throw std::runtime_error("Cannot read alarm NVS");
    size_t length = 0; err = nvs_get_str(handle, "data", nullptr, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) { nvs_close(handle); return; }
    if (err != ESP_OK || length > 16384 || length == 0) { nvs_close(handle); throw std::runtime_error("Invalid alarm NVS size"); }
    std::string buffer(length, '\0'); err = nvs_get_str(handle, "data", buffer.data(), &length); nvs_close(handle);
    if (err != ESP_OK) throw std::runtime_error("Cannot load alarm NVS");
    cJSON* root = cJSON_Parse(buffer.c_str());
    cJSON* version = cJSON_GetObjectItem(root, "version");
    cJSON* list = cJSON_GetObjectItem(root, "alarms");
    if (!cJSON_IsNumber(version) || version->valueint != 1 || !cJSON_IsArray(list) || cJSON_GetArraySize(list) > kMaxAlarms) {
        cJSON_Delete(root); throw std::runtime_error("Invalid alarm NVS schema");
    }
    cJSON* item;
    cJSON_ArrayForEach(item, list) {
        auto id = cJSON_GetObjectItem(item, "id"); auto target = cJSON_GetObjectItem(item, "target_time");
        auto type = cJSON_GetObjectItem(item, "type"); auto text = cJSON_GetObjectItem(item, "custom_text");
        auto relative = cJSON_GetObjectItem(item, "is_relative"); auto daily = cJSON_GetObjectItem(item, "repeat_daily");
        if (!cJSON_IsNumber(id) || id->valueint < 1 || id->valueint >= INT_MAX ||
            !cJSON_IsNumber(target) || target->valuedouble < 1700000000 || target->valuedouble > 4102444800.0 ||
            !cJSON_IsNumber(type) || type->valueint < 0 || type->valueint > 3 ||
            !cJSON_IsString(text) || strlen(text->valuestring) >= 32 || !cJSON_IsBool(relative) || !cJSON_IsBool(daily)) {
            ESP_LOGW(kTag, "Ignoring invalid saved alarm"); continue;
        }
        Alarm a{}; a.id = id->valueint; a.target_time = static_cast<time_t>(target->valuedouble);
        a.type = static_cast<AlarmType>(type->valueint); a.is_relative = cJSON_IsTrue(relative); a.repeat_daily = cJSON_IsTrue(daily);
        strcpy(a.custom_text, text->valuestring); alarms_.push_back(a);
    }
    cJSON_Delete(root);
}

void AlarmManager::RegisterMcpTools() {
    auto& server = McpServer::GetInstance();
    server.AddTool("self.alarm.set", "Set an alarm. Absolute time uses hour/minute/second in China time; second defaults to 0 when omitted. Relative time uses duration_minutes plus duration_seconds. Types: normal, wakeup, medicine, custom.",
        PropertyList({Property("hour", kPropertyTypeInteger, 0, 0, 23), Property("minute", kPropertyTypeInteger, 0, 0, 59),
            Property("second", kPropertyTypeInteger, 0, 0, 59),
            Property("type", kPropertyTypeString, std::string("normal")), Property("custom_text", kPropertyTypeString, std::string("")),
            Property("is_relative", kPropertyTypeBoolean, false), Property("duration_minutes", kPropertyTypeInteger, 0, 0, 525600),
            Property("duration_seconds", kPropertyTypeInteger, 0, 0, 59),
            Property("repeat_daily", kPropertyTypeBoolean, false)}),
        [this](const PropertyList& p) -> ReturnValue {
            const std::string name = p["type"].value<std::string>();
            AlarmType type;
            if (name == "normal") type = AlarmType::NORMAL;
            else if (name == "wakeup") type = AlarmType::WAKEUP;
            else if (name == "medicine") type = AlarmType::MEDICINE;
            else if (name == "custom") type = AlarmType::CUSTOM;
            else throw std::invalid_argument("Unknown alarm type");
            int id = SetAlarm(p["hour"].value<int>(), p["minute"].value<int>(), p["second"].value<int>(),
                type, p["custom_text"].value<std::string>(), p["is_relative"].value<bool>(),
                p["duration_minutes"].value<int>(), p["duration_seconds"].value<int>(),
                p["repeat_daily"].value<bool>());
            return std::string("{\"id\":") + std::to_string(id) + "}";
        });
    server.AddTool("self.alarm.stop", "Immediately stop the current ringing alarm and all repeated reminder speech when the user acknowledges or asks it to stop, e.g. 停下, 停下来, 我知道了, 不用说了, 不用提醒了, 收到, 停止, 别吵了, 关闭闹钟 or 停一下. Applies to normal, wakeup, medicine and custom reminders. Do not delete future alarms.", PropertyList(),
        [this](const PropertyList&) -> ReturnValue { StopAlarm(); return true; });
    server.AddTool("self.alarm.query", "List alarms and current ringing state, local_time uses China time.", PropertyList(),
        [this](const PropertyList&) -> ReturnValue { return Query(); });
    server.AddTool("self.alarm.delete", "Delete alarms matching local hour/minute, including daily alarms.",
        PropertyList({Property("hour", kPropertyTypeInteger, 0, 23), Property("minute", kPropertyTypeInteger, 0, 59)}),
        [this](const PropertyList& p) -> ReturnValue { return DeleteAlarm(p["hour"].value<int>(), p["minute"].value<int>()); });
}
