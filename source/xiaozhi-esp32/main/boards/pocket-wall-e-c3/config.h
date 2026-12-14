#ifndef POCKET_WALL_E_C3_CONFIG_H
#define POCKET_WALL_E_C3_CONFIG_H

#include <driver/gpio.h>

#define AUDIO_INPUT_SAMPLE_RATE 24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// Shared-clock full-duplex I2S: INMP441 + MAX98357A.
#define AUDIO_I2S_GPIO_BCLK GPIO_NUM_2
#define AUDIO_I2S_GPIO_WS GPIO_NUM_1
#define AUDIO_I2S_GPIO_DOUT GPIO_NUM_3
#define AUDIO_I2S_GPIO_DIN GPIO_NUM_8

#define DISPLAY_SDA_PIN GPIO_NUM_21
#define DISPLAY_SCL_PIN GPIO_NUM_20
#define DISPLAY_WIDTH 128
#define DISPLAY_HEIGHT 64
#define DISPLAY_MIRROR_X false
#define DISPLAY_MIRROR_Y false

// L298N Motor Driver (2-Wheel Differential Drive)
// Keep ENA and ENB jumper caps installed on the L298N for full speed.
#define MOTOR_IN1_GPIO GPIO_NUM_4  // Left motor +
#define MOTOR_IN2_GPIO GPIO_NUM_5  // Left motor -
#define MOTOR_IN3_GPIO GPIO_NUM_6  // Right motor +
#define MOTOR_IN4_GPIO GPIO_NUM_7  // Right motor -

// Approximate movement calibration for short cm/meter steps and turns
#define MOTOR_MS_PER_CM 25
#define MOTOR_MS_PER_DEGREE 4

#endif  // POCKET_WALL_E_C3_CONFIG_H
