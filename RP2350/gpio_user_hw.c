/* gpio_user_hw.c -- gpio_user.h's hardware on the RP2350 (2026-12-09):
 * pico-sdk's gpio, adc and pwm. Nothing else in the firmware uses the ADC
 * or a PWM slice, so the GP* keywords have them to themselves.
 *
 * The dongle's header pin 34 (GP28; GPIO42 on the Plus-W) is the SD
 * bridge's INT under MCONF BRIDGEINT=1 and the screen trigger under
 * BLDISP=1: taken then, and given back with the pull its owner set
 * (sc18is602b.c: up; screen_watch.c: down). */
#include "gpio_user_hw.h"

#include "board_pins.h"
#include "gpio_user.h"
#include "hardware/adc.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "mcu_config.h"

static void hw_input(void *ctx, uint8_t gpio) {
    (void)ctx;
    gpio_set_dir(gpio, GPIO_IN);
    gpio_set_function(gpio, GPIO_FUNC_SIO); /* input buffer on, pad isolation off */
}

static void hw_output(void *ctx, uint8_t gpio, bool level) {
    (void)ctx;
    gpio_put(gpio, level);
    gpio_set_dir(gpio, GPIO_OUT);
    gpio_set_function(gpio, GPIO_FUNC_SIO);
}

static void hw_pull(void *ctx, uint8_t gpio, uint8_t mode) {
    (void)ctx;
    gpio_set_pulls(gpio, mode == GPIO_USER_PULL_UP, mode == GPIO_USER_PULL_DOWN);
}

static bool hw_read(void *ctx, uint8_t gpio) {
    (void)ctx;
    return gpio_get(gpio);
}

/* adc_init() each time: it's a few microseconds, and a DORMANT sleep in
 * between needn't be thought about. */
static uint16_t hw_adc(void *ctx, uint8_t gpio, uint8_t channel) {
    (void)ctx;
    adc_init();
    adc_gpio_init(gpio);
    adc_select_input(channel);
    return adc_read();
}

/* The slice's divider (in sixteenths, 1-255.9375) as small as freq allows,
 * so the counter's wrap -- the duty's resolution -- is as large as it can
 * be. The slice's other channel runs at the same freq (gpio_user.c checks),
 * so its divider and wrap come out the same and its level still holds. */
static bool hw_pwm(void *ctx, uint8_t gpio, uint32_t freq, uint16_t duty) {
    (void)ctx;
    uint slice = pwm_gpio_to_slice_num(gpio);
    uint64_t clk16 = (uint64_t)clock_get_hz(clk_sys) * 16u;
    uint64_t per = (uint64_t)freq * 65536u;
    uint64_t div16 = (clk16 + per - 1) / per;
    if (div16 < 16) div16 = 16;
    if (div16 > 255u * 16u + 15u) return false;
    uint64_t top = clk16 / (div16 * freq);
    if (top < 2 || top > 65536u) return false;
    top -= 1;
    pwm_set_clkdiv_int_frac4(slice, (uint8_t)(div16 >> 4), (uint8_t)(div16 & 15u));
    pwm_set_wrap(slice, (uint16_t)top);
    /* level top+1 is always high: 100 % */
    uint32_t level = (uint32_t)(((top + 1) * duty + GPIO_USER_DUTY_FULL / 2) / GPIO_USER_DUTY_FULL);
    pwm_set_gpio_level(gpio, (uint16_t)(level > 0xFFFFu ? 0xFFFFu : level));
    gpio_set_function(gpio, GPIO_FUNC_PWM);
    pwm_set_enabled(slice, true);
    return true;
}

static void hw_pwm_stop(void *ctx, uint8_t gpio, bool slice_idle) {
    (void)ctx;
    pwm_set_gpio_level(gpio, 0);
    if (slice_idle) pwm_set_enabled(pwm_gpio_to_slice_num(gpio), false);
    gpio_set_dir(gpio, GPIO_IN);
    gpio_set_function(gpio, GPIO_FUNC_SIO);
}

static const char *hw_taken(void *ctx, uint8_t gpio) {
    (void)ctx;
#ifdef PIN_DONGLE_HEADER_34
    if (gpio == PIN_DONGLE_HEADER_34) {
        if (mcu_config_get(MCU_CONFIG_BRIDGEINT)) return "BRIDGEINT";
        if (mcu_config_get(MCU_CONFIG_BLDISP)) return "BLDISP";
    }
#else
    (void)gpio;
#endif
    return NULL;
}

static void hw_release(void *ctx, uint8_t gpio) {
    (void)ctx;
    bool up = mcu_config_get(MCU_CONFIG_BRIDGEINT) != 0;
    gpio_set_dir(gpio, GPIO_IN);
    gpio_set_function(gpio, GPIO_FUNC_SIO);
    gpio_set_pulls(gpio, up, !up);
}

void gpio_user_hw_init(void) {
    static const gpio_user_hal_t hal = {
        .ctx = NULL,
        .input = hw_input,
        .output = hw_output,
        .pull = hw_pull,
        .read = hw_read,
        .adc = hw_adc,
        .pwm = hw_pwm,
        .pwm_stop = hw_pwm_stop,
        .taken = hw_taken,
        .release = hw_release,
    };
#if defined(PC1500_TARGET_CARD)
    gpio_user_init(GPIO_USER_BOARD_CARD, &hal);
#elif defined(PC1500_BOARD_PLUSW)
    gpio_user_init(GPIO_USER_BOARD_PLUSW, &hal);
#else
    gpio_user_init(GPIO_USER_BOARD_DONGLE, &hal);
#endif
}
