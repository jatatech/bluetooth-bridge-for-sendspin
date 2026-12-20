#pragma once

#include "driver/gpio.h"
#include "driver/i2c_types.h"
#include "driver/i2s_common.h"

namespace board {

// Waveshare ESP32-S31-Touch-LCD-4.3C (N16R16) pin mapping
// Reference: https://docs.waveshare.com/ESP32-S31-Touch-LCD-4.3C#interfaces

constexpr int lcd_width = 800;
constexpr int lcd_height = 480;
constexpr uint32_t lcd_pclk_hz = 16000000;

// RGB565 data bus: D0-D4 (B3-B7), D5-D10 (G2-G7), D11-D15 (R3-R7)
constexpr gpio_num_t lcd_b3 = GPIO_NUM_8;
constexpr gpio_num_t lcd_b4 = GPIO_NUM_9;
constexpr gpio_num_t lcd_b5 = GPIO_NUM_10;
constexpr gpio_num_t lcd_b6 = GPIO_NUM_11;
constexpr gpio_num_t lcd_b7 = GPIO_NUM_12;
constexpr gpio_num_t lcd_g2 = GPIO_NUM_13;
constexpr gpio_num_t lcd_g3 = GPIO_NUM_14;
constexpr gpio_num_t lcd_g4 = GPIO_NUM_15;
constexpr gpio_num_t lcd_g5 = GPIO_NUM_16;
constexpr gpio_num_t lcd_g6 = GPIO_NUM_17;
constexpr gpio_num_t lcd_g7 = GPIO_NUM_18;
constexpr gpio_num_t lcd_r3 = GPIO_NUM_19;
constexpr gpio_num_t lcd_r4 = GPIO_NUM_33;
constexpr gpio_num_t lcd_r5 = GPIO_NUM_34;
constexpr gpio_num_t lcd_r6 = GPIO_NUM_35;
constexpr gpio_num_t lcd_r7 = GPIO_NUM_36;

constexpr gpio_num_t lcd_pclk = GPIO_NUM_40;
constexpr gpio_num_t lcd_de = GPIO_NUM_43;
constexpr gpio_num_t lcd_hsync = GPIO_NUM_44;
constexpr gpio_num_t lcd_vsync = GPIO_NUM_45;
constexpr gpio_num_t lcd_bl_pwm = GPIO_NUM_47;

// Shared I2C bus (GT911, ES8389, PCF85063, QMI8658, BQ27220)
constexpr i2c_port_num_t i2c_port = I2C_NUM_0;
constexpr gpio_num_t i2c_sda = GPIO_NUM_0;
constexpr gpio_num_t i2c_scl = GPIO_NUM_1;
constexpr uint32_t i2c_freq_hz = 400000;

// GT911 capacitive touch
constexpr gpio_num_t touch_int = GPIO_NUM_2;
constexpr gpio_num_t touch_rst = GPIO_NUM_46;

// ES8389 audio codec (7-bit I2C addr 0x10) and speaker amplifier
constexpr uint8_t es8389_i2c_addr_7bit = 0x10;
constexpr int i2s_port = I2S_NUM_0;
constexpr gpio_num_t i2s_bclk = GPIO_NUM_37;
constexpr gpio_num_t i2s_ws = GPIO_NUM_38;
constexpr gpio_num_t i2s_dout = GPIO_NUM_39;  // Host DOUT -> codec DSDIN
constexpr gpio_num_t i2s_din = GPIO_NUM_42;   // Host DIN  <- codec ASDOUT
constexpr gpio_num_t pa_ctrl = GPIO_NUM_57;   // Active high speaker amp enable

// Status LED (GPIO controlled, not WS2812)
constexpr gpio_num_t status_led = GPIO_NUM_55;

}  // namespace board
