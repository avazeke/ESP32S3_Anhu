#include "my_mpu6050.h"
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "MyMpu6050"

#define MPU6050_ADDR         0x68
#define MPU6050_REG_SMPLRT_DIV  0x19
#define MPU6050_REG_CONFIG      0x1A
#define MPU6050_REG_GYRO_CONFIG 0x1B
#define MPU6050_REG_ACCEL_CONFIG 0x1C
#define MPU6050_REG_PWR_MGMT_1  0x6B
#define MPU6050_REG_PWR_MGMT_2  0x6C
#define MPU6050_REG_WHO_AM_I    0x75
#define MPU6050_REG_ACCEL_XOUT_H 0x3B
#define MPU6050_REG_GYRO_XOUT_H  0x43

#define ACCEL_SCALE_8G  4096.0f
#define GYRO_SCALE_1000  32.8f

MyMpu6050::MyMpu6050(gpio_num_t sda_pin, gpio_num_t scl_pin)
    : sda_pin_(sda_pin), scl_pin_(scl_pin), i2c_bus_(nullptr), i2c_dev_(nullptr) {
    last_data_ = {0};
}

MyMpu6050::~MyMpu6050() {
    if (i2c_dev_ != nullptr) {
        i2c_master_bus_rm_device(i2c_dev_);
        i2c_dev_ = nullptr;
    }
    if (i2c_bus_ != nullptr) {
        i2c_del_master_bus(i2c_bus_);
        i2c_bus_ = nullptr;
    }
}

bool MyMpu6050::SafeReadReg(uint8_t reg, uint8_t& value) {
    if (i2c_dev_ == nullptr) return false;
    uint8_t buf = 0;
    esp_err_t ret = i2c_master_transmit_receive(i2c_dev_, &reg, 1, &buf, 1, 100);
    if (ret != ESP_OK) return false;
    value = buf;
    return true;
}

bool MyMpu6050::Init() {
    if (initialized_) return true;

    i2c_master_bus_config_t bus_config = {
        .i2c_port = (i2c_port_t)1,
        .sda_io_num = sda_pin_,
        .scl_io_num = scl_pin_,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags = {
            .enable_internal_pullup = 1,
        },
    };
    esp_err_t ret = i2c_new_master_bus(&bus_config, &i2c_bus_);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus create failed: %s (SDA=%d, SCL=%d)", esp_err_to_name(ret), sda_pin_, scl_pin_);
        return false;
    }

    i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = MPU6050_ADDR,
        .scl_speed_hz = 400 * 1000,
        .scl_wait_us = 0,
        .flags = {
            .disable_ack_check = 0,
        },
    };
    ret = i2c_master_bus_add_device(i2c_bus_, &dev_config, &i2c_dev_);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C device add failed: %s", esp_err_to_name(ret));
        return false;
    }

    uint8_t who_am_i = 0;
    bool who_ok = false;
    for (int attempt = 1; attempt <= 3; attempt++) {
        vTaskDelay(pdMS_TO_TICKS(50 * attempt));
        if (SafeReadReg(MPU6050_REG_WHO_AM_I, who_am_i) && (who_am_i == 0x68 || who_am_i == 0x70)) {
            who_ok = true;
            break;
        }
    }
    if (!who_ok) {
        ESP_LOGE(TAG, "WHO_AM_I=0x%02X, expected 0x68(MPU6050) or 0x70(MPU6500)", who_am_i);
        return false;
    }

    bool config_ok = true;
    config_ok &= WriteReg(MPU6050_REG_PWR_MGMT_1, 0x80);
    vTaskDelay(pdMS_TO_TICKS(100));
    config_ok &= WriteReg(MPU6050_REG_PWR_MGMT_1, 0x01);
    // [Co] DLPF 开启时基频 1 kHz，除以 20 得 50 Hz。配置后读回核对。
    auto configure = [this](uint8_t reg, uint8_t value) {
        uint8_t actual = 0;
        return WriteReg(reg, value) && SafeReadReg(reg, actual) && actual == value;
    };
    config_ok &= configure(MPU6050_REG_CONFIG, 4);          // [Co] 陀螺仪带宽 20 Hz。
    config_ok &= configure(MPU6050_REG_GYRO_CONFIG, 0x10); // [Co] ±1000 °/s。
    config_ok &= configure(MPU6050_REG_ACCEL_CONFIG, 0x10);// [Co] ±8 g。
    if (who_am_i == 0x70) {
        config_ok &= configure(0x1D, 4);                   // [Co] MPU6500 加速度带宽 21.2 Hz。
    }
    config_ok &= configure(MPU6050_REG_SMPLRT_DIV, 19);
    config_ok &= configure(0x38, 1);                     // [Co] 使能 DATA_RDY 状态位。
    if (!config_ok) {
        ESP_LOGE(TAG, "Sensor register config failed");
        return false;
    }

    initialized_ = true;
    ESP_LOGI(TAG, "MPU6050 init OK (chip=MPU%s, SDA=%d, SCL=%d)", who_am_i == 0x70 ? "6500" : "6050", sda_pin_, scl_pin_);
    return true;
}

uint8_t MyMpu6050::WhoAmI() {
    return ReadReg(MPU6050_REG_WHO_AM_I);
}

bool MyMpu6050::ReadData(Mpu6050Data& data) {
    if (!initialized_) return false;

    // [Co] 从 INT_STATUS 连读到 GYRO_ZOUT_L。无新帧时跳过，避免重复取样。
    uint8_t raw[15];
    uint8_t reg = 0x3A;
    if (i2c_master_transmit_receive(i2c_dev_, &reg, 1, raw, sizeof(raw), 10) != ESP_OK ||
        !(raw[0] & 1)) {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        int offset = 1 + 2 * i + (i >= 3 ? 2 : 0);
        data.raw[i] = CombineBytes(raw[offset], raw[offset + 1]);
    }
    data.accel_x = data.raw[0] / ACCEL_SCALE_8G;
    data.accel_y = data.raw[1] / ACCEL_SCALE_8G;
    data.accel_z = data.raw[2] / ACCEL_SCALE_8G;
    data.gyro_x = data.raw[3] / GYRO_SCALE_1000;
    data.gyro_y = data.raw[4] / GYRO_SCALE_1000;
    data.gyro_z = data.raw[5] / GYRO_SCALE_1000;

    last_data_ = data;
    return true;
}

bool MyMpu6050::ReadAccel(float& ax, float& ay, float& az) {
    if (!initialized_) return false;

    uint8_t raw[6];
    if (!ReadRegs(MPU6050_REG_ACCEL_XOUT_H, raw, 6)) return false;

    ax = CombineBytes(raw[0], raw[1]) / ACCEL_SCALE_8G;
    ay = CombineBytes(raw[2], raw[3]) / ACCEL_SCALE_8G;
    az = CombineBytes(raw[4], raw[5]) / ACCEL_SCALE_8G;
    return true;
}

bool MyMpu6050::ReadGyro(float& gx, float& gy, float& gz) {
    if (!initialized_) return false;

    uint8_t raw[6];
    if (!ReadRegs(MPU6050_REG_GYRO_XOUT_H, raw, 6)) return false;

    gx = CombineBytes(raw[0], raw[1]) / GYRO_SCALE_1000;
    gy = CombineBytes(raw[2], raw[3]) / GYRO_SCALE_1000;
    gz = CombineBytes(raw[4], raw[5]) / GYRO_SCALE_1000;
    return true;
}

bool MyMpu6050::WriteReg(uint8_t reg, uint8_t value) {
    if (i2c_dev_ == nullptr) return false;
    uint8_t buffer[2] = {reg, value};
    esp_err_t ret = i2c_master_transmit(i2c_dev_, buffer, 2, 100);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WriteReg 0x%02X=0x%02X failed: %s", reg, value, esp_err_to_name(ret));
        return false;
    }
    return true;
}

uint8_t MyMpu6050::ReadReg(uint8_t reg) {
    if (i2c_dev_ == nullptr) return 0;
    uint8_t buffer[1] = {0};
    esp_err_t ret = i2c_master_transmit_receive(i2c_dev_, &reg, 1, buffer, 1, 100);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ReadReg 0x%02X failed: %s", reg, esp_err_to_name(ret));
        return 0;
    }
    return buffer[0];
}

bool MyMpu6050::ReadRegs(uint8_t reg, uint8_t* buffer, size_t length) {
    if (i2c_dev_ == nullptr || buffer == nullptr) return false;
    esp_err_t ret = i2c_master_transmit_receive(i2c_dev_, &reg, 1, buffer, length, 100);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ReadRegs 0x%02X len=%u failed: %s", reg, (unsigned)length, esp_err_to_name(ret));
        return false;
    }
    return true;
}

int16_t MyMpu6050::CombineBytes(uint8_t high, uint8_t low) {
    return static_cast<int16_t>((static_cast<uint16_t>(high) << 8) | low);
}