/* gpio_user.h -- the GP* keywords' pins (2026-12-09, GPIO_KEYWORDS_PLAN.md):
 * digital in/out, pulls, the ADC and PWM on the RP2350 GPIOs that nothing
 * else on the board uses, for BASIC programs (keywords.c GPOUT, GPIN,
 * GPPULL, GPADC, GPPWM, GPLS) and machine code (pc_exp.h EXP_COMMAND_GPIO).
 *
 * Pins are raw GPIO numbers, each board's own list (gpio_user.c): a pin
 * not on it, or on it but in use right now (the dongle's header pin 34
 * under MCONF BRIDGEINT or BLDISP), is refused. A pin that becomes taken
 * is let go -- back to an input -- the next time a GP* command or an MCONF
 * change runs (gpio_user_refresh()).
 *
 * Sleep: a PWM running keeps the MCU awake (DORMANT stops its clock); a
 * driven output or a pull limits sleep to DORMANT, which keeps the pins as
 * they are (POWMAN powers the core down and restarts it, every pin an
 * input). A cold MCU start leaves every pin an input.
 *
 * Portable C, no allocation, the hardware as callbacks: the firmware gives
 * pico-sdk's gpio/adc/pwm (monitor.c), pc1500emu's ExpansionMock a
 * simulated pin model. One instance (file-level state), as fl_store.c. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GPIO_USER_BOARD_DONGLE, /* Pico 2 W dongle */
    GPIO_USER_BOARD_PLUSW,  /* the dongle on a Waveshare RP2350B-Plus-W */
    GPIO_USER_BOARD_CARD,   /* the RP2354B internal card */
} gpio_user_board_t;

/* GPPULL's modes */
#define GPIO_USER_PULL_NONE 0
#define GPIO_USER_PULL_UP 1
#define GPIO_USER_PULL_DOWN 2

/* GPPWM's limits: the slowest a 16-bit counter with an 8-bit divider makes
 * at 150 MHz is ~9 Hz; above 100 kHz the duty's steps get coarse. */
#define GPIO_USER_PWM_FREQ_MIN 10u
#define GPIO_USER_PWM_FREQ_MAX 100000u
#define GPIO_USER_PWM_FREQ_DEFAULT 1000u
#define GPIO_USER_DUTY_FULL 10000u /* duty in hundredths of a percent */

#define GPIO_USER_LINE_LEN 26 /* one GPLS line: an LCD line */
#define GPIO_USER_MAX_PINS 20

typedef struct {
    void *ctx;
    /* the pin an input (SIO function, input buffer on), pulls as they are */
    void (*input)(void *ctx, uint8_t gpio);
    void (*output)(void *ctx, uint8_t gpio, bool level);
    void (*pull)(void *ctx, uint8_t gpio, uint8_t mode);
    bool (*read)(void *ctx, uint8_t gpio);
    /* the pin an ADC input (adc_gpio_init: no pulls, no digital input), one
     * 12-bit conversion of channel */
    uint16_t (*adc)(void *ctx, uint8_t gpio, uint8_t channel);
    /* the pin to its PWM slice, the slice at freq Hz, the pin's channel at
     * duty/GPIO_USER_DUTY_FULL; false if freq can't be made */
    bool (*pwm)(void *ctx, uint8_t gpio, uint32_t freq, uint16_t duty);
    /* the pin's channel to 0; the slice off too if slice_idle */
    void (*pwm_stop)(void *ctx, uint8_t gpio, bool slice_idle);
    /* why the pin is in use by something else right now ("BRIDGEINT"), or
     * NULL. May be NULL: no pin is ever taken. */
    const char *(*taken)(void *ctx, uint8_t gpio);
    /* a pin just found taken: give it back to its owner (pulls as it wants
     * them). May be NULL: input() with no pull. */
    void (*release)(void *ctx, uint8_t gpio);
} gpio_user_hal_t;

/* Forgets every pin's state (nothing is touched: at a cold start they're
 * all inputs already) and uses this board's list and hal from now on. */
void gpio_user_init(gpio_user_board_t board, const gpio_user_hal_t *hal);

/* EXP_COMMAND_GPIO (pc_exp.h): the sub-op at window[0]. Returns an
 * EXP_STATUS_*: ERROR for a pin not on the list or taken, a bad value, a
 * GPADC on a pin with no ADC, or a PWM frequency the slice's other pin
 * already runs differently. */
uint8_t gpio_user_command(uint8_t *window);

/* Lets go of any pin that has become taken. */
void gpio_user_refresh(void);

/* For the sleep decision (monitor.c): any PWM running; any pin driven or
 * pulled (DORMANT only). Plain reads, safe from the other core. */
bool gpio_user_pwm_running(void);
bool gpio_user_holds_pins(void);

#ifdef __cplusplus
}
#endif
