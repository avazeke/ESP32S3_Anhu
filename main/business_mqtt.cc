#include "business_mqtt.h"

#include "alarm_manager.h"
#include "board.h"
#include <sdkconfig.h>
#include <esp_crt_bundle.h>
#include <esp_random.h>
#include <esp_timer.h>

#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <ctime>
#include <cmath>
#include <memory>
#include <new>
#include <stdexcept>

namespace {
constexpr char kTag[] = "BusinessMqtt";
#ifdef CONFIG_BUSINESS_MQTT_ENABLED

std::string JsonString(cJSON* root) {
    char* raw = cJSON_PrintUnformatted(root);
    if (!raw) throw std::runtime_error("JSON allocation failed");
    std::string result(raw);
    cJSON_free(raw);
    return result;
}

const char* RequiredString(cJSON* root, const char* name) {
    cJSON* item = cJSON_GetObjectItem(root, name);
    if (!cJSON_IsString(item) || !item->valuestring[0]) {
        throw std::invalid_argument(std::string("Missing ") + name);
    }
    return item->valuestring;
}
int Integer(cJSON* root, const char* name, int low, int high, int fallback = -1) {
    auto* item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!item && fallback >= 0) return fallback;
    if (!cJSON_IsNumber(item) || !std::isfinite(item->valuedouble) ||
        item->valuedouble < low || item->valuedouble > high || std::floor(item->valuedouble) != item->valuedouble)
        throw std::invalid_argument(std::string("Invalid integer: ") + name);
    return item->valueint;
}
#endif
} // namespace

BusinessMqtt& BusinessMqtt::GetInstance() {
    static auto* instance = new BusinessMqtt;
    return *instance;
}

void BusinessMqtt::Start() {
#ifdef CONFIG_BUSINESS_MQTT_ENABLED
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) return;
    if (std::string(CONFIG_BUSINESS_MQTT_USERNAME).empty() || std::string(CONFIG_BUSINESS_MQTT_PASSWORD).empty()) {
        ESP_LOGW(kTag, "Configure EMQX credentials in Anhu Business MQTT first");
        started_.store(false);
        return;
    }
    commands_ = xQueueCreate(8, sizeof(std::string*));
    if (!commands_) { started_.store(false); return; }
    if (xTaskCreate(ConnectTask, "business_mqtt", 7168, this, 2, nullptr) != pdPASS) {
        vQueueDelete(commands_); commands_ = nullptr;
        started_.store(false);
        ESP_LOGE(kTag, "Cannot create connection task");
    }
#endif
}

void BusinessMqtt::ConnectTask(void* arg) {
    static_cast<BusinessMqtt*>(arg)->ConnectLoop();
    vTaskDelete(nullptr);
}

void BusinessMqtt::ConnectLoop() {
#ifdef CONFIG_BUSINESS_MQTT_ENABLED
    if (std::string(CONFIG_BUSINESS_MQTT_HOST).empty() ||
        std::string(CONFIG_BUSINESS_MQTT_DEVICE_ID).empty() ||
        std::string(CONFIG_BUSINESS_MQTT_DEVICE_ID).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.:-") != std::string::npos) {
        ESP_LOGE(kTag, "Host/device ID is empty; configure Anhu Business MQTT in menuconfig");
        vQueueDelete(commands_); commands_ = nullptr;
        started_.store(false);
        return;
    }

    esp_mqtt_client_config_t cfg{};
    cfg.broker.address.hostname = CONFIG_BUSINESS_MQTT_HOST;
    cfg.broker.address.port = CONFIG_BUSINESS_MQTT_PORT;
    cfg.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
    cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    const std::string client_id = std::string("anhu-device-") + CONFIG_BUSINESS_MQTT_DEVICE_ID;
    cfg.credentials.client_id = client_id.c_str();
    cfg.credentials.username = CONFIG_BUSINESS_MQTT_USERNAME;
    cfg.credentials.authentication.password = CONFIG_BUSINESS_MQTT_PASSWORD;
    cfg.session.keepalive = 60;
    const std::string presence = Topic("state/presence");
    cfg.session.last_will.topic = presence.c_str();
    cfg.session.last_will.msg = "{\"status\":\"offline\"}";
    cfg.session.last_will.qos = 1;
    cfg.session.last_will.retain = 1;
    cfg.network.reconnect_timeout_ms = 5000;
    cfg.buffer.size = 2048;
    auto client = esp_mqtt_client_init(&cfg);
    if (!client) {
        vQueueDelete(commands_); commands_ = nullptr;
        started_.store(false); return;
    }
    client_.store(client);
    esp_mqtt_client_register_event(client, MQTT_EVENT_ANY,
        [](void* arg, esp_event_base_t, int32_t id, void* event) {
            static_cast<BusinessMqtt*>(arg)->OnEvent(id, static_cast<esp_mqtt_event_handle_t>(event));
        }, this);
    if (esp_mqtt_client_start(client) != ESP_OK) {
        client_.store(nullptr); esp_mqtt_client_destroy(client);
        vQueueDelete(commands_); commands_ = nullptr;
        started_.store(false); return;
    }
    int64_t snapshot = 0, heartbeat = 0;
    for (;;) {
        std::string* raw = nullptr;
        if (xQueueReceive(commands_, &raw, pdMS_TO_TICKS(250)) == pdTRUE) {
            std::unique_ptr<std::string> command(raw);
            HandleCommand(*command);
        }
        bool fresh = new_connection_.exchange(false);
        int64_t now = esp_timer_get_time();
        if (connected_.load() && (fresh || now - heartbeat >= 30000000)) {
            const auto body = std::string("{\"status\":\"online\",\"timestamp\":") +
                std::to_string(static_cast<long>(time(nullptr))) + "}";
            esp_mqtt_client_enqueue(client, presence.c_str(), body.c_str(), 0, 1, 1, true);
            heartbeat = now;
        }
        if (connected_.load() && (fresh || now - snapshot >= 1000000)) {
            if (fresh) last_alarm_state_.clear();
            PublishAlarmState(); snapshot = now;
        }
    }
#endif
}

std::string BusinessMqtt::Topic(const char* suffix) const {
#ifdef CONFIG_BUSINESS_MQTT_ENABLED
    return std::string("anhu/v1/devices/") + CONFIG_BUSINESS_MQTT_DEVICE_ID + "/" + suffix;
#else
    return {};
#endif
}

bool BusinessMqtt::Publish(const std::string& topic, const std::string& payload, int qos) {
    auto client = client_.load();
    // Enqueue copies to the MQTT outbox without blocking IMU sampling on socket writes.
    return client && esp_mqtt_client_enqueue(client, topic.c_str(), payload.c_str(), payload.size(), qos, 0, true) >= 0;
}

std::string BusinessMqtt::PublishFallEvent(const char* event, float peak_g, float peak_dps, float angle_deg,
                                          const std::string& event_id) {
#ifdef CONFIG_BUSINESS_MQTT_ENABLED
    const std::string id = event_id.empty()
        ? std::string(CONFIG_BUSINESS_MQTT_DEVICE_ID) + "-" + std::to_string(esp_random()) + "-" + std::to_string(esp_timer_get_time())
        : event_id;
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "event_id", id.c_str());
    cJSON_AddStringToObject(root, "device_id", CONFIG_BUSINESS_MQTT_DEVICE_ID);
    cJSON_AddStringToObject(root, "event", event);
    cJSON_AddNumberToObject(root, "timestamp", static_cast<double>(time(nullptr)));
    cJSON_AddNumberToObject(root, "peak_g", peak_g);
    cJSON_AddNumberToObject(root, "peak_dps", peak_dps);
    cJSON_AddNumberToObject(root, "angle_deg", angle_deg);
    try {
        if (!Publish(Topic("events/fall"), JsonString(root)))
            ESP_LOGW(kTag, "Fall event not sent (business MQTT offline)");
    } catch (const std::exception& e) { ESP_LOGE(kTag, "%s", e.what()); }
    cJSON_Delete(root);
    return id;
#else
    (void)event; (void)peak_g; (void)peak_dps; (void)angle_deg; (void)event_id;
    return {};
#endif
}

void BusinessMqtt::PublishAlarmState() {
#ifdef CONFIG_BUSINESS_MQTT_ENABLED
    try {
        auto state = AlarmManager::GetInstance().Query();
        if (state != last_alarm_state_ && Publish(Topic("state/alarms"), state)) last_alarm_state_ = state;
    } catch (const std::exception& e) {
        ESP_LOGE(kTag, "Cannot publish alarm state: %s", e.what());
    }
#endif
}

void BusinessMqtt::OnEvent(int32_t id, esp_mqtt_event_handle_t event) {
#ifdef CONFIG_BUSINESS_MQTT_ENABLED
    if (id == MQTT_EVENT_CONNECTED) {
        connected_.store(true);
        esp_mqtt_client_subscribe(client_.load(), Topic("commands").c_str(), 1);
        new_connection_.store(true);
        ESP_LOGI(kTag, "Connected and subscribed: %s", Topic("commands").c_str());
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        connected_.store(false); incoming_.clear(); expected_size_ = 0;
    } else if (id == MQTT_EVENT_ERROR) {
        ESP_LOGW(kTag, "Connection error: check EMQX credentials, TLS and network");
    } else if (id == MQTT_EVENT_DATA) {
        if (event->current_data_offset == 0) {
            incoming_.clear(); expected_size_ = 0;
            if (event->retain || event->total_data_len < 1 || event->total_data_len > 2048 ||
                std::string(event->topic, event->topic_len) != Topic("commands")) return;
            expected_size_ = event->total_data_len;
        }
        if (!expected_size_ || event->current_data_offset != static_cast<int>(incoming_.size()) ||
            event->data_len > expected_size_ - static_cast<int>(incoming_.size())) {
            incoming_.clear(); expected_size_ = 0; return;
        }
        incoming_.append(event->data, event->data_len);
        if (static_cast<int>(incoming_.size()) == expected_size_) {
            auto* command = new (std::nothrow) std::string(std::move(incoming_));
            expected_size_ = 0;
            if (command && xQueueSend(commands_, &command, 0) != pdTRUE) {
                delete command;
                ESP_LOGW(kTag, "Command queue full");
            }
        }
    }
#else
    (void)id; (void)event;
#endif
}

void BusinessMqtt::HandleCommand(const std::string& payload) {
#ifdef CONFIG_BUSINESS_MQTT_ENABLED
    cJSON* root = cJSON_ParseWithLength(payload.data(), payload.size());
    std::string request_id;
    try {
        if (!root) throw std::invalid_argument("Invalid JSON");
        request_id = RequiredString(root, "request_id");
        if (request_id.empty() || request_id.size() > 96 ||
            request_id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos) {
            request_id.clear(); throw std::invalid_argument("Invalid request_id");
        }
        for (const auto& reply : replies_) {
            if (reply.id == request_id) {
                Publish(Topic(("replies/" + request_id).c_str()), reply.payload);
                cJSON_Delete(root); return;
            }
        }
        auto* expiry = cJSON_GetObjectItemCaseSensitive(root, "expires_at");
        if (expiry && (!cJSON_IsNumber(expiry) || !std::isfinite(expiry->valuedouble) ||
            time(nullptr) < 1700000000 || expiry->valuedouble < static_cast<double>(time(nullptr))))
            throw std::invalid_argument("Command expired or clock not synchronized");
        const std::string action = RequiredString(root, "action");

        if (action == "acknowledge_fall") {
            const std::string event_id = RequiredString(root, "event_id");
            if (event_id.size() > 128) throw std::invalid_argument("Invalid event_id");
            // This command always needs an integral Unix-seconds deadline.
            if (!cJSON_IsNumber(expiry) || !std::isfinite(expiry->valuedouble) ||
                std::floor(expiry->valuedouble) != expiry->valuedouble ||
                expiry->valuedouble < 1 || expiry->valuedouble > 9007199254740991.0)
                throw std::invalid_argument("expires_at must be an integer Unix timestamp in seconds");
            Board::GetInstance().AcknowledgeFall(event_id, static_cast<int64_t>(expiry->valuedouble));
            PublishReply(request_id, true, "fall alert acknowledged; reminder stopped");
        } else if (action == "set_alarm") {
            cJSON* hour = cJSON_GetObjectItem(root, "hour");
            cJSON* minute = cJSON_GetObjectItem(root, "minute");
            cJSON* content = cJSON_GetObjectItem(root, "content");
            cJSON* daily = cJSON_GetObjectItem(root, "repeat_daily");
            if (!cJSON_IsNumber(hour) || !cJSON_IsNumber(minute))
                throw std::invalid_argument("hour/minute must be numbers");
            std::string text = cJSON_IsString(content) ? content->valuestring : "APP提醒";
            if (daily && !cJSON_IsBool(daily)) throw std::invalid_argument("repeat_daily must be boolean");
            int id = AlarmManager::GetInstance().SetAlarm(Integer(root, "hour", 0, 23), Integer(root, "minute", 0, 59),
                Integer(root, "second", 0, 59, 0), AlarmType::CUSTOM, text,
                false, 0, 0, cJSON_IsTrue(daily));
            PublishReply(request_id, true, "alarm saved", std::string("{\"alarm_id\":") + std::to_string(id) + "}");
            PublishAlarmState();
        } else if (action == "delete_alarm") {
            cJSON* id = cJSON_GetObjectItem(root, "alarm_id");
            if (!cJSON_IsNumber(id)) throw std::invalid_argument("alarm_id must be a number");
            int deleted = AlarmManager::GetInstance().DeleteAlarmById(Integer(root, "alarm_id", 1, 2147483646));
            PublishReply(request_id, deleted > 0, deleted > 0 ? "alarm deleted" : "alarm not found");
            PublishAlarmState();
        } else if (action == "query_alarms") {
            PublishReply(request_id, true, "ok", AlarmManager::GetInstance().Query());
            PublishAlarmState();
        } else if (action == "stop_alarm") {
            AlarmManager::GetInstance().StopAlarm();
            PublishReply(request_id, true, "alarm stopped");
            PublishAlarmState();
        } else {
            throw std::invalid_argument("Unknown action");
        }
    } catch (const std::exception& e) {
        if (!request_id.empty()) PublishReply(request_id, false, e.what());
    }
    cJSON_Delete(root);
#else
    (void)payload;
#endif
}

void BusinessMqtt::PublishReply(const std::string& request_id, bool ok, const std::string& message,
                                const std::string& data_json) {
#ifdef CONFIG_BUSINESS_MQTT_ENABLED
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "request_id", request_id.c_str());
    cJSON_AddStringToObject(root, "device_id", CONFIG_BUSINESS_MQTT_DEVICE_ID);
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddStringToObject(root, "message", message.c_str());
    cJSON_AddNumberToObject(root, "timestamp", static_cast<double>(time(nullptr)));
    if (!data_json.empty()) {
        cJSON* data = cJSON_Parse(data_json.c_str());
        if (data) cJSON_AddItemToObject(root, "data", data);
    }
    try {
        auto body = JsonString(root);
        replies_.push_back({request_id, body});
        if (replies_.size() > 64) replies_.pop_front();
        Publish(Topic((std::string("replies/") + request_id).c_str()), body);
    }
    catch (const std::exception& e) { ESP_LOGE(kTag, "%s", e.what()); }
    cJSON_Delete(root);
#else
    (void)request_id;
    (void)ok;
    (void)message;
    (void)data_json;
#endif
}
