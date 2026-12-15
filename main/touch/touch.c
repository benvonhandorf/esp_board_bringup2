/*
 * Capacitive touch pad bring-up: `touch watch <pads> [seconds]`.
 *
 * Pads are given and reported as GPIO numbers, consistent with every other
 * command in this project. The channel behind a GPIO comes from IDF's own
 * touch_sensor_channel_io_map[] (hal/touch_sensor_periph.h), which every chip
 * with a touch sensor provides: channel N is GPIO N on the S2/S3, but GPIO 6+N
 * on the S31, so nothing here may assume the two are equal.
 *
 * There is no hardware touch peripheral on the ESP32-C3, this project's
 * default target, so the real implementation below only builds for chips
 * with touch sensor hardware version 2 or later; anything else gets a stub
 * that refuses with an explanation, the same shape as `cmd_sd_mmc` refuses on
 * chips with no SD host (main/sd/sd.c).
 */
#include "app_bringup.h"
#include "touch.h"

#include "soc/soc_caps.h"
#include "hal/touch_sensor_periph.h"

#if SOC_TOUCH_SENSOR_SUPPORTED && SOC_TOUCH_SENSOR_VERSION >= 2

#include "driver/touch_sens.h"

#include <inttypes.h>
#include <math.h>

#define MAX_PADS (SOC_TOUCH_MAX_CHAN_ID - SOC_TOUCH_MIN_CHAN_ID + 1)

#define DEFAULT_WATCH_SECONDS 15.0
#define MAX_WATCH_SECONDS     120.0
#define TICK_SECONDS          0.2
#define CAL_SECONDS           1.0

/*
 * How many calibration-noise widths a delta must clear to be reported as a
 * touch -- the same shape of "reject anything within the observed noise"
 * guard that `nau7802 calibrate` uses
 * (nau7802_scale.c in the nau7802 component).
 */
#define SIGNIFICANCE_MARGIN 6.0

typedef struct {
    int pin;  /* GPIO number, as the user gave it */
    int chan; /* touch channel behind it, from touch_sensor_channel_io_map[] */
    touch_channel_handle_t handle;
    double baseline;
    double noise;      /* peak |sample - baseline| observed during calibration */
    double peak_delta; /* peak |sample - baseline| observed during the watch */
} pad_t;

/* The touch channel on a GPIO, or -1 if the pin has none. */
static int channel_of_gpio(int gpio)
{
    for (int c = SOC_TOUCH_MIN_CHAN_ID; c <= SOC_TOUCH_MAX_CHAN_ID; c++) {
        if (touch_sensor_channel_io_map[c] == gpio) {
            return c;
        }
    }
    return -1;
}

/* "1,2,3": every touch-capable GPIO on this chip, for the messages. */
static const char *pad_list(char *buf, size_t size)
{
    size_t n = 0;
    buf[0] = '\0';
    for (int c = SOC_TOUCH_MIN_CHAN_ID; c <= SOC_TOUCH_MAX_CHAN_ID && n < size; c++) {
        int gpio = touch_sensor_channel_io_map[c];
        if (gpio >= 0) {
            n += snprintf(buf + n, size - n, "%s%d", n ? "," : "", gpio);
        }
    }
    return buf;
}

/* Drop anything out of range or repeated, saying which and why rather than
 * silently testing a smaller set than was asked for. Mirrors the pin
 * filtering in cmd_gpio_short (main/gpio/gpio.c). */
static int validate_pads(const int *requested, int requested_count, pad_t *pads)
{
    int count = 0;
    for (int i = 0; i < requested_count; i++) {
        bool duplicate = false;
        for (int j = 0; j < count; j++) {
            duplicate = duplicate || (pads[j].pin == requested[i]);
        }

        if (duplicate) {
            STRRES_PRINTF(STR_TOUCH_SKIP_DUPLICATE, requested[i]);
        } else if (channel_of_gpio(requested[i]) < 0) {
            char list[96];
            STRRES_PRINTF(STR_TOUCH_SKIP_NOT_TOUCH, requested[i], pad_list(list, sizeof(list)));
        } else {
            pads[count].pin = requested[i];
            pads[count].chan = channel_of_gpio(requested[i]);
            pads[count].handle = NULL;
            pads[count].baseline = 0.0;
            pads[count].noise = 0.0;
            pads[count].peak_delta = 0.0;
            count++;
        }
    }
    return count;
}

static esp_err_t read_smooth(touch_channel_handle_t handle, uint32_t *out)
{
    return touch_channel_read_data(handle, TOUCH_CHAN_DATA_TYPE_SMOOTH, out);
}

/* Average `ticks` smooth samples of every pad, TICK_SECONDS apart. */
static void sample_all(pad_t *pads, int count, int ticks, bool track_noise)
{
    for (int t = 0; t < ticks; t++) {
        for (int i = 0; i < count; i++) {
            uint32_t value = 0;
            if (read_smooth(pads[i].handle, &value) != ESP_OK) {
                continue;
            }
            if (track_noise) {
                double deviation = fabs((double)value - pads[i].baseline);
                if (deviation > pads[i].noise) {
                    pads[i].noise = deviation;
                }
            } else {
                pads[i].baseline += (double)value;
            }
        }
        vTaskDelay(pdMS_TO_TICKS((int)(TICK_SECONDS * 1000)));
    }
}

int cmd_touch_watch(int argc, char **argv)
{
    if (argc < 2) {
        STRRES_PRINTF(STR_TOUCH_USAGE_WATCH);
        char list[96];
        STRRES_PRINTF(STR_TOUCH_USAGE_WATCH_PADS, pad_list(list, sizeof(list)));
        return -1;
    }

    int *requested = NULL;
    int requested_count = 0;
    if (cli_parse_pin_list(argv[1], &requested, &requested_count) < 0) {
        STRRES_ERROR(STR_TOUCH_PIN_SPEC_INVALID, argv[1]);
        return -1;
    }

    pad_t pads[MAX_PADS];
    int count = validate_pads(requested, requested_count, pads);
    free(requested);

    if (count == 0) {
        STRRES_ERROR(STR_TOUCH_NO_VALID_PINS);
        return -1;
    }

    double seconds = DEFAULT_WATCH_SECONDS;
    if (argc > 2) {
        if (argc > 3) {
            STRRES_ERROR(STR_TOUCH_UNEXPECTED_ARGUMENT, argv[3]);
            return -1;
        }
        if (cli_parse_double_arg(argv[2], &seconds) < 0 || seconds <= 0.0 ||
            seconds > MAX_WATCH_SECONDS) {
            STRRES_ERROR(STR_TOUCH_DURATION_RANGE, MAX_WATCH_SECONDS);
            return -1;
        }
    }

    /* Defaults taken from ESP-IDF's touch_sens_basic example: 500 charge
     * cycles per sample, 0.5-2.2 V charge window, self-bias. This driver has
     * no way to know a board's pad geometry ahead of time, so it uses the
     * same starting point Espressif ships rather than inventing one. */
#if SOC_TOUCH_SENSOR_VERSION == 3
    /* Hardware version 3 (ESP32-S31): one sample configuration, the example's
     * divider and drive settings (div_num 1, coarse 1, fine 1). */
    touch_sensor_sample_config_t sample_cfg = TOUCH_SENSOR_V3_DEFAULT_SAMPLE_CONFIG(1, 1, 1);
#else
    touch_sensor_sample_config_t sample_cfg = TOUCH_SENSOR_V2_DEFAULT_SAMPLE_CONFIG(
        500, TOUCH_VOLT_LIM_L_0V5, TOUCH_VOLT_LIM_H_2V2);
#endif
    touch_sensor_config_t sens_cfg = TOUCH_SENSOR_DEFAULT_BASIC_CONFIG(1, &sample_cfg);

    touch_sensor_handle_t sens = NULL;
    esp_err_t err = touch_sensor_new_controller(&sens_cfg, &sens);
    if (err != ESP_OK) {
        STRRES_ERROR(STR_TOUCH_CONTROLLER_CREATE_FAILED, esp_err_to_name(err));
        return -1;
    }

    /*
     * The hardware active_thresh is left effectively disabled, set to the
     * highest value the field accepts: significance is judged in software
     * below, against a baseline and noise figure measured from these
     * specific pads on this specific board, rather than a single threshold
     * guessed ahead of time. On hardware version 2 (S2/S3, the only chips
     * this branch builds for) that field is 22 bits wide -- UINT32_MAX
     * overflows it and touch_sensor_new_channel() rejects every channel with
     * ESP_ERR_INVALID_ARG, regardless of which pin was requested. On
     * version 3 (S31) the field is 16 bits wide, and there is no charge speed
     * or initial voltage per channel.
     */
#if SOC_TOUCH_SENSOR_VERSION == 3
    touch_channel_config_t chan_cfg = {
        .active_thresh = {0xFFFF},
    };
#else
    touch_channel_config_t chan_cfg = {
        .active_thresh = {0x3FFFFF},
        .charge_speed = TOUCH_CHARGE_SPEED_7,
        .init_charge_volt = TOUCH_INIT_CHARGE_VOLT_DEFAULT,
    };
#endif

    int ret = -1;
    bool scanning = false;

    for (int i = 0; i < count; i++) {
        err = touch_sensor_new_channel(sens, pads[i].chan, &chan_cfg, &pads[i].handle);
        if (err != ESP_OK) {
            STRRES_ERROR(STR_TOUCH_CHANNEL_ALLOC_FAILED,
                         pads[i].pin, esp_err_to_name(err));
            goto cleanup;
        }
    }

    touch_sensor_filter_config_t filter_cfg = TOUCH_SENSOR_DEFAULT_FILTER_CONFIG();
    if (touch_sensor_config_filter(sens, &filter_cfg) != ESP_OK) {
        STRRES_ERROR(STR_TOUCH_FILTER_CONFIG_FAILED);
        goto cleanup;
    }

    if (touch_sensor_enable(sens) != ESP_OK) {
        STRRES_ERROR(STR_TOUCH_ENABLE_FAILED);
        goto cleanup;
    }
    if (touch_sensor_start_continuous_scanning(sens) != ESP_OK) {
        STRRES_ERROR(STR_TOUCH_SCAN_START_FAILED);
        touch_sensor_disable(sens);
        goto cleanup;
    }
    scanning = true;

    STRRES_PRINTF(STR_TOUCH_CALIBRATING,
                  count, count == 1 ? "" : "s");
    /* Let the hardware's own benchmark filter settle before trusting it. */
    vTaskDelay(pdMS_TO_TICKS(300));

    int cal_ticks = (int)(CAL_SECONDS / TICK_SECONDS);
    sample_all(pads, count, cal_ticks, false);
    for (int i = 0; i < count; i++) {
        pads[i].baseline /= cal_ticks;
    }
    sample_all(pads, count, cal_ticks, true);

    STRRES_PRINTF(STR_TOUCH_BASELINE_HEADER);
    for (int i = 0; i < count; i++) {
        diag_printf("  GPIO%-2d %6.0f (+/-%.0f)", pads[i].pin, pads[i].baseline,
                  pads[i].noise);
    }
    STRRES_PRINTF(STR_TOUCH_WATCHING, seconds);

    int ticks = (int)(seconds / TICK_SECONDS);
    for (int t = 0; t < ticks; t++) {
        diag_printf("%6.1fs", t * TICK_SECONDS);
        for (int i = 0; i < count; i++) {
            uint32_t value = 0;
            if (read_smooth(pads[i].handle, &value) != ESP_OK) {
                diag_printf("  GPIO%-2d    ERR      ", pads[i].pin);
                continue;
            }
            double delta = (double)value - pads[i].baseline;
            double magnitude = fabs(delta);
            double threshold = SIGNIFICANCE_MARGIN * (pads[i].noise + 1.0);
            if (magnitude > pads[i].peak_delta) {
                pads[i].peak_delta = magnitude;
            }
            diag_printf("  GPIO%-2d %6" PRIu32 " (%+6.0f)%s", pads[i].pin, value, delta,
                      magnitude > threshold ? " TOUCH" : "      ");
        }
        diag_printf("\n");
        vTaskDelay(pdMS_TO_TICKS((int)(TICK_SECONDS * 1000)));
    }

    STRRES_PRINTF(STR_TOUCH_PEAK_HEADER);
    for (int i = 0; i < count; i++) {
        STRRES_PRINTF(STR_TOUCH_PEAK_ROW,
                      pads[i].pin, pads[i].peak_delta,
                      pads[i].noise > 0.0 ? pads[i].peak_delta / pads[i].noise : 0.0);
    }

    ret = 0;

cleanup:
    if (scanning) {
        touch_sensor_stop_continuous_scanning(sens);
        touch_sensor_disable(sens);
    }
    for (int i = 0; i < count; i++) {
        if (pads[i].handle) {
            touch_sensor_del_channel(pads[i].handle);
        }
    }
    touch_sensor_del_controller(sens);
    return ret;
}

#else /* !(SOC_TOUCH_SENSOR_SUPPORTED && SOC_TOUCH_SENSOR_VERSION >= 2) */

int cmd_touch_watch(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    STRRES_ERROR(STR_TOUCH_NO_TOUCH_PERIPHERAL, CONFIG_IDF_TARGET);
    return -1;
}

#endif
