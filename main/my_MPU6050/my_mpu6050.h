#ifndef _MY_MPU6050_H_
#define _MY_MPU6050_H_

#include <driver/i2c_master.h>
#include <driver/gpio.h>
#include <cstdint>

typedef struct {
    int16_t raw[6];  // [Co] 芯片计数，顺序 AX AY AZ GX GY GZ。
    float accel_x;
    float accel_y;
    float accel_z;
    float gyro_x;
    float gyro_y;
    float gyro_z;
} Mpu6050Data;

class MyMpu6050 {
public:
    MyMpu6050(gpio_num_t sda_pin, gpio_num_t scl_pin);
    ~MyMpu6050();

    bool Init();
    bool IsInitialized() const { return initialized_; }
    uint8_t WhoAmI();
    bool ReadAccelConfig(uint8_t& value) { return SafeReadReg(0x1C, value); }
    bool ReadGyroConfig(uint8_t& value) { return SafeReadReg(0x1B, value); }
    bool ReadData(Mpu6050Data& data);
    bool ReadAccel(float& ax, float& ay, float& az);
    bool ReadGyro(float& gx, float& gy, float& gz);
    void GetLastData(Mpu6050Data& data) const { data = last_data_; }

private:
    gpio_num_t sda_pin_;
    gpio_num_t scl_pin_;
    i2c_master_bus_handle_t i2c_bus_;
    i2c_master_dev_handle_t i2c_dev_;
    bool initialized_ = false;
    Mpu6050Data last_data_;

    bool WriteReg(uint8_t reg, uint8_t value);
    uint8_t ReadReg(uint8_t reg);
    bool SafeReadReg(uint8_t reg, uint8_t& value);
    bool ReadRegs(uint8_t reg, uint8_t* buffer, size_t length);
    int16_t CombineBytes(uint8_t high, uint8_t low);
};

#endif // _MY_MPU6050_H_
