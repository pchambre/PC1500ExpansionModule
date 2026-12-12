/* gpio_user_hw.h -- gpio_user.h's pins on the real hardware (2026-12-09). */
#pragma once

/* The board's list and pico-sdk's gpio/adc/pwm to gpio_user. Once, at boot,
 * after mcu_config_init(). */
void gpio_user_hw_init(void);
