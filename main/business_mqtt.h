#pragma once

#include <atomic>
#include <deque>
#include <string>
#include <mqtt_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

class BusinessMqtt {
public:
    static BusinessMqtt& GetInstance();

    // Safe to call repeatedly after network-connected events.
    void Start();
    bool IsConnected() const { return connected_.load(); }
    // Reuse the alert ID for acknowledgement/cancellation events.
    std::string PublishFallEvent(const char* event, float peak_g, float peak_dps, float angle_deg,
                                 const std::string& event_id = "");
    void PublishAlarmState();

private:
    BusinessMqtt() = default;
    static void ConnectTask(void* arg);
    void ConnectLoop();
    void OnEvent(int32_t id, esp_mqtt_event_handle_t event);
    void HandleCommand(const std::string& payload);
    void PublishReply(const std::string& request_id, bool ok, const std::string& message,
                      const std::string& data_json = "");
    bool Publish(const std::string& topic, const std::string& payload, int qos = 1);
    std::string Topic(const char* suffix) const;

    struct Reply { std::string id, payload; };
    std::deque<Reply> replies_;
    QueueHandle_t commands_ = nullptr;
    std::atomic<esp_mqtt_client_handle_t> client_{nullptr};
    std::atomic<bool> new_connection_{false};
    std::string incoming_;
    int expected_size_ = 0;
    std::string last_alarm_state_;
    std::atomic<bool> started_{false};
    std::atomic<bool> connected_{false};
};
