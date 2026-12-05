"""Host regression tests for the real MQTT, fall-monitor and buzzer code.

Requires a native g++ and the cJSON sources bundled with ESP-IDF. Hardware/RTOS
interfaces are stubbed; no broker, serial device or firmware flashing is used.
Run: python scripts/fall_acknowledgement_test.py
"""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess


PLATFORM = r'''
#pragma once
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
inline std::atomic<time_t> test_now{1796436000};
inline std::atomic<int64_t> test_us{1000000};
inline time_t test_time(time_t* out) {
    time_t now = test_now.load();
    if (out) *out = now;
    return now;
}
#define time test_time
using TickType_t = uint32_t;
using TaskHandle_t = void*;
using esp_event_base_t = const char*;
constexpr int ESP_OK = 0;
constexpr int ESP_ERR_INVALID_ARG = -1;
#define ESP_ERROR_CHECK(call) assert((call) == ESP_OK)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define configTICK_RATE_HZ 1000
#define pdMS_TO_TICKS(ms) (ms)
struct TestQueue { size_t count, size; std::deque<std::vector<char>> items; };
using QueueHandle_t = TestQueue*;
inline QueueHandle_t xQueueCreate(size_t count, size_t size) { return new TestQueue{count, size, {}}; }
inline void vQueueDelete(QueueHandle_t q) { delete q; }
inline int xQueueSend(QueueHandle_t q, const void* item, unsigned) {
    if (q->items.size() == q->count) return pdFALSE;
    auto data = static_cast<const char*>(item);
    q->items.emplace_back(data, data + q->size);
    return pdTRUE;
}
inline int xQueueReceive(QueueHandle_t q, void* out, unsigned) {
    if (q->items.empty()) return pdFALSE;
    std::memcpy(out, q->items.front().data(), q->size);
    q->items.pop_front();
    return pdTRUE;
}
inline int xTaskCreate(void (*)(void*), const char*, unsigned, void*, unsigned, void*) { return pdPASS; }
inline void vTaskDelete(void*) {}
inline void vTaskDelay(unsigned) {}
inline TickType_t xTaskGetTickCount() { return 0; }
inline void vTaskDelayUntil(TickType_t*, TickType_t) {}
struct TestTimer {};
using esp_timer_handle_t = TestTimer*;
struct esp_timer_create_args_t { void (*callback)(void*) = nullptr; void* arg = nullptr; const char* name = nullptr; };
inline int esp_timer_create(const esp_timer_create_args_t*, esp_timer_handle_t* out) { *out = new TestTimer; return 0; }
inline int esp_timer_stop(esp_timer_handle_t) { return 0; }
inline int esp_timer_delete(esp_timer_handle_t timer) { delete timer; return 0; }
inline int esp_timer_start_once(esp_timer_handle_t, uint64_t) { return 0; }
inline int64_t esp_timer_get_time() { return test_us.fetch_add(20000); }
inline uint32_t esp_random() { static uint32_t n = 0; return ++n; }
inline int esp_crt_bundle_attach(void*) { return 0; }
'''

MQTT = r'''
#pragma once
#include "platform.h"
using esp_mqtt_client_handle_t = void*;
constexpr int MQTT_TRANSPORT_OVER_SSL = 1;
enum { MQTT_EVENT_ANY, MQTT_EVENT_CONNECTED, MQTT_EVENT_DISCONNECTED, MQTT_EVENT_ERROR, MQTT_EVENT_DATA };
struct esp_mqtt_event_t {
    int current_data_offset = 0, total_data_len = 0, data_len = 0, topic_len = 0;
    bool retain = false;
    const char* topic = nullptr;
    const char* data = nullptr;
};
using esp_mqtt_event_handle_t = esp_mqtt_event_t*;
struct esp_mqtt_client_config_t {
    struct {
        struct { const char* hostname; int port, transport; } address;
        struct { int (*crt_bundle_attach)(void*); } verification;
    } broker;
    struct {
        const char* client_id; const char* username;
        struct { const char* password; } authentication;
    } credentials;
    struct {
        int keepalive;
        struct { const char* topic; const char* msg; int qos, retain; } last_will;
    } session;
    struct { int reconnect_timeout_ms; } network;
    struct { int size; } buffer;
};
struct TestMessage { std::string topic, body; int qos, retain; };
inline std::vector<TestMessage> messages;
inline esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t*) { return reinterpret_cast<void*>(1); }
inline int esp_mqtt_client_start(esp_mqtt_client_handle_t) { return 0; }
inline int esp_mqtt_client_destroy(esp_mqtt_client_handle_t) { return 0; }
inline int esp_mqtt_client_register_event(esp_mqtt_client_handle_t, int,
    void (*)(void*, esp_event_base_t, int32_t, void*), void*) { return 0; }
inline int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t, const char*, int) { return 1; }
inline int esp_mqtt_client_enqueue(esp_mqtt_client_handle_t, const char* topic, const char* body,
    int len, int qos, int retain, bool) {
    messages.push_back({topic, std::string(body, len ? len : std::strlen(body)), qos, retain});
    return static_cast<int>(messages.size());
}
'''

GPIO = r'''
#pragma once
#include "platform.h"
using gpio_num_t = int;
constexpr int GPIO_MODE_OUTPUT = 1, GPIO_PULLUP_DISABLE = 0, GPIO_PULLDOWN_DISABLE = 0, GPIO_INTR_DISABLE = 0;
#define GPIO_IS_VALID_OUTPUT_GPIO(gpio) ((gpio) >= 0)
struct gpio_config_t { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en, intr_type; };
inline int test_gpio_level = 1;
inline int gpio_config(const gpio_config_t*) { return 0; }
inline int gpio_set_level(gpio_num_t, uint32_t level) { test_gpio_level = level; return 0; }
'''

TEST = r'''
#include "platform.h"
#include "cJSON.h"
#include "board.h"
#define private public
#include "business_mqtt.h"
#include "fall_monitor.h"
#include "alarm_manager.h"
#undef private

// The real ordinary-alarm implementation is independent; these methods satisfy
// its interface while MQTT dispatch, fall state, GPIO arbitration and JSON are real.
AlarmManager& AlarmManager::GetInstance() { static AlarmManager value; return value; }
int AlarmManager::SetAlarm(int, int, int, AlarmType, const std::string&, bool, int, int, bool) { return 1; }
int AlarmManager::DeleteAlarmById(int) { return 1; }
std::string AlarmManager::Query() { return "[]"; }
void AlarmManager::StopAlarm() {}

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
Json parse(const std::string& text) { Json j(cJSON_Parse(text.c_str()), cJSON_Delete); assert(j); return j; }
std::string field(const TestMessage& msg, const char* key) {
    auto j = parse(msg.body); auto* item = cJSON_GetObjectItem(j.get(), key);
    assert(cJSON_IsString(item)); return item->valuestring;
}
TestMessage reply(const std::string& request, bool ok) {
    const std::string topic = "anhu/v1/devices/xiaozhi-001/replies/" + request;
    for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
        if (it->topic != topic) continue;
        auto j = parse(it->body);
        assert(cJSON_IsTrue(cJSON_GetObjectItem(j.get(), "ok")) == ok);
        assert(field(*it, "request_id") == request);
        assert(field(*it, "device_id") == "xiaozhi-001");
        assert(it->qos == 1 && it->retain == 0);
        return *it;
    }
    assert(false && "missing reply"); return {};
}
size_t events(const char* name) {
    size_t n = 0;
    for (auto& m : messages) if (m.topic.find("/events/fall") != std::string::npos && field(m, "event") == name) ++n;
    return n;
}
std::string command(const std::string& request, const std::string& event, const std::string& expiry = "1796436010") {
    return "{\"request_id\":\"" + request + "\",\"action\":\"acknowledge_fall\",\"event_id\":\"" + event +
        "\",\"expires_at\":" + expiry + "}";
}

int main() {
    auto& mqtt = BusinessMqtt::GetInstance();
    mqtt.client_.store(reinterpret_cast<void*>(1));
    mqtt.commands_ = xQueueCreate(8, sizeof(std::string*));
    MyBuzzer buzzer(14); buzzer.Init();
    Display display;
    FallMonitor monitor;
    monitor.Start(nullptr, &buzzer, &display);
    Board::GetInstance().acknowledge = [&](const std::string& id, int64_t expiry) { monitor.Acknowledge(id, expiry); };
    auto alert = [&]() {
        std::lock_guard<std::mutex> lock(monitor.mutex_);
        monitor.Prompt(false, esp_timer_get_time());
        assert(buzzer.IsOn() && test_gpio_level == 0);
        auto id = monitor.active_event_id_;
        assert(!id.empty() && field(messages.back(), "event_id") == id);
        return id;
    };
    auto first = alert();
    assert(events("fall_acknowledged") == 0); // Receiving/displaying an alert never cancels it.

    mqtt.HandleCommand(command("wrong-id", "old-event"));
    reply("wrong-id", false); assert(buzzer.IsOn() && monitor.active_event_id_ == first);
    mqtt.HandleCommand(command("expired", first, "1796435999"));
    reply("expired", false); assert(buzzer.IsOn());
    mqtt.HandleCommand(command("at-deadline", first, "1796436000"));
    reply("at-deadline", false); assert(buzzer.IsOn());
    for (const std::string expiry : {"null", "\"1796436010\"", "1796436010.5", "1e100"}) {
        mqtt.HandleCommand(command("bad-" + std::to_string(messages.size()), first, expiry));
        assert(buzzer.IsOn() && events("fall_acknowledged") == 0);
        auto j = parse(messages.back().body); assert(cJSON_IsFalse(cJSON_GetObjectItem(j.get(), "ok")));
    }
    mqtt.HandleCommand("{\"request_id\":\"missing-expiry\",\"action\":\"acknowledge_fall\",\"event_id\":\"" + first + "\"}");
    reply("missing-expiry", false); assert(buzzer.IsOn());
    mqtt.HandleCommand("{\"request_id\":\"missing-event\",\"action\":\"acknowledge_fall\",\"expires_at\":1796436010}");
    reply("missing-event", false); assert(buzzer.IsOn());
    test_now = 100;
    mqtt.HandleCommand(command("unsynced", first)); reply("unsynced", false); assert(buzzer.IsOn());
    test_now = 1796436000;

    // Deadline is checked again after contending for the monitor lock.
    {
        std::unique_lock<std::mutex> lock(monitor.mutex_);
        std::atomic<bool> started{false}, rejected{false};
        std::thread worker([&] {
            started = true;
            try { monitor.Acknowledge(first, 1796436001); }
            catch (const std::invalid_argument&) { rejected = true; }
        });
        while (!started) std::this_thread::yield();
        test_now = 1796436001;
        lock.unlock(); worker.join(); assert(rejected && buzzer.IsOn());
        test_now = 1796436000;
    }

    // Retained or wrong-topic MQTT messages never reach command execution.
    auto payload = command("valid", first);
    const std::string topic = "anhu/v1/devices/xiaozhi-001/commands";
    esp_mqtt_event_t e;
    e.topic = topic.c_str(); e.topic_len = topic.size();
    e.data = payload.data(); e.data_len = e.total_data_len = payload.size(); e.retain = true;
    mqtt.OnEvent(MQTT_EVENT_DATA, &e); assert(mqtt.commands_->items.empty() && buzzer.IsOn());
    const std::string other = "other/commands";
    e.retain = false; e.topic = other.c_str(); e.topic_len = other.size();
    mqtt.OnEvent(MQTT_EVENT_DATA, &e); assert(mqtt.commands_->items.empty() && buzzer.IsOn());
    e.topic = topic.c_str(); e.topic_len = topic.size();
    e.data_len = 12;
    mqtt.OnEvent(MQTT_EVENT_DATA, &e); assert(mqtt.commands_->items.empty());
    e.current_data_offset = 12; e.data = payload.data() + 12; e.data_len = payload.size() - 12;
    mqtt.OnEvent(MQTT_EVENT_DATA, &e);
    std::string* raw = nullptr;
    assert(xQueueReceive(mqtt.commands_, &raw, 0) == pdTRUE);
    mqtt.HandleCommand(*raw); delete raw;
    auto success = reply("valid", true);
    assert(field(success, "message") == "fall alert acknowledged; reminder stopped");
    assert(!buzzer.IsOn() && test_gpio_level == 1 && !monitor.tone_ && monitor.alert_start_ < 0);
    assert(monitor.detector_.state() == FallState::Reset && monitor.active_event_id_.empty());
    assert(events("fall_acknowledged") == 1);
    for (auto& m : messages) if (m.topic == "anhu/v1/devices/xiaozhi-001/events/fall" && field(m, "event") == "fall_acknowledged")
        assert(field(m, "event_id") == first);

    // A duplicate request replays the receipt, even after its deadline, without
    // stopping a later alert. A different APP may also confirm the resolved event.
    auto second = alert(); assert(first != second);
    test_now = 1796436011;
    mqtt.HandleCommand(payload); reply("valid", true);
    assert(buzzer.IsOn() && monitor.active_event_id_ == second && events("fall_acknowledged") == 1);
    test_now = 1796436000;
    mqtt.HandleCommand(command("second-app", first)); reply("second-app", true);
    assert(buzzer.IsOn() && monitor.active_event_id_ == second);
    mqtt.HandleCommand(command("unknown-old", "not-the-current-event")); reply("unknown-old", false);
    assert(buzzer.IsOn());

    buzzer.StartContinuousBeep();
    mqtt.HandleCommand(command("ordinary-alarm", second)); reply("ordinary-alarm", true);
    assert(!buzzer.fall_on_ && buzzer.IsOn()); // Preserve an independent ordinary alarm.
    buzzer.Stop(); assert(!buzzer.IsOn());

    auto third = alert();
    monitor.Handle(FallMonitor::Action::Cancel, esp_timer_get_time());
    assert(!buzzer.IsOn() && field(messages.back(), "event") == "fall_cancelled");
    assert(field(messages.back(), "event_id") == third);
    mqtt.HandleCommand(command("after-button", third)); reply("after-button", false);
    assert(!buzzer.IsOn());
    puts("PASS: event correlation, expiry/malformed/unsynced rejection, lock contention, retained/wrong-topic filtering, fragmented commands, receipt, reset, duplicate/multi-APP safety, ordinary-alarm arbitration and local cancellation");
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=shutil.which("g++"))
    parser.add_argument("--idf-path", default=os.environ.get("IDF_PATH"))
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    if not args.cxx:
        parser.error("Native g++ is required; use --cxx to specify its path")
    if not args.idf_path:
        args.idf_path = json.loads((root / "build-emqx/project_description.json").read_text())["idf_path"]
    cjson = Path(args.idf_path) / "components/json/cJSON"
    work = root / "build-emqx/acknowledgement-tests"
    work.mkdir(parents=True, exist_ok=True)
    stubs = {
        "platform.h": PLATFORM,
        "mqtt_client.h": MQTT,
        "driver/gpio.h": GPIO,
        "board.h": '#pragma once\n#include "platform.h"\nclass Board { public: std::function<void(const std::string&, int64_t)> acknowledge; static Board& GetInstance() { static Board b; return b; } void AcknowledgeFall(const std::string& id, int64_t expiry) { acknowledge(id, expiry); } };\n',
        "display.h": '#pragma once\n#include "platform.h"\nclass Display { public: void ShowNotification(const char*, int = 3000) {} };\n',
        "my_mpu6050.h": '#pragma once\n#include "platform.h"\nstruct Mpu6050Data { int16_t raw[6]{}; float accel_x{}, accel_y{}, accel_z{}, gyro_x{}, gyro_y{}, gyro_z{}; };\nclass MyMpu6050 { public: bool ReadGyroConfig(uint8_t&) { return true; } bool ReadAccelConfig(uint8_t&) { return true; } bool ReadData(Mpu6050Data&) { return false; } };\n',
        "sdkconfig.h": '#pragma once\n#ifndef TEST_MQTT_DISABLED\n#define CONFIG_BUSINESS_MQTT_ENABLED 1\n#endif\n#define CONFIG_BUSINESS_MQTT_HOST "test.invalid"\n#define CONFIG_BUSINESS_MQTT_PORT 8883\n#define CONFIG_BUSINESS_MQTT_USERNAME "test"\n#define CONFIG_BUSINESS_MQTT_PASSWORD "test"\n#define CONFIG_BUSINESS_MQTT_DEVICE_ID "xiaozhi-001"\n',
        "test.cc": TEST,
    }
    for name in ["freertos/FreeRTOS.h", "freertos/task.h", "freertos/queue.h", "esp_timer.h", "esp_random.h", "esp_crt_bundle.h", "esp_log.h"]:
        stubs[name] = '#pragma once\n#include "platform.h"\n'
    for name, content in stubs.items():
        file = work / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(content, encoding="utf-8")
    include = [work, root / "main", root / "main/boards/bread-compact-wifi", root / "main/my_buzzer", cjson]
    executable = work / "fall_acknowledgement_test.exe"
    command = [str(args.cxx), "-std=c++17", "-pthread", "-finput-charset=UTF-8", "-fexec-charset=UTF-8",
               "-include", str(work / "platform.h")]
    command += ["-I" + str(p) for p in include]
    # Compile original production sources, not copies or reimplementations.
    command += [str(root / name) for name in ["main/business_mqtt.cc", "main/boards/bread-compact-wifi/fall_monitor.cc",
                "main/boards/bread-compact-wifi/fall_detector.cc", "main/my_buzzer/my_buzzer.cc"]]
    command += [str(cjson / "cJSON.c"), str(work / "test.cc"), "-o", str(executable)]
    subprocess.run(command, check=True)
    subprocess.run([str(executable)], check=True)
    # Also keep the optional-business-MQTT build valid.
    disabled = command[:command.index(str(root / "main/business_mqtt.cc"))]
    disabled += ["-DTEST_MQTT_DISABLED", "-c", str(root / "main/business_mqtt.cc"), "-o", str(work / "mqtt-disabled.o")]
    subprocess.run(disabled, check=True)
    print("PASS: business MQTT disabled compilation")


if __name__ == "__main__":
    main()
