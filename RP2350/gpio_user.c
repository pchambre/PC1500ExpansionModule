/* gpio_user.c -- see gpio_user.h. The wire format is pc_exp.h's
 * EXP_COMMAND_GPIO. */
#include "gpio_user.h"

#include <stdio.h>
#include <string.h>

#include "pc_exp.h"

enum { MODE_IDLE, MODE_IN, MODE_OUT, MODE_ADC, MODE_PWM };

typedef struct {
    uint8_t gpio;
    int8_t adc; /* the ADC channel, or -1 */
} pin_t;

/* Each board's spare pins (2026-12-03, GPIO_KEYWORDS_PLAN.md):
 * - Pico 2 W dongle: GP28 (ADC2), header J3 pin 1 / module pin 34 -- also
 *   the SD bridge's INT (MCONF BRIDGEINT) and the screen trigger (BLDISP).
 * - Plus-W: GPIO24-35 and 43-45 (ADC3-5) on the bottom pads, GPIO42 (ADC2)
 *   on header pin 34 (taken as the dongle's GP28). GPIO23 is the board's
 *   LED, 36-39 its radio, 40/41 the GreenPAK I2C, 46 VSYS, 47 the PSRAM.
 * - Card: GPIO26 (TP5), 44-47 (TP6/TP7/TP4/TP8, ADC4-7), from the
 *   schematic's netlist. */
static const pin_t k_dongle[] = {{28, 2}};
static const pin_t k_plusw[] = {
    {24, -1}, {25, -1}, {26, -1}, {27, -1}, {28, -1}, {29, -1}, {30, -1}, {31, -1},
    {32, -1}, {33, -1}, {34, -1}, {35, -1}, {42, 2},  {43, 3},  {44, 4},  {45, 5},
};
static const pin_t k_card[] = {{26, -1}, {44, 4}, {45, 5}, {46, 6}, {47, 7}};

typedef struct {
    uint8_t mode;
    uint8_t pull;
    bool level;    /* MODE_OUT's */
    uint16_t duty; /* MODE_PWM's, hundredths of a percent */
    uint32_t freq;
} state_t;

static const pin_t *g_pins = k_dongle;
static uint8_t g_count = 1;
static gpio_user_hal_t g_hal;
static state_t g_state[GPIO_USER_MAX_PINS];
static volatile bool g_pwm_any, g_hold_any;

void gpio_user_init(gpio_user_board_t board, const gpio_user_hal_t *hal) {
    switch (board) {
        case GPIO_USER_BOARD_PLUSW:
            g_pins = k_plusw;
            g_count = (uint8_t)(sizeof k_plusw / sizeof k_plusw[0]);
            break;
        case GPIO_USER_BOARD_CARD:
            g_pins = k_card;
            g_count = (uint8_t)(sizeof k_card / sizeof k_card[0]);
            break;
        default:
            g_pins = k_dongle;
            g_count = (uint8_t)(sizeof k_dongle / sizeof k_dongle[0]);
            break;
    }
    g_hal = *hal;
    memset(g_state, 0, sizeof g_state);
    g_pwm_any = g_hold_any = false;
}

/* pico-sdk's PWM_GPIO_SLICE_NUM: GPIO0-31 on slices 0-7, 32-47 on 8-11
 * (RP2350B); the channel (A/B) is the GPIO's low bit. */
static uint8_t slice_of(uint8_t gpio) { return gpio < 32 ? (uint8_t)((gpio >> 1) & 7) : (uint8_t)(8 + ((gpio >> 1) & 3)); }

static const char *taken(uint8_t gpio) { return g_hal.taken ? g_hal.taken(g_hal.ctx, gpio) : NULL; }

static int find(uint8_t gpio) {
    for (uint8_t i = 0; i < g_count; i++)
        if (g_pins[i].gpio == gpio) return i;
    return -1;
}

static void update_flags(void) {
    bool pwm = false, hold = false;
    for (uint8_t i = 0; i < g_count; i++) {
        if (g_state[i].mode == MODE_PWM) pwm = true;
        if (g_state[i].mode == MODE_OUT || g_state[i].pull != GPIO_USER_PULL_NONE) hold = true;
    }
    g_pwm_any = pwm;
    g_hold_any = hold;
}

/* Another of our pins running PWM on i's slice? */
static bool slice_busy_other(int i) {
    uint8_t s = slice_of(g_pins[i].gpio);
    for (uint8_t j = 0; j < g_count; j++)
        if ((int)j != i && g_state[j].mode == MODE_PWM && slice_of(g_pins[j].gpio) == s) return true;
    return false;
}

static void pwm_off(int i) {
    g_hal.pwm_stop(g_hal.ctx, g_pins[i].gpio, !slice_busy_other(i));
    g_state[i].mode = MODE_IDLE;
}

void gpio_user_refresh(void) {
    for (uint8_t i = 0; i < g_count; i++) {
        state_t *s = &g_state[i];
        if ((s->mode == MODE_IDLE && s->pull == GPIO_USER_PULL_NONE) || !taken(g_pins[i].gpio)) continue;
        if (s->mode == MODE_PWM) pwm_off(i);
        if (g_hal.release) {
            g_hal.release(g_hal.ctx, g_pins[i].gpio);
        } else {
            g_hal.pull(g_hal.ctx, g_pins[i].gpio, GPIO_USER_PULL_NONE);
            g_hal.input(g_hal.ctx, g_pins[i].gpio);
        }
        memset(s, 0, sizeof *s);
    }
    update_flags();
}

bool gpio_user_pwm_running(void) { return g_pwm_any; }
bool gpio_user_holds_pins(void) { return g_hold_any; }

/* The pin an input, its pull kept (from PWM: the PWM stopped first). */
static void to_input(int i) {
    if (g_state[i].mode == MODE_PWM) pwm_off(i);
    g_hal.input(g_hal.ctx, g_pins[i].gpio);
    if (g_state[i].mode == MODE_ADC) g_state[i].pull = GPIO_USER_PULL_NONE; /* adc_gpio_init cleared it */
    g_state[i].mode = MODE_IN;
}

static uint8_t do_pwm(int i, uint16_t duty, uint32_t freq) {
    state_t *s = &g_state[i];
    uint8_t gpio = g_pins[i].gpio, sl = slice_of(gpio);
    if (duty > GPIO_USER_DUTY_FULL || freq < GPIO_USER_PWM_FREQ_MIN || freq > GPIO_USER_PWM_FREQ_MAX)
        return EXP_STATUS_ERROR;
    if (duty == 0) {
        if (s->mode == MODE_PWM) to_input(i);
        update_flags();
        return EXP_STATUS_SUCCESS;
    }
    /* the slice's other pins: the same channel would be the same output; the
     * other channel shares the counter, so its frequency */
    for (uint8_t j = 0; j < g_count; j++) {
        if ((int)j == i || g_state[j].mode != MODE_PWM || slice_of(g_pins[j].gpio) != sl) continue;
        if ((g_pins[j].gpio & 1) == (gpio & 1) || g_state[j].freq != freq) return EXP_STATUS_ERROR;
    }
    if (!g_hal.pwm(g_hal.ctx, gpio, freq, duty)) return EXP_STATUS_ERROR;
    if (s->mode == MODE_ADC) s->pull = GPIO_USER_PULL_NONE;
    s->mode = MODE_PWM;
    s->duty = duty;
    s->freq = freq;
    update_flags();
    return EXP_STATUS_SUCCESS;
}

/* "12.5" from 1250 hundredths */
static void format_duty(uint16_t duty, char *out) {
    unsigned whole = duty / 100u, frac = duty % 100u;
    if (frac == 0) sprintf(out, "%u", whole);
    else if (frac % 10 == 0) sprintf(out, "%u.%u", whole, frac / 10);
    else sprintf(out, "%u.%02u", whole, frac);
}

static void list_line(int i, uint8_t *line) {
    char text[48], duty[8];
    const state_t *s = &g_state[i];
    uint8_t gpio = g_pins[i].gpio;
    const char *why = taken(gpio);
    int n = sprintf(text, "GP%u ", gpio);
    if (why) {
        n += sprintf(text + n, "TAKEN: %s", why);
    } else {
        switch (s->mode) {
            case MODE_IN: n += sprintf(text + n, "IN %u", g_hal.read(g_hal.ctx, gpio) ? 1u : 0u); break;
            case MODE_OUT: n += sprintf(text + n, "OUT %u", s->level ? 1u : 0u); break;
            case MODE_ADC: n += sprintf(text + n, "ADC %u", (unsigned)g_hal.adc(g_hal.ctx, gpio, (uint8_t)g_pins[i].adc)); break;
            case MODE_PWM:
                format_duty(s->duty, duty);
                n += sprintf(text + n, "PWM %s%% %luHZ", duty, (unsigned long)s->freq);
                break;
            default: n += sprintf(text + n, "--"); break;
        }
        if (s->pull == GPIO_USER_PULL_UP) n += sprintf(text + n, " UP");
        else if (s->pull == GPIO_USER_PULL_DOWN) n += sprintf(text + n, " DOWN");
        if (s->mode == MODE_IDLE && g_pins[i].adc >= 0) n += sprintf(text + n, " (ADC%d)", g_pins[i].adc);
    }
    memset(line, ' ', GPIO_USER_LINE_LEN);
    memcpy(line, text, n > GPIO_USER_LINE_LEN ? GPIO_USER_LINE_LEN : (size_t)n);
}

uint8_t gpio_user_command(uint8_t *w) {
    uint8_t op = w[0];
    int i;
    gpio_user_refresh();
    if (op == EXP_GPIO_LIST) {
        w[0] = g_count;
        for (uint8_t k = 0; k < g_count; k++) list_line(k, w + 1 + k * GPIO_USER_LINE_LEN);
        return EXP_STATUS_SUCCESS;
    }
    i = find(w[1]);
    if (i < 0 || taken(w[1])) return EXP_STATUS_ERROR;
    state_t *s = &g_state[i];
    uint8_t gpio = g_pins[i].gpio;
    switch (op) {
        case EXP_GPIO_OUT:
            if (w[2] > 1) return EXP_STATUS_ERROR;
            if (s->mode == MODE_PWM) pwm_off(i);
            g_hal.output(g_hal.ctx, gpio, w[2] != 0);
            if (s->mode == MODE_ADC) s->pull = GPIO_USER_PULL_NONE;
            s->mode = MODE_OUT;
            s->level = w[2] != 0;
            break;
        case EXP_GPIO_IN:
            to_input(i);
            w[0] = g_hal.read(g_hal.ctx, gpio) ? 1 : 0;
            break;
        case EXP_GPIO_PULL:
            if (w[2] > GPIO_USER_PULL_DOWN) return EXP_STATUS_ERROR;
            /* an untouched pin, or the ADC's (no digital input), an input first */
            if (s->mode == MODE_IDLE || s->mode == MODE_ADC) to_input(i);
            g_hal.pull(g_hal.ctx, gpio, w[2]);
            s->pull = w[2];
            break;
        case EXP_GPIO_PWM:
            return do_pwm(i, (uint16_t)(w[2] << 8 | w[3]),
                          (uint32_t)w[4] << 24 | (uint32_t)w[5] << 16 | (uint32_t)w[6] << 8 | w[7]);
        case EXP_GPIO_ADC: {
            if (g_pins[i].adc < 0) return EXP_STATUS_ERROR;
            if (s->mode == MODE_PWM) pwm_off(i);
            uint16_t v = g_hal.adc(g_hal.ctx, gpio, (uint8_t)g_pins[i].adc);
            s->mode = MODE_ADC;
            s->pull = GPIO_USER_PULL_NONE;
            w[0] = (uint8_t)(v >> 8);
            w[1] = (uint8_t)v;
            break;
        }
        default: return EXP_STATUS_ERROR;
    }
    update_flags();
    return EXP_STATUS_SUCCESS;
}
