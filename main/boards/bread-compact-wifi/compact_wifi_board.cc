#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "lamp_controller.h"
#include "led/single_led.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <algorithm>
#include <atomic>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
// 新增蜂鸣器
#include "my_buzzer.h"
#include "alarm_manager.h"
// 新增MPU6050
#include "my_mpu6050.h"
#include "fall_monitor.h"
#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiBoard"

class CompactWifiBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    FallMonitor fall_monitor_;
    Button boot_button_;
    Button touch_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    std::atomic<bool> volume_up_ready_{false};
    std::atomic<bool> volume_down_ready_{false};
    // ========== 新增：你的蜂鸣器对象 ==========
    MyBuzzer* my_buzzer_ = nullptr;
    // ========== 新增：MPU6050对象 ==========
    MyMpu6050* my_mpu6050_ = nullptr;
    
    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        // SSD1306 config
        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = 0x3C,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 0,
            },
            .scl_speed_hz = 400 * 1000,
        };

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c_v2(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install SSD1306 driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = -1;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

#ifdef SH1106
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh1106(panel_io_, &panel_config, &panel_));
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
#endif
        ESP_LOGI(TAG, "SSD1306 driver installed");

        // Reset the display
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        // Set the display to on
        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    void ApplyVolumeButton(const char* source, int delta, int absolute = -1) {
        // NVS writes and OLED updates belong on the main task, not the button poll timer.
        Application::GetInstance().Schedule([this, source, delta, absolute]() {
            auto codec = GetAudioCodec();
            const int volume = std::clamp(absolute >= 0 ? absolute : codec->output_volume() + delta, 0, 100);
            codec->SetOutputVolume(volume);
            ESP_LOGI(TAG, "%s: speaker volume=%d", source, volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });
    }

    void InitializeButtons() {
        const int up = gpio_get_level(VOLUME_UP_BUTTON_GPIO);
        const int down = gpio_get_level(VOLUME_DOWN_BUTTON_GPIO);
        volume_up_ready_.store(up == 1);
        volume_down_ready_.store(down == 1);
        ESP_LOGI(TAG, "Volume keys: UP GPIO%d=%d, DOWN GPIO%d=%d; active LOW, released HIGH",
            VOLUME_UP_BUTTON_GPIO, up, VOLUME_DOWN_BUTTON_GPIO, down);
        if (!up || !down)
            ESP_LOGW(TAG, "Volume key LOW at startup: release it/check wiring. Long press ignored until released");
        volume_up_button_.OnPressDown([]() {
            ESP_LOGI(TAG, "Volume UP GPIO%d pressed, level=%d", VOLUME_UP_BUTTON_GPIO, gpio_get_level(VOLUME_UP_BUTTON_GPIO));
        });
        volume_up_button_.OnPressUp([this]() {
            volume_up_ready_.store(true);
            ESP_LOGI(TAG, "Volume UP GPIO%d released, level=%d", VOLUME_UP_BUTTON_GPIO, gpio_get_level(VOLUME_UP_BUTTON_GPIO));
        });
        volume_down_button_.OnPressDown([]() {
            ESP_LOGI(TAG, "Volume DOWN GPIO%d pressed, level=%d", VOLUME_DOWN_BUTTON_GPIO, gpio_get_level(VOLUME_DOWN_BUTTON_GPIO));
        });
        volume_down_button_.OnPressUp([this]() {
            volume_down_ready_.store(true);
            ESP_LOGI(TAG, "Volume DOWN GPIO%d released, level=%d", VOLUME_DOWN_BUTTON_GPIO, gpio_get_level(VOLUME_DOWN_BUTTON_GPIO));
        });
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
        boot_button_.OnLongPress([this]() { fall_monitor_.Post(FallMonitor::Action::Help); });
        volume_down_button_.OnDoubleClick([this]() { fall_monitor_.Post(FallMonitor::Action::Cancel); });
#ifdef CONFIG_WAIST_FALL_CSV
        volume_up_button_.OnDoubleClick([this]() { fall_monitor_.Post(FallMonitor::Action::NextLabel); });
#endif
        touch_button_.OnPressDown([this]() {
            Application::GetInstance().StartListening();
        });
        touch_button_.OnPressUp([this]() {
            Application::GetInstance().StopListening();
        });

        volume_up_button_.OnClick([this]() {
            if (volume_up_ready_.load()) ApplyVolumeButton("Volume UP click", 10);
        });

        volume_up_button_.OnLongPress([this]() {
            if (volume_up_ready_.load()) ApplyVolumeButton("Volume UP long press", 0, 100);
        });

        volume_down_button_.OnClick([this]() {
            if (volume_down_ready_.load()) ApplyVolumeButton("Volume DOWN click", -10);
        });

        volume_down_button_.OnLongPress([this]() {
            if (volume_down_ready_.load()) ApplyVolumeButton("Volume DOWN long press", 0, 0);
        });
    }

    // 物联网初始化，逐步迁移到 MCP 协议
    void InitializeTools() {
        static LampController lamp(LAMP_GPIO);
        // ========== 新增：初始化你的蜂鸣器 ==========
        my_buzzer_ = new MyBuzzer(MY_BUZZER_GPIO);
        my_buzzer_->Init();
        // [Co] 驱动完成初始化后再启动闹钟任务并注册工具，回调无需向下转型。
        AlarmManager::GetInstance().Init(my_buzzer_);
        AlarmManager::GetInstance().RegisterMcpTools();
        // [t] 上电不再自动响，由闹钟功能控制蜂鸣器
        ESP_LOGI(TAG, "My Buzzer initialized on GPIO%d (controlled by alarm)", MY_BUZZER_GPIO);
        // ========== 新增：初始化MPU6050 ==========
        my_mpu6050_ = new MyMpu6050(MPU6050_SDA_PIN, MPU6050_SCL_PIN);
        bool ready = my_mpu6050_->Init();
        fall_monitor_.Start(ready ? my_mpu6050_ : nullptr, my_buzzer_, display_);
    }

public:
    CompactWifiBoard() :
        boot_button_(BOOT_BUTTON_GPIO),
        touch_button_(TOUCH_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO, false),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO, false) {
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeTools();
        InitializeButtons();
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
    void AcknowledgeFall(const std::string& event_id, int64_t expires_at) override {
        fall_monitor_.Acknowledge(event_id, expires_at);
    }
    // ========== 新增：暴露你的蜂鸣器接口 ==========
    MyBuzzer* GetMyBuzzer()
    {
        return my_buzzer_;
    }
    // ========== 新增：暴露MPU6050接口 ==========
    MyMpu6050* GetMyMpu6050()
    {
        return my_mpu6050_;
    }
};

DECLARE_BOARD(CompactWifiBoard);
// compact_wifi_board.cc 末尾添加

// ========== 🎯 全局函数：供 application.cc 调用（蜂鸣器） ==========
MyBuzzer* GetMyBuzzerFromBoard() {
    auto& board = Board::GetInstance();
    auto* compact_board = static_cast<CompactWifiBoard*>(&board);
    if (compact_board) {
        return compact_board->GetMyBuzzer();
    }
    return nullptr;
}

// ========== 🎯 全局函数：供 application.cc 调用（MPU6050） ==========
MyMpu6050* GetMyMpu6050FromBoard() {
    auto& board = Board::GetInstance();
    auto* compact_board = static_cast<CompactWifiBoard*>(&board);
    if (compact_board) {
        return compact_board->GetMyMpu6050();
    }
    return nullptr;
}
