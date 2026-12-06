#include "led.h"
#include <stdbool.h>
#include <sys/time.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/gpio_ll.h"
#include "chronyd_esp.h"
#include "config.h"

static const char *TAG = "led";

// 1PPS on the red LED and on the PPS_OUT_PIN header pin: rising edge on
// each second boundary of the NTP-disciplined clock, ~100 ms pulse, dark/low
// between. Only the rising edge needs accuracy. The generator starts once
// chronyd has updated the clock since boot and finished slewing
// (ces_clock_settled()), whichever screen is open: after a soft reset the
// clock carried on the RTC reads a plausible time at once, with an error
// unknown until chronyd's first update, and an error under 1 s is then
// slewed, not stepped. LED brightness 0 darkens only the LED.
//
// A dedicated task re-derives each pulse from gettimeofday, so no state can
// go stale and any missed wake costs one beat at most. The predecessor - a
// self-re-arming chain of task-dispatch esp_timers - died permanently when
// esp_timer task dispatch stalled (timers stayed armed but never fired,
// which also defeated an is_active-based recovery check).
//
// The header pin's rising edge is set at the esp_timer instant that the
// clock pairing (pps_pair) maps to the boundary. The pairing is re-taken
// PPS_REREAD_LEAD_US before the edge: ESP-IDF's adjtime() slews at 1/64
// (15625 ppm), and chrony's driver (sys_esp32.c) calls it every few
// seconds, so a pairing taken at the coarse wake (~700 us early) could
// misplace the edge by ~11 us while a slew runs. For the same reason the
// coarse wake leads by an extra 1/64 of the sleep (PPS_SLEW_SHIFT).
// Residual error: ~1 us (esp_timer resolution and the pin write). The LED
// goes through LEDC, whose duty latches at the next PWM period, up to
// ~50 us later at 20 kHz.
//
// With PPS_EDGE_LOG (make PPS_EDGE_LOG=1), each edge is logged as
// "edge <unix second> <residual> us": the system clock's reading at the
// edge minus the second. Against a time-interval counter measuring
// header edge minus a reference PPS, the system clock's error (positive =
// fast) is residual - interval. A residual marked "(uncertain)" came from
// a disturbed clock pairing. A beat without a pulse is logged as
// "edge <unix second> skipped, ..." with the reason (late, or a disturbed
// pairing before the edge).

#define PPS_LED_PIN LED_PIN_R

#define PPS_PULSE_MS 100

// Coarse wake leads the boundary by this much; the task spins out the
// remainder, so the edge carries no semaphore wake jitter.
#define PPS_WAKE_EARLY_US 700

// The wake is scheduled on the monotonic clock, but a running slew moves
// the wall clock by up to 1/64 of the sleep relative to it (~14 ms over
// 900 ms). The wake leads by that much more; after a wake more than
// PPS_SPIN_MAX_US early, the task sleeps again for the shorter remainder.
#define PPS_SLEW_SHIFT 6

// The clock pairing is re-taken this far before the edge, bounding the
// slew extrapolation error to under 1 us. Interrupts are masked from just
// after the re-pairing to the edge, so nothing can land between the spin
// exit and the pin write; short enough that a delayed core-1 tick doesn't
// matter.
#define PPS_REREAD_LEAD_US 60

// Post-wake clock reread bounds: spin at most this far to the boundary...
#define PPS_SPIN_MAX_US 5000
// ...and fire at most this far past it. A later edge (a delayed wake, or
// an NTP step during the sleep) would be a wrong reading on a
// time-interval counter, so the beat is skipped instead.
#define PPS_LATE_FIRE_US 300

// The final pairing places the wall-clock reading at the midpoint of two
// monotonic reads, so an interrupt between them misplaces the edge by up
// to half their spread. A pairing wider than this skips the beat; an
// undisturbed one spans a few us.
#define PPS_PAIR_MAX_SPREAD_US 25

// LEDC 8-bit, active-low: duty 256 = always HIGH = LED off.
#define LED_DUTY_OFF 256

static SemaphoreHandle_t  pps_wake_sem;
static esp_timer_handle_t pps_wake_timer;
static volatile uint8_t   pps_brightness;   // user setting; 0 = LED dark
static portMUX_TYPE       pps_spin_lock = portMUX_INITIALIZER_UNLOCKED;

static void set_led_duty(uint32_t duty) {
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
}

static void IRAM_ATTR pps_wake_cb(void *arg) {
    (void)arg;
    BaseType_t hpw = pdFALSE;
    xSemaphoreGiveFromISR(pps_wake_sem, &hpw);
    if (hpw == pdTRUE) esp_timer_isr_dispatch_need_yield();
}

// Sleep until the esp_timer instant `wake`. False on a missed wake; the
// caller recomputes from the clock either way.
static bool pps_sleep_until(int64_t wake) {
    esp_timer_stop(pps_wake_timer);
    xSemaphoreTake(pps_wake_sem, 0);             // drain a stale give
    int64_t sleep_us = wake - esp_timer_get_time();
    // A wake time already reached, or passed during preemption before the
    // start call (ESP_ERR_INVALID_ARG), needs no sleep.
    if (sleep_us <= 0 ||
        esp_timer_start_once_at(pps_wake_timer, (uint64_t)wake) != ESP_OK) {
        return true;
    }
    return xSemaphoreTake(pps_wake_sem,
                          pdMS_TO_TICKS(sleep_us / 1000 + 1000)) == pdTRUE;
}

// Wall-clock microseconds, with the matching esp_timer instant in *mono
// and, if `spread` is not NULL, the time between the two monotonic reads
// (the pairing's uncertainty is half of it). Sandwiching gettimeofday
// between two monotonic reads removes the pairing skew. gettimeofday takes
// a mutex, so this cannot run with interrupts masked.
static int64_t pps_pair(int64_t *mono, int64_t *spread) {
    struct timeval tv;
    int64_t m0 = esp_timer_get_time();
    gettimeofday(&tv, NULL);
    int64_t m1 = esp_timer_get_time();
    *mono = (m0 + m1) / 2;
    if (spread) *spread = m1 - m0;
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

// Spin to the esp_timer instant `edge`, raise the header pin, and return
// the esp_timer instant of the write. In IRAM, with the register written
// directly, so no flash cache miss can delay the edge (noinline keeps it
// out of the flash-resident caller). Called with interrupts masked.
// Returns -1 without raising the pin if `edge` is more than
// PPS_LATE_FIRE_US past: the caller's lateness check runs before the
// masking, so an interrupt or preemption between the two can make the
// edge late.
static int64_t IRAM_ATTR __attribute__((noinline)) pps_fire(int64_t edge) {
    int64_t t0;
    while ((t0 = esp_timer_get_time()) < edge) { }
    if (t0 - edge > PPS_LATE_FIRE_US) return -1;
    gpio_ll_set_level(&GPIO, PPS_OUT_PIN, 1);
    return (t0 + esp_timer_get_time()) / 2;
}

static void pps_task(void *arg) {
    (void)arg;
    for (;;) {
        if (!ces_clock_settled()) {
            gpio_set_level(PPS_OUT_PIN, 0);
            set_led_duty(LED_DUTY_OFF);
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        uint8_t b = pps_brightness;

        int64_t mono;
        int64_t now = pps_pair(&mono, NULL);
        int64_t us_to_boundary = 1000000 - now % 1000000;
        int64_t wake_early = PPS_WAKE_EARLY_US +
                             ((us_to_boundary + (1 << PPS_SLEW_SHIFT) - 1) >> PPS_SLEW_SHIFT);
        if (us_to_boundary > wake_early) {
            if (!pps_sleep_until(mono + us_to_boundary - wake_early)) {
                ESP_LOGW(TAG, "PPS wake missed; rescheduling");
                continue;
            }
            // NTP may have moved the boundary during the sleep
            now = pps_pair(&mono, NULL);
        }

        // The boundary to mark: the next one if it is near, or one just
        // passed (late wake), fired at once. Otherwise the wake came early
        // (slew margin) or the wall clock jumped: start over from the
        // clock.
        int64_t into_second = now % 1000000;
        int64_t target;
        if (into_second >= 1000000 - PPS_SPIN_MAX_US) {
            target = now - into_second + 1000000;
        } else if (into_second < PPS_LATE_FIRE_US) {
            target = now - into_second;
        } else {
            continue;
        }

        // Pre-stage the duty so only the cheap latch trigger remains after
        // the edge.
        if (b) ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1,
                             255 - gamma_correct(b));

        // Pin the edge to the monotonic clock, immune to a wall step
        // mid-spin, and re-pair just before it.
        int64_t edge = mono + (target - now);
        while (esp_timer_get_time() < edge - PPS_REREAD_LEAD_US) { }
        int64_t spread;
        now = pps_pair(&mono, &spread);
        edge = mono + (target - now);
        if (spread > PPS_PAIR_MAX_SPREAD_US) {
#if PPS_EDGE_LOG
            ESP_LOGI(TAG, "edge %lld skipped, pairing spread %lld us",
                     (long long)(target / 1000000), (long long)spread);
#endif
            continue;
        }
        // A step between the pairings moved the boundary; skip rather than
        // spin with interrupts masked or fire far off it.
        if (edge - mono > 2 * PPS_REREAD_LEAD_US ||
            edge - mono < -PPS_LATE_FIRE_US) {
            continue;
        }

        portENTER_CRITICAL(&pps_spin_lock);
        int64_t fired = pps_fire(edge);   // the unlatched edge goes first
        // Re-check the live setting under the critical section (pps_task
        // and led_set_brightness both run on core 1, so this read and the
        // latch are atomic against a mid-pulse zeroing): if the user just
        // zeroed brightness, skip the duty latch so the LED stays dark now
        // instead of relighting for the rest of the pulse.
        if (fired >= 0 && b && pps_brightness) {
            ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
        }
        portEXIT_CRITICAL(&pps_spin_lock);
        if (fired < 0) {
#if PPS_EDGE_LOG
            ESP_LOGI(TAG, "edge %lld skipped, late", (long long)(target / 1000000));
#endif
            continue;
        }

#if PPS_EDGE_LOG
        // The slew extrapolation over the few us back to the edge is
        // negligible. A disturbed pairing is retaken; a residual from one
        // that stays wide is marked.
        for (int i = 0; i < 3; i++) {
            now = pps_pair(&mono, &spread);
            if (spread <= PPS_PAIR_MAX_SPREAD_US) break;
        }
        ESP_LOGI(TAG, "edge %lld %+lld us%s", (long long)(target / 1000000),
                 (long long)(now - (mono - fired) - target),
                 spread > PPS_PAIR_MAX_SPREAD_US ? " (uncertain)" : "");
#else
        (void)fired;
#endif

        // Falling edge needs no precision. Always write OFF, even if
        // brightness changed mid-pulse, so no path leaves the LED latched.
        vTaskDelay(pdMS_TO_TICKS(PPS_PULSE_MS));
        gpio_set_level(PPS_OUT_PIN, 0);
        set_led_duty(LED_DUTY_OFF);
    }
}

void led_init(void) {
    // Green/blue stay plain GPIO, held off. Red is driven by LEDC so we get
    // gamma-corrected PWM brightness while the 1PPS pulse is active.
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << LED_PIN_G) | (1ULL << LED_PIN_B) |
                        (1ULL << PPS_OUT_PIN),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    // Fastest edge into a time-interval counter's input threshold
    gpio_set_drive_capability(PPS_OUT_PIN, GPIO_DRIVE_CAP_3);
    gpio_set_level(LED_PIN_G, 1);
    gpio_set_level(LED_PIN_B, 1);
    gpio_set_level(PPS_OUT_PIN, 0);   // active high, idle low

    // Red on LEDC channel 1; timer 0 is shared with the backlight (see
    // display.c), both running at PWM_FREQUENCY_HZ / 8-bit.
    ledc_channel_config_t ch = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = LEDC_CHANNEL_1,
        .timer_sel  = LEDC_TIMER_0,
        .intr_type  = LEDC_INTR_DISABLE,
        .gpio_num   = PPS_LED_PIN,
        .duty       = LED_DUTY_OFF,
        .hpoint     = 0,
    };
    ledc_channel_config(&ch);

    pps_wake_sem = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(pps_wake_sem ? ESP_OK : ESP_ERR_NO_MEM);

    // ISR dispatch bypasses the esp_timer task (shared with WiFi's timers,
    // and observed to stall), like main.c's display tick.
    const esp_timer_create_args_t wake_args = {
        .callback        = pps_wake_cb,
        .dispatch_method = ESP_TIMER_ISR,
        .name            = "pps_wake",
    };
    ESP_ERROR_CHECK(esp_timer_create(&wake_args, &pps_wake_timer));

    // Core 1 with the UI task, which it must outrank so the pre-boundary
    // spin isn't preempted; core 0 has the WiFi/NTP latency tails.
    BaseType_t ok = xTaskCreatePinnedToCore(pps_task, "pps", 2560, NULL,
                                            10, NULL, 1);
    ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}

void led_set_brightness(uint8_t brightness) {
    pps_brightness = brightness;
    // Immediate response when the user zeros the slider - don't wait up to
    // a pulse width for the task to notice. LED only; the header pin keeps
    // pulsing.
    if (brightness == 0) {
        set_led_duty(LED_DUTY_OFF);
    }
}
