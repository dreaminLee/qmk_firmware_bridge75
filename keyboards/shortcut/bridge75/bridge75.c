// Copyright 2025 emolitor (github.com/emolitor)
// Copyright 2024 Westberry Technology (ChangZhou) Corp., Ltd
// Copyright 2024 Wind (@yelishang)
// SPDX-License-Identifier: GPL-2.0-or-later

#include QMK_KEYBOARD_H
#include "bridge75.h"
#include "bootloader.h"

#ifndef BLINK_BASE
#define BLINK_BASE 128
#endif

// Magic value to detect wakeup from deep sleep (must match lp_sleep.c)
#define WAKEUP_MAGIC 0x5AA5

#ifdef WIRELESS_ENABLE
#include "wireless.h"

typedef union {
    uint32_t raw;
    struct {
        uint8_t devs : 3;
        uint8_t last_devs : 3;
        bool    sleep_off : 1;
    };
} confinfo_t;
confinfo_t confinfo;

// Long-press detection for wireless pairing (3 second hold)
#define LONG_PRESS_TIME_MS 3000

// USB mode RGB timeout (matches reference: 3 * 52 * 1000 ≈ 2.6 minutes)
#define USB_RGB_TIMEOUT_MS (3 * 52 * 1000)

// USB mode RGB sleep state tracking
static bool usb_rgb_off = false;
static bool usb_rgb_was_enabled = false;

typedef struct {
    uint32_t press_time;
    uint16_t keycode;
    uint8_t  devs;
} long_pressed_key_t;

static long_pressed_key_t long_pressed_keys[] = {
    {.keycode = BT_HOST1, .press_time = 0, .devs = DEVS_BT1},
    {.keycode = BT_HOST2, .press_time = 0, .devs = DEVS_BT2},
    {.keycode = BT_HOST3, .press_time = 0, .devs = DEVS_BT3},
    {.keycode = BT_2_4G,  .press_time = 0, .devs = DEVS_2G4},
};
#define NUM_LONG_PRESS_KEYS (sizeof(long_pressed_keys) / sizeof(long_pressed_key_t))

uint32_t post_init_timer = 0x00;

uint8_t blink_index  = 0;
bool    blink_fast   = true;
bool    blink_slow   = true;

// Expose md_send_devinfo to support the Bridge75 Bluetooth naming quirk
// See the readme.md for more information about the quirk.
void md_send_devinfo(const char *name);

// Expose wireless_task and smsg_is_busy to allow for more aggressive
// wireless_task processing and to prevent sleep when smsg_is_busy.
void wireless_task(void);
bool smsg_is_busy(void);

void eeconfig_init_kb(void) {
    confinfo.raw  = 0;
    confinfo.devs = DEVS_USB;
    eeconfig_update_kb(confinfo.raw);
    eeconfig_init_user();
}

void early_hardware_init_post(void) {
    // Enable LED power
    gpio_write_pin_low(LED_POWER_EN_PIN);
    gpio_set_pin_output(LED_POWER_EN_PIN);

    // Set GPIO as high input for battery charging state
    gpio_set_pin_input(BT_CABLE_PIN);
    gpio_set_pin_input_high(BT_CHARGE_PIN);
}

void keyboard_post_init_kb(void) {
    confinfo.raw = eeconfig_read_kb();

    // Set USB_POWER_EN_PIN state before enabling the output to avoid instability
    if (confinfo.devs == DEVS_USB && gpio_read_pin(BT_CABLE_PIN)) {
        gpio_write_pin_low(USB_POWER_EN_PIN);
    } else {
        gpio_write_pin_high(USB_POWER_EN_PIN);
    }
    gpio_set_pin_output(USB_POWER_EN_PIN);

    wireless_init();
    md_send_devinfo(MD_BT_NAME);
    wait_ms(10);
    wireless_devs_change(!confinfo.devs, confinfo.devs, false);
    post_init_timer = timer_read32();

    keyboard_post_init_user();
}

void usb_power_connect(void) {
    gpio_write_pin_low(USB_POWER_EN_PIN);
    wait_ms(5);
}

void usb_power_disconnect(void) {
    gpio_write_pin_high(USB_POWER_EN_PIN);
}

void suspend_power_down_kb(void) {
    gpio_write_pin_high(LED_POWER_EN_PIN);
    suspend_power_down_user();
}

void suspend_wakeup_init_kb(void) {
    // Re-enable LED power with brief stabilization delay
    // USB suspend doesn't discharge capacitors fully, so shorter delay is fine
    gpio_write_pin_low(LED_POWER_EN_PIN);
    wait_ms(10);

    wireless_devs_change(wireless_get_current_devs(), wireless_get_current_devs(), false);
    suspend_wakeup_init_user();
}

bool lpwr_is_allow_timeout_hook(void) {
    if (confinfo.sleep_off || smsg_is_busy() || gpio_read_pin(BT_CABLE_PIN)) {
        return false;
    }

    return true;
}

// Forward declaration - defined in quantum/keyboard.c but not in header
void last_matrix_activity_trigger(void);

// Check for long-press on wireless keys to trigger pairing mode
static void long_pressed_keys_hook(void) {
    for (uint8_t i = 0; i < NUM_LONG_PRESS_KEYS; i++) {
        if ((long_pressed_keys[i].press_time != 0) &&
            (timer_elapsed32(long_pressed_keys[i].press_time) >= LONG_PRESS_TIME_MS)) {
            // 3 second hold detected - trigger pairing mode (reset=true)
            // Only pair if we're already on this device
            if (confinfo.devs == long_pressed_keys[i].devs && *md_getp_state() != MD_STATE_PAIRING) {
                wireless_devs_change(confinfo.devs, long_pressed_keys[i].devs, true);
            }
            long_pressed_keys[i].press_time = 0;
        }
    }
}

#ifdef BATTERY_BAR_LED_COUNT
static bool fn_layer_active(void) {
    uint8_t current_layer = get_highest_layer(default_layer_state | layer_state);
    return (current_layer == 1) || (current_layer == 3);
}

#    ifndef BATTERY_BAR_VAL
#        define BATTERY_BAR_VAL RGB_INDICATOR_BRIGHTNESS
#    endif
#    define BATTERY_BAR_CHARGE_STEP_MS 1000
#    define BATTERY_BAR_CHARGE_HOLD_MS 1000
#    define BATTERY_BAR_GREEN_HUE 85

static uint32_t battery_bar_charge_start  = 0;
static bool     battery_bar_charge_active = false;

static bool battery_bar_is_charging(void) {
    return gpio_read_pin(BT_CABLE_PIN) && !gpio_read_pin(BT_CHARGE_PIN);
}

static void battery_bar_anim_update(void) {
    bool active = fn_layer_active() && battery_bar_is_charging();
    if (!active) {
        battery_bar_charge_active = false;
    } else if (!battery_bar_charge_active) {
        battery_bar_charge_active = true;
        battery_bar_charge_start  = timer_read32();
    }
}

static uint8_t battery_bar_level_lit(uint8_t bat_level) {
    uint8_t lit = (uint8_t)(((uint16_t)bat_level * BATTERY_BAR_LED_COUNT + 99) / 100);
    return (lit > BATTERY_BAR_LED_COUNT) ? BATTERY_BAR_LED_COUNT : lit;
}

static uint8_t battery_bar_charge_lit(uint8_t bat_level) {
    uint8_t        base_lit = battery_bar_level_lit(bat_level);
    const uint32_t missing  = BATTERY_BAR_LED_COUNT - base_lit;
    const uint32_t fill_ms  = missing * BATTERY_BAR_CHARGE_STEP_MS;
    const uint32_t cycle_ms = fill_ms + BATTERY_BAR_CHARGE_HOLD_MS;
    uint32_t       elapsed  = timer_elapsed32(battery_bar_charge_start) % cycle_ms;

    if (elapsed < fill_ms) {
        return base_lit + (uint8_t)(elapsed / BATTERY_BAR_CHARGE_STEP_MS);
    }
    return BATTERY_BAR_LED_COUNT;
}

static void battery_bar_draw(uint8_t led_min, uint8_t led_max) {
    battery_bar_anim_update();

    bool    cable_in = gpio_read_pin(BT_CABLE_PIN);
    bool    charging = cable_in && !gpio_read_pin(BT_CHARGE_PIN);
    uint8_t bat_level = *md_getp_bat();
    uint8_t lit       = 0;
    uint8_t red       = 0;
    uint8_t green     = 0;
    uint8_t blue      = 0;

    if (bat_level > 100) {
        bat_level = 100;
    }

    if (charging) {
        lit = battery_bar_charge_lit(bat_level);
        red = green = blue = BATTERY_BAR_VAL;
    } else {
        if (cable_in) {
            bat_level = 100;
        }
        lit           = battery_bar_level_lit(bat_level);
        uint8_t hue   = (uint16_t)bat_level * BATTERY_BAR_GREEN_HUE / 100;
        rgb_t   color = hsv_to_rgb((hsv_t){hue, 255, BATTERY_BAR_VAL});
        red           = color.r;
        green         = color.g;
        blue          = color.b;
    }

    for (uint8_t i = 0; i < BATTERY_BAR_LED_COUNT; i++) {
        uint8_t index = BATTERY_BAR_FIRST_INDEX + i;
        if (index < led_min || index >= led_max) {
            continue;
        }
        if (i < lit) {
            rgb_matrix_set_color(index, red, green, blue);
        } else {
            rgb_matrix_set_color(index, RGB_OFF);
        }
    }
}
#endif

static void bridge75_off_indicators_task(void) {
    static bool     drawn         = false;
    static uint32_t refresh_timer = 0;

#ifdef BATTERY_BAR_LED_COUNT
    battery_bar_anim_update();
#endif

    bool rgb_off      = !rgb_matrix_is_enabled() && !usb_rgb_off;
    bool caps_on      = host_keyboard_led_state().caps_lock;
    bool show_battery = false;
#ifdef BATTERY_BAR_LED_COUNT
    show_battery = fn_layer_active();
#endif
    bool need_draw = rgb_off && (show_battery || caps_on);

    if (need_draw) {
        if (!drawn || timer_elapsed32(refresh_timer) >= 50) {
            rgb_matrix_set_color_all(RGB_OFF);
#ifdef BATTERY_BAR_LED_COUNT
            if (show_battery) {
                battery_bar_draw(0, RGB_MATRIX_LED_COUNT);
            }
#endif
            if (caps_on) {
                rgb_matrix_set_color(CAPSLOCK_INDEX, RGB_INDICATOR_BRIGHTNESS, RGB_INDICATOR_BRIGHTNESS, RGB_INDICATOR_BRIGHTNESS);
            }
            rgb_matrix_update_pwm_buffers();
            refresh_timer = timer_read32();
            drawn         = true;
        }
    } else if (drawn) {
        if (!rgb_matrix_is_enabled() && !usb_rgb_off) {
            rgb_matrix_set_color_all(RGB_OFF);
            rgb_matrix_update_pwm_buffers();
        }
        drawn = false;
    }
}

void wireless_housekeeping_task_kb(void) {
    if (confinfo.sleep_off) {
        // Prevent RGB matrix timeout by keeping activity timer fresh
        last_matrix_activity_trigger();
    }

    // USB mode RGB timeout - disable RGB and cut LED power after inactivity
    // This matches the reference implementation behavior when cable is connected
    if (gpio_read_pin(BT_CABLE_PIN) && !usb_rgb_off && !confinfo.sleep_off) {
        if (last_input_activity_elapsed() >= USB_RGB_TIMEOUT_MS) {
            usb_rgb_was_enabled = rgb_matrix_is_enabled();
            rgb_matrix_disable_noeeprom();
            gpio_write_pin_high(LED_POWER_EN_PIN);
            usb_rgb_off = true;
        }
    }

    // Check for long-press on wireless keys
    long_pressed_keys_hook();

    bridge75_off_indicators_task();
}

void wireless_post_task(void) {
    if (post_init_timer && timer_elapsed32(post_init_timer) >= 100) {
        md_send_devctrl(MD_SND_CMD_DEVCTRL_FW_VERSION);   // get the module fw version.
        md_send_devctrl(MD_SND_CMD_DEVCTRL_SLEEP_BT_EN);  // timeout 30min to sleep in bt mode, enable
        md_send_devctrl(MD_SND_CMD_DEVCTRL_SLEEP_2G4_EN); // timeout 30min to sleep in 2.4g mode, enable
        wireless_devs_change(!confinfo.devs, confinfo.devs, false);
        post_init_timer = 0x00;
    }
}

void md_devs_change(uint8_t devs, bool reset) {
    switch (devs) {
        case DEVS_USB: {
            md_send_devctrl(MD_SND_CMD_DEVCTRL_USB);
        } break;
        case DEVS_2G4: {
            md_send_devctrl(MD_SND_CMD_DEVCTRL_2G4);
            if (reset) {
                md_send_devctrl(MD_SND_CMD_DEVCTRL_PAIR);
            }
        } break;
        case DEVS_BT1: {
            md_send_devctrl(MD_SND_CMD_DEVCTRL_BT1);
            if (reset) {
                md_send_devctrl(MD_SND_CMD_DEVCTRL_PAIR);
            }
        } break;
        case DEVS_BT2: {
            md_send_devctrl(MD_SND_CMD_DEVCTRL_BT2);
            if (reset) {
                md_send_devctrl(MD_SND_CMD_DEVCTRL_PAIR);
            }
        } break;
        case DEVS_BT3: {
            md_send_devctrl(MD_SND_CMD_DEVCTRL_BT3);
            if (reset) {
                md_send_devctrl(MD_SND_CMD_DEVCTRL_PAIR);
            }
        } break;
        default:
            break;
    }
}

bool process_record_kb(uint16_t keycode, keyrecord_t *record) {
    // Wake from USB RGB timeout on any key press
    if (record->event.pressed && usb_rgb_off) {
        gpio_write_pin_low(LED_POWER_EN_PIN);
        if (usb_rgb_was_enabled) {
            rgb_matrix_enable_noeeprom();
        }
        usb_rgb_off = false;
    }

    if (process_record_user(keycode, record) != true) {
        return false;
    }

    switch (keycode) {
        case EE_CLR: {
            // Only reset the eeprom on keypress to avoid repeating eeprom
            // clear if held down.
            if (record->event.pressed) {
                eeconfig_init();
                wireless_devs_change(!confinfo.devs, confinfo.devs, false);
            }
            return false;
        }
        case BT_USB: {
            wireless_devs_change(wireless_get_current_devs(), DEVS_USB, false);
            return false;
        }
        case BT_HOST1:
        case BT_HOST2:
        case BT_HOST3:
        case BT_2_4G: {
            // Timer-based long-press detection for wireless pairing
            // Short press: switch device immediately
            // Long press (3s): enter pairing mode (handled by long_pressed_keys_hook)
            for (uint8_t i = 0; i < NUM_LONG_PRESS_KEYS; i++) {
                if (keycode == long_pressed_keys[i].keycode) {
                    if (record->event.pressed) {
                        // Start timer and switch device immediately
                        long_pressed_keys[i].press_time = timer_read32();
                        wireless_devs_change(wireless_get_current_devs(), long_pressed_keys[i].devs, false);
                    } else {
                        // Clear timer on release
                        long_pressed_keys[i].press_time = 0;
                    }
                    break;
                }
            }
            return false;
        }
        case USBSLP: {
            if (record->event.pressed) {
                confinfo.sleep_off = !confinfo.sleep_off;
                eeconfig_update_kb(confinfo.raw);
            }
            return false;
        }
    }

    return true;
}

void wireless_devs_change_kb(uint8_t old_devs, uint8_t new_devs, bool reset) {
    if (confinfo.devs != wireless_get_current_devs()) {
        confinfo.devs = wireless_get_current_devs();
        eeconfig_update_kb(confinfo.raw);
    }
}

void blink(uint8_t key_index, uint8_t r, uint8_t g, uint8_t b, bool blink) {
    if (blink) {
        rgb_matrix_set_color(key_index, r, g, b);
    } else {
        rgb_matrix_set_color(key_index, RGB_OFF);
    }
}

#define CONNECTION_INDICATOR_GRACE_MS 3000
#define CONNECTION_INDICATOR_DEBOUNCE_MS 300

static uint8_t connection_indicator_state(void) {
    uint8_t        raw           = *md_getp_state();
    static uint8_t last_raw      = 0xFF;
    static uint32_t state_since  = 0;
    static bool     seen_connected = false;

    if (raw != last_raw) {
        last_raw    = raw;
        state_since = timer_read32();
    }
    if (raw == MD_STATE_CONNECTED) {
        seen_connected = true;
        return raw;
    }
    if (raw == MD_STATE_PAIRING) {
        return raw;
    }
    uint32_t elapsed = timer_elapsed32(state_since);
    if (!seen_connected && elapsed < CONNECTION_INDICATOR_GRACE_MS) {
        return MD_STATE_CONNECTED;
    }
    if (seen_connected && elapsed < CONNECTION_INDICATOR_DEBOUNCE_MS) {
        return MD_STATE_CONNECTED;
    }
    return raw;
}

void connection_indicators(void) {
    uint8_t state = connection_indicator_state();

    switch (confinfo.devs) {
        case DEVS_BT1: {
            if (state == MD_STATE_PAIRING) {
                blink(DEVS_BT1_INDEX, RGB_ADJ_WHITE, blink_fast);
            } else if (state != MD_STATE_CONNECTED) {
                blink(DEVS_BT1_INDEX, RGB_ADJ_WHITE, blink_slow);
            } else {
                rgb_matrix_set_color(DEVS_BT1_INDEX, RGB_ADJ_WHITE);
            }
        } break;
        case DEVS_BT2: {
            if (state == MD_STATE_PAIRING) {
                blink(DEVS_BT2_INDEX, RGB_ADJ_WHITE, blink_fast);
            } else if (state != MD_STATE_CONNECTED) {
                blink(DEVS_BT2_INDEX, RGB_ADJ_WHITE, blink_slow);
            } else {
                rgb_matrix_set_color(DEVS_BT2_INDEX, RGB_ADJ_WHITE);
            }
        } break;
        case DEVS_BT3: {
            if (state == MD_STATE_PAIRING) {
                blink(DEVS_BT3_INDEX, RGB_ADJ_WHITE, blink_fast);
            } else if (state != MD_STATE_CONNECTED) {
                blink(DEVS_BT3_INDEX, RGB_ADJ_WHITE, blink_slow);
            } else {
                rgb_matrix_set_color(DEVS_BT3_INDEX, RGB_ADJ_WHITE);
            }
        } break;
        case DEVS_2G4: {
            if (state == MD_STATE_PAIRING) {
                blink(DEVS_2G4_INDEX, RGB_ADJ_WHITE, blink_fast);
            } else if (state != MD_STATE_CONNECTED) {
                blink(DEVS_2G4_INDEX, RGB_ADJ_WHITE, blink_slow);
            } else {
                rgb_matrix_set_color(DEVS_2G4_INDEX, RGB_ADJ_WHITE);
            }
        } break;
    }
}

bool rgb_matrix_indicators_advanced_kb(uint8_t led_min, uint8_t led_max) {
    uint8_t current_layer = get_highest_layer(default_layer_state | layer_state);
    blink_index = blink_index + 1;
    blink_fast  = (blink_index % (BLINK_BASE/2) == 0) ? !blink_fast : blink_fast;
    blink_slow  = (blink_index % BLINK_BASE == 0) ? !blink_slow : blink_slow;

    if (!rgb_matrix_indicators_advanced_user(led_min, led_max)) {
        return false;
    }

    uint8_t connection_state = connection_indicator_state();

    // When in Layer 1 show the UX
    if ((current_layer == 1) || (current_layer == 3)) {
        // Set all mapped keys to orange
        uint8_t layer = get_highest_layer(layer_state);
        for (uint8_t row = 0; row < MATRIX_ROWS; ++row) {
            for (uint8_t col = 0; col < MATRIX_COLS; ++col) {
                uint8_t index = g_led_config.matrix_co[row][col];

                if (index >= led_min && index < led_max && index != NO_LED && keymap_key_to_keycode(layer, (keypos_t){col, row}) > KC_TRNS) {
                    if (current_layer == 1) {
                        rgb_matrix_set_color(index, RGB_ADJ_BLUE);
                    } else {
                        rgb_matrix_set_color(index, RGB_ADJ_ORANGE);
                    }
                }
            }
        }

#ifdef BATTERY_BAR_LED_COUNT
        battery_bar_draw(led_min, led_max);
#else
        if (gpio_read_pin(BT_CABLE_PIN) && !gpio_read_pin(BT_CHARGE_PIN)) {
            // Check if we are plugged in and charging
            rgb_matrix_set_color(ESCAPE_INDEX, RGB_ADJ_WHITE);
        } else {
            uint8_t bat_level = *md_getp_bat();
            if (bat_level > 90) {
                rgb_matrix_set_color(ESCAPE_INDEX, RGB_ADJ_GREEN);
            } else if (bat_level > 50) {
                rgb_matrix_set_color(ESCAPE_INDEX, RGB_ADJ_BLUE);
            } else if (bat_level > 10) {
                rgb_matrix_set_color(ESCAPE_INDEX, RGB_ADJ_YELLOW);
            } else if (bat_level > 0) {
                rgb_matrix_set_color(ESCAPE_INDEX, RGB_ADJ_RED);
            } else {
                // Only show battery if its actually been set
                rgb_matrix_set_color(ESCAPE_INDEX, RGB_OFF);
            }
        }
#endif

        // Win key is fixed blue and Alt key is fixed orange in both modes
        uint8_t win_key_index = g_led_config.matrix_co[5][1];
        uint8_t alt_key_index = g_led_config.matrix_co[5][2];

        if (win_key_index != NO_LED && win_key_index >= led_min && win_key_index < led_max) {
            rgb_matrix_set_color(win_key_index, RGB_ADJ_BLUE);
        }
        if (alt_key_index != NO_LED && alt_key_index >= led_min && alt_key_index < led_max) {
            rgb_matrix_set_color(alt_key_index, RGB_ADJ_ORANGE);
        }

        // Show active connection
        connection_indicators();
    } else if (confinfo.devs != DEVS_USB && connection_state != MD_STATE_CONNECTED) {
        // Always show wireless connection indicators when not connected
        connection_indicators();
    }

    return true;
}

// Exprimental change to fix duplicate and hung key presses on wireless
void wireless_send_nkro(report_nkro_t *report) {
    static report_keyboard_t temp_report_keyboard                 = {0};
    uint8_t                  wls_report_nkro[MD_SND_CMD_NKRO_LEN] = {0};
    static bool              nkro_active                          = false;
    bool                     nkro_nonzero                         = false;

    if (MD_STATE_PAIRING == *md_getp_state()) {
        nkro_active = false;
        return;
    }

#ifdef NKRO_ENABLE
    if (report != NULL) {
        report_nkro_t temp_report_nkro = *report;
        uint8_t       key_count        = 0;

        temp_report_keyboard.mods = temp_report_nkro.mods;
        for (uint8_t i = 0; i < NKRO_REPORT_BITS; i++) {
            key_count += __builtin_popcount(temp_report_nkro.bits[i]);
        }

        //
        // Use NKRO for sending when more than 6 keys are pressed
        // to solve the issue of the lack of a protocol flag in wireless mode.
        //

        for (uint8_t i = 0; i < key_count; i++) {
            uint8_t usageid;
            uint8_t idx, n = 0;

            for (n = 0; n < NKRO_REPORT_BITS && !temp_report_nkro.bits[n]; n++) {
            }
            usageid = (n << 3) | biton(temp_report_nkro.bits[n]);
            del_key_bit(&temp_report_nkro, usageid);

            for (idx = 0; idx < WLS_KEYBOARD_REPORT_KEYS; idx++) {
                if (temp_report_keyboard.keys[idx] == usageid) {
                    goto next;
                }
            }

            for (idx = 0; idx < WLS_KEYBOARD_REPORT_KEYS; idx++) {
                if (temp_report_keyboard.keys[idx] == 0x00) {
                    temp_report_keyboard.keys[idx] = usageid;
                    break;
                }
            }
        next:
            if (idx == WLS_KEYBOARD_REPORT_KEYS && (usageid < (MD_SND_CMD_NKRO_LEN * 8))) {
                wls_report_nkro[usageid / 8] |= 0x01 << (usageid % 8);
                nkro_nonzero = true;
            }
        }

        temp_report_nkro = *report;

        // find key up and del it.
        uint8_t nkro_keys = key_count;
        for (uint8_t i = 0; i < WLS_KEYBOARD_REPORT_KEYS; i++) {
            report_nkro_t found_report_nkro;
            uint8_t       usageid = 0x00;
            uint8_t       n;

            found_report_nkro = temp_report_nkro;

            for (uint8_t c = 0; c < nkro_keys; c++) {
                for (n = 0; n < NKRO_REPORT_BITS && !found_report_nkro.bits[n]; n++) {
                }
                usageid = (n << 3) | biton(found_report_nkro.bits[n]);
                del_key_bit(&found_report_nkro, usageid);
                if (usageid == temp_report_keyboard.keys[i]) {
                    del_key_bit(&temp_report_nkro, usageid);
                    nkro_keys--;
                    break;
                }
            }

            if (usageid != temp_report_keyboard.keys[i]) {
                temp_report_keyboard.keys[i] = 0x00;
            }
        }

    } else {
        memset(&temp_report_keyboard, 0, sizeof(temp_report_keyboard));
    }
#endif

    if (smsg_is_busy()) {
        wireless_task();
    }

    extern host_driver_t wireless_driver;
    wireless_driver.send_keyboard(&temp_report_keyboard);

    // Only send the extra NKRO bitmap while keys beyond the 5-key boot report
    // are active, and send one zero bitmap when the last of them is released.
    if (nkro_nonzero || nkro_active) {
        md_send_nkro(wls_report_nkro);
    }
    nkro_active = nkro_nonzero;
}

// Temporarily moved to lpws_wb32.c
// Deep Sleep hack, reboot on wake
//void lpwr_clock_enable_user(void) {
//    mcu_reset();
//}

// Fast wake from deep sleep optimization
// Override bootmagic_scan to skip the bootmagic check when waking from deep sleep.
// GPREG0 survives soft reset but not power cycles, so:
// - Cold boot: GPREG0 != WAKEUP_MAGIC → run normal bootmagic (can enter bootloader)
// - Wake from sleep: GPREG0 == WAKEUP_MAGIC → skip bootmagic for fast restart
void bootmagic_scan(void) {
    if (PWR->GPREG0 != WAKEUP_MAGIC) {
        // Cold boot - run normal bootmagic check
        matrix_scan();
#if defined(DEBOUNCE) && DEBOUNCE > 0
        wait_ms(DEBOUNCE * 2);
#else
        wait_ms(30);
#endif
        matrix_scan();

        // Check if bootmagic key (ESC) is held
        if (matrix_get_row(BOOTMAGIC_ROW) & (1 << BOOTMAGIC_COLUMN)) {
            eeconfig_disable();
            bootloader_jump();
        }
    }

    // Set marker so subsequent soft resets also skip bootmagic
    PWR->GPREG0 = WAKEUP_MAGIC;
}

#endif

bool rgb_matrix_indicators_kb(void) {
    if (!rgb_matrix_indicators_user()) {
        return false;
    }
    if (host_keyboard_led_state().caps_lock ) {
        rgb_matrix_set_color(CAPSLOCK_INDEX, RGB_INDICATOR_BRIGHTNESS, RGB_INDICATOR_BRIGHTNESS, RGB_INDICATOR_BRIGHTNESS);
    }
    return true;
}
