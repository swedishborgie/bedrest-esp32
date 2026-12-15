/**
 * Motion latching and watchdog — see motion_control.h.
 *
 * The stop packets themselves are sent by the caller-provided send_stop
 * callback; this module owns only the latch state, deadlines and expiry
 * detection, so it has no dependency on the BLE or MQTT layers.
 */
#include "motion_control.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "bedrest_protocol.h"

static const char *TAG = "motion";

/* Latch groups: position commands (headup/headdown/footup/footdown) and
 * massage commands (massageheadup/.../massagefootdown). */
#define MOTION_POSITION_MASK 0x0F
#define MOTION_MASSAGE_MASK  0xF0
/* One latch slot per motion command bit (8 bits across both masks). Sized
 * from the masks so adding/removing a motion command can't silently drop a
 * deadline; the compile-time check below enforces it. */
#define MOTION_MAX_COMMANDS  8
_Static_assert(__builtin_popcount((unsigned)(MOTION_POSITION_MASK |
                                             MOTION_MASSAGE_MASK)) ==
                   MOTION_MAX_COMMANDS,
               "MOTION_MAX_COMMANDS must equal the number of motion bits");

static uint8_t s_motion_active;   /* bitmask of active motion commands */
/** Per-command stop deadlines; index i corresponds to bit (1 << i). */
static TickType_t s_motion_deadline[MOTION_MAX_COMMANDS];
static bool s_motion_timer_running;
/* Guards s_motion_active / s_motion_timer_running: written from the MQTT
 * event task, read/cleared from the watchdog task and the NimBLE host task. */
static portMUX_TYPE s_motion_lock = portMUX_INITIALIZER_UNLOCKED;

/** Bed stop-packet sender and force-stop notifier, installed by
 *  motion_control_start(). */
static motion_send_fn s_send_stop;
static void (*s_on_force_stopped)(const char *reason);

static void motion_watchdog_task(void *arg);
static int motion_bit(const char *cmd_name);

void motion_control_start(motion_send_fn send_stop,
                          void (*on_force_stopped)(const char *reason)) {
    s_send_stop = send_stop;
    s_on_force_stopped = on_force_stopped;
    xTaskCreate(motion_watchdog_task, "motion_wd", 3072, NULL, 4, NULL);
}

/** Watchdog task: force-stop motion if a hold was never released. */
static void motion_watchdog_task(void *arg) {
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!s_motion_timer_running || s_motion_active == 0) {
            continue;
        }
        TickType_t now = xTaskGetTickCount();
        bool expired = false;
        portENTER_CRITICAL(&s_motion_lock);
        for (int i = 0; i < MOTION_MAX_COMMANDS; i++) {
            if ((s_motion_active & (1u << i)) && now >= s_motion_deadline[i]) {
                expired = true;
                break;
            }
        }
        portEXIT_CRITICAL(&s_motion_lock);
        if (expired) {
            motion_force_stop("watchdog timeout", true);
            if (s_on_force_stopped != NULL) {
                s_on_force_stopped("watchdog timeout");
            }
        }
    }
}

bool motion_is_motion_command(const char *cmd_name) {
    return cmd_name != NULL && motion_bit(cmd_name) >= 0;
}

/** Bit index of a motion command in s_motion_active, or -1. */
static int motion_bit(const char *cmd_name) {
    static const struct { const char *name; uint8_t bit; } bits[] = {
        {"headup", MOTION_BIT_HEADUP}, {"headdown", MOTION_BIT_HEADDOWN},
        {"footup", MOTION_BIT_FOOTUP}, {"footdown", MOTION_BIT_FOOTDOWN},
        {"massageheadup", 0x10}, {"massageheaddown", 0x20},
        {"massagefootup", 0x40}, {"massagefootdown", 0x80},
    };
    for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); i++) {
        if (strcmp(cmd_name, bits[i].name) == 0) {
            return bits[i].bit;
        }
    }
    return -1;
}

/** Clear the latch group(s) a stop command covers. Caller holds the lock. */
static void motion_clear_stop_locked(const char *cmd_name) {
    if (strcmp(cmd_name, "stopmotion") == 0) {
        s_motion_active &= (uint8_t)~MOTION_POSITION_MASK;
    } else if (strcmp(cmd_name, "stopmassage") == 0) {
        s_motion_active &= (uint8_t)~MOTION_MASSAGE_MASK;
    }
    if (s_motion_active == 0) {
        s_motion_timer_running = false;
    }
}

motion_result_t motion_handle(const char *cmd_name, unsigned timeout_ms) {
    /* Stop commands only clear latches; they are always valid and never
     * need a value. */
    if (strcmp(cmd_name, "stopmotion") == 0 ||
        strcmp(cmd_name, "stopmassage") == 0) {
        portENTER_CRITICAL(&s_motion_lock);
        motion_clear_stop_locked(cmd_name);
        portEXIT_CRITICAL(&s_motion_lock);
        return MOTION_RESULT_STOPPED;
    }

    int bit = motion_bit(cmd_name);
    if (bit < 0) {
        return MOTION_RESULT_UNKNOWN;
    }

    /* Latch: record the command and arm the watchdog. A later
     * stopmotion/stopmassage clears the matching bits. `bit` is always
     * one of MOTION_MAX_COMMANDS single bits (it comes from the table above),
     * so exactly one slot in s_motion_deadline[] matches; fail loudly rather
     * than silently falling back to a wrong index. */
    int idx = -1;
    for (int b = 0; b < MOTION_MAX_COMMANDS; b++) {
        if (bit == (int)(1u << b)) {
            idx = b;
            break;
        }
    }
    if (idx < 0) {
        ESP_LOGE(TAG, "motion bit %d outside latch table", bit);
        return MOTION_RESULT_UNKNOWN;
    }

    unsigned eff_timeout = timeout_ms > 0 ? timeout_ms
                                          : CONFIG_BEDREST_MOTION_WATCHDOG_MS;
    portENTER_CRITICAL(&s_motion_lock);
    s_motion_active |= (uint8_t)bit;
    s_motion_deadline[idx] = xTaskGetTickCount() + pdMS_TO_TICKS(eff_timeout);
    s_motion_timer_running = true;
    portEXIT_CRITICAL(&s_motion_lock);
    ESP_LOGI(TAG, "Motion command %s latched (timeout %u ms)", cmd_name,
             eff_timeout);
    return MOTION_RESULT_LATCHED;
}

/** Snapshot of the latch bitmask under the lock. */
static uint8_t motion_active_snapshot(void) {
    portENTER_CRITICAL(&s_motion_lock);
    uint8_t active = s_motion_active;
    portEXIT_CRITICAL(&s_motion_lock);
    return active;
}

bool motion_position_active(void) {
    return (motion_active_snapshot() & MOTION_POSITION_MASK) != 0;
}

bool motion_position_limit_reached(uint8_t head_pos, uint8_t foot_pos) {
    uint8_t active = motion_active_snapshot();
    if ((active & MOTION_POSITION_MASK) == 0) {
        return false;
    }
    /* headup drives head_pos up; headdown drives it down (same for foot). */
    return (head_pos >= BED_POSITION_MAX && (active & MOTION_BIT_HEADUP)) ||
           (head_pos <= BED_POSITION_MIN && (active & MOTION_BIT_HEADDOWN)) ||
           (foot_pos >= BED_POSITION_MAX && (active & MOTION_BIT_FOOTUP)) ||
           (foot_pos <= BED_POSITION_MIN && (active & MOTION_BIT_FOOTDOWN));
}

void motion_force_stop(const char *reason, bool send_stop) {
    uint8_t active;
    portENTER_CRITICAL(&s_motion_lock);
    active = s_motion_active;
    s_motion_active = 0;
    s_motion_timer_running = false;
    portEXIT_CRITICAL(&s_motion_lock);

    if (active == 0) {
        return; /* already stopped; nothing to do */
    }
    ESP_LOGW(TAG, "Motion force-stop (%s)", reason ? reason : "unspecified");
    if (send_stop && s_send_stop != NULL) {
        /* stopmassage only clears the massage latch group, so position
         * motion still needs its own stop frame — send both when needed. */
        if (active & MOTION_MASSAGE_MASK) {
            s_send_stop("stopmassage");
        }
        if (active & MOTION_POSITION_MASK) {
            s_send_stop("stopmotion");
        }
    }
}