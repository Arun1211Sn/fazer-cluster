#include "signals.h"
#include "fzc_protocol.h"

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "signals";

/* Pin map. Both pulse inputs arrive through optocouplers, so they are active
 * low and idle high - the bike side never touches a GPIO directly. */
#define PIN_SPEED      GPIO_NUM_25
#define PIN_TACHO      GPIO_NUM_26
#define PIN_NEUTRAL    GPIO_NUM_32
#define PIN_TURN_L     GPIO_NUM_33
#define PIN_TURN_R     GPIO_NUM_27
#define PIN_HIGHBEAM   GPIO_NUM_14
#define ADC_FUEL_CH    ADC_CHANNEL_6   /* GPIO34 */
/* Bike battery through a resistor divider (e.g. 47k over 10k: x5.7, 15 V -> 2.6 V). */
#define ADC_BATT_CH    ADC_CHANNEL_7   /* GPIO35 */
/* A reading outside this is not a 12 V battery: an unwired pin or a fault. */
#define BATT_MIN_MV    8000
#define BATT_MAX_MV    16500

/* A signal is stale if no edge arrived within this long. Speed gets a generous
 * window because at walking pace the pulses are genuinely far apart; tacho does
 * not, because a running engine always produces edges quickly. */
#define SPEED_STALE_US  1500000
#define TACHO_STALE_US   500000

/* Minimum spacing between accepted edges. The tacho line runs next to the
 * ignition coil and is the dirtiest signal on the bike, so it is debounced
 * harder than a clean Hall output needs. */
#define SPEED_MIN_GAP_US  800
#define TACHO_MIN_GAP_US  400

static volatile uint32_t s_speed_edges;
static volatile uint32_t s_tacho_edges;
static volatile int64_t  s_speed_last_us;
static volatile int64_t  s_tacho_last_us;

static fzc_cal_t s_cal;
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_batt_cali;
static uint16_t s_batt_div_x1000;   /* 0: battery input off */
static int64_t  s_last_sample_us;
static uint32_t s_odo_m;
static double   s_odo_frac_m;
static uint32_t s_sim_m;
static double   s_sim_frac_m;

static void IRAM_ATTR speed_isr(void *arg)
{
    int64_t now = esp_timer_get_time();
    if (now - s_speed_last_us < SPEED_MIN_GAP_US) {
        return;                     /* contact bounce / ringing */
    }
    s_speed_last_us = now;
    s_speed_edges++;
}

static void IRAM_ATTR tacho_isr(void *arg)
{
    int64_t now = esp_timer_get_time();
    if (now - s_tacho_last_us < TACHO_MIN_GAP_US) {
        return;
    }
    s_tacho_last_us = now;
    s_tacho_edges++;
}

static void init_discrete(gpio_num_t pin)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,   /* opto pulls low when the lamp is on */
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
}

void signals_init(const fzc_cal_t *cal)
{
    s_cal = *cal;

    gpio_config_t pulse = {
        .pin_bit_mask = (1ULL << PIN_SPEED) | (1ULL << PIN_TACHO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,     /* opto output is active low */
    };
    gpio_config(&pulse);

    init_discrete(PIN_NEUTRAL);
    init_discrete(PIN_TURN_L);
    init_discrete(PIN_TURN_R);
    init_discrete(PIN_HIGHBEAM);

    gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    gpio_isr_handler_add(PIN_SPEED, speed_isr, NULL);
    gpio_isr_handler_add(PIN_TACHO, tacho_isr, NULL);

    adc_oneshot_unit_init_cfg_t unit = { .unit_id = ADC_UNIT_1 };
    adc_oneshot_new_unit(&unit, &s_adc);
    adc_oneshot_chan_cfg_t ch = {
        .atten = ADC_ATTEN_DB_12,           /* full 0..3.3 V span */
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    adc_oneshot_config_channel(s_adc, ADC_FUEL_CH, &ch);
    adc_oneshot_config_channel(s_adc, ADC_BATT_CH, &ch);
#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cali = {
        .unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_line_fitting(&cali, &s_batt_cali) != ESP_OK) s_batt_cali = NULL;
#endif

    s_last_sample_us = esp_timer_get_time();

    /* Start both pulse inputs already stale. These default to 0, and the
     * staleness test is "now - last < STALE_US", which is trivially true while
     * uptime is still under the stale window - so for the first second and a
     * half after boot both signals claimed to be valid having seen no edge at
     * all. A cluster would have shown a confident 0 km/h in exactly the case
     * the valid bits exist to catch. */
    s_speed_last_us = s_last_sample_us - SPEED_STALE_US - 1;
    s_tacho_last_us = s_last_sample_us - TACHO_STALE_US - 1;

    ESP_LOGI(TAG, "capture up; calibrated=%d sim=%d", s_cal.calibrated, s_cal.sim);
}

void signals_set_cal(const fzc_cal_t *cal)
{
    s_cal = *cal;
}

/* Fuel sender is a resistance; read it as the lower leg of a divider against a
 * known pull-up and interpolate between the empty and full resistances. The
 * curve is not linear in a real tank - the float arm sweeps an arc and the tank
 * is not a prism - so this is a first approximation that the calibration points
 * exist to correct later. */
void signals_set_battery_divider(uint16_t div_x1000)
{
    s_batt_div_x1000 = div_x1000;
}

/* Battery voltage at the terminals: the pin voltage (eFuse-calibrated where the chip has it)
 * times the divider ratio, averaged over a few samples to ride over ignition noise. */
void signals_set_odo(uint32_t odo_m)
{
    s_odo_m = odo_m;
    s_odo_frac_m = 0.0;
}

static uint16_t read_battery_mv(bool *valid)
{
    *valid = false;
    if (s_batt_div_x1000 == 0) return 0;
    int sum_mv = 0, n = 0;
    for (int i = 0; i < 8; i++) {
        int raw = 0, mv = 0;
        if (adc_oneshot_read(s_adc, ADC_BATT_CH, &raw) != ESP_OK) continue;
        if (s_batt_cali) {
            if (adc_cali_raw_to_voltage(s_batt_cali, raw, &mv) != ESP_OK) continue;
        } else {
            mv = raw * 3300 / 4095;
        }
        sum_mv += mv;
        n++;
    }
    if (n == 0) return 0;
    uint32_t mv = (uint32_t)(sum_mv / n) * s_batt_div_x1000 / 1000u;
    *valid = mv >= BATT_MIN_MV && mv <= BATT_MAX_MV;
    return (uint16_t)(mv > 65535u ? 65535u : mv);
}

static uint32_t read_fuel_ml(bool *valid)
{
    int raw = 0;
    if (adc_oneshot_read(s_adc, ADC_FUEL_CH, &raw) != ESP_OK) {
        *valid = false;
        return 0;
    }
    /* An open circuit reads at the rail and a short reads at zero; both mean the
     * sender is not telling us anything rather than that the tank is empty. */
    if (raw < 30 || raw > 4060) {
        *valid = false;
        return 0;
    }
    const float pullup_ohm = 100.0f;
    const float vref_raw = 4095.0f;
    float frac = (float)raw / vref_raw;
    if (frac >= 0.999f) { *valid = false; return 0; }
    float r_sender = pullup_ohm * frac / (1.0f - frac);

    float r_e = (float)s_cal.fuel_r_e, r_f = (float)s_cal.fuel_r_f;
    float level = (r_e - r_sender) / (r_e - r_f);   /* 0 at empty, 1 at full */
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;

    *valid = true;
    return (uint32_t)(level * (float)s_cal.fuel_cap_ml);
}

/* Gear from the engine-speed to road-speed ratio. The FZ16 has no gear sensor,
 * only a neutral switch, so this is an estimate and is reported as one: below
 * walking pace, during clutch slip and mid-shift the ratio is meaningless, and
 * in those cases we say "unknown" rather than name a gear we do not know. */
static uint8_t estimate_gear(float speed_mps, uint16_t rpm, bool neutral, bool *ok)
{
    *ok = false;
    if (neutral) {
        *ok = true;
        return FZC_GEAR_NEUTRAL;
    }
    float kph = speed_mps * 3.6f;
    if (kph < 10.0f || rpm < 800) {
        return FZC_GEAR_UNKNOWN;        /* ratio is noise down here */
    }
    float ratio = (float)rpm / kph;

    uint8_t best = FZC_GEAR_UNKNOWN;
    float best_err = 1e9f;
    for (uint8_t g = 1; g <= 5; g++) {
        if (s_cal.gear_ratio[g] == 0) {
            continue;                   /* not calibrated for this gear */
        }
        float err = fabsf(ratio - (float)s_cal.gear_ratio[g]);
        if (err < best_err) { best_err = err; best = g; }
    }
    /* Reject a match that is not clearly the nearest band; a 15% window keeps
     * mid-shift transients from being reported as a confident gear. */
    if (best != FZC_GEAR_UNKNOWN && best_err < 0.15f * (float)s_cal.gear_ratio[best]) {
        *ok = true;
        return best;
    }
    return FZC_GEAR_UNKNOWN;
}

static void sample_sim(fzc_state_t *out, float dt_s);

void signals_sample(fzc_state_t *out)
{
    int64_t now = esp_timer_get_time();
    float dt_s = (float)(now - s_last_sample_us) / 1e6f;
    s_last_sample_us = now;
    if (dt_s <= 0.0f) dt_s = 0.05f;

    memset(out, 0, sizeof(*out));

    if (s_cal.sim) {
        sample_sim(out, dt_s);
        return;
    }

    uint32_t sp = s_speed_edges; s_speed_edges = 0;
    uint32_t tc = s_tacho_edges; s_tacho_edges = 0;

    bool speed_valid = (now - s_speed_last_us) < SPEED_STALE_US;
    bool tacho_valid = (now - s_tacho_last_us) < TACHO_STALE_US;

    float speed_mps = 0.0f;
    if (speed_valid && s_cal.spd_ppr > 0) {
        float revs = (float)sp / (float)s_cal.spd_ppr;
        float metres = revs * ((float)s_cal.wheel_mm / 1000.0f);
        speed_mps = metres / dt_s;
    }

    uint16_t rpm = 0;
    if (tacho_valid && s_cal.tach_ppr > 0) {
        float revs = (float)tc / (float)s_cal.tach_ppr;
        float r = (revs / dt_s) * 60.0f;
        rpm = (r > 20000.0f) ? 0 : (uint16_t)r;   /* obvious noise, not an engine */
    }

    bool fuel_valid = false;
    uint32_t fuel_ml = read_fuel_ml(&fuel_valid);

    bool neutral  = (gpio_get_level(PIN_NEUTRAL)  == 0);
    bool turn_l   = (gpio_get_level(PIN_TURN_L)   == 0);
    bool turn_r   = (gpio_get_level(PIN_TURN_R)   == 0);
    bool highbeam = (gpio_get_level(PIN_HIGHBEAM) == 0);

    bool gear_ok = false;
    uint8_t gear = estimate_gear(speed_mps, rpm, neutral, &gear_ok);

    /* Integrate distance in a double so the sub-metre remainder is not thrown
     * away every tick; at 20 Hz a float would lose most of a slow ride. */
    s_odo_frac_m += (double)speed_mps * (double)dt_s;
    while (s_odo_frac_m >= 1.0) { s_odo_frac_m -= 1.0; s_odo_m++; }

    out->speed_mps = speed_mps;
    out->rpm = rpm;
    out->fuel_ml = fuel_ml;
    out->odo_m = s_odo_m;
    out->gear = gear;
    out->battery_mv = read_battery_mv(&out->battery_valid);
    out->flags =
        (speed_valid ? FZC_F_SPEED_VALID : 0) |
        (tacho_valid ? FZC_F_TACHO_VALID : 0) |
        (fuel_valid  ? FZC_F_FUEL_VALID  : 0) |
        (neutral     ? FZC_F_NEUTRAL     : 0) |
        (turn_l      ? FZC_F_TURN_LEFT   : 0) |
        (turn_r      ? FZC_F_TURN_RIGHT  : 0) |
        (highbeam    ? FZC_F_HIGH_BEAM   : 0) |
        (gear_ok     ? FZC_F_GEAR_OK     : 0) |
        ((rpm > 500) ? FZC_F_ENGINE_RUNNING : 0) |
        (s_cal.calibrated ? 0 : FZC_F_UNCALIBRATED);
}

/* Bench mode: a plausible ride so the whole chain - wire format, VHAL, cluster -
 * can be exercised with no bike, no sensors and no wiring. Same purpose as
 * can-demo.sh on the Pi 5. */
static void sample_sim(fzc_state_t *out, float dt_s)
{
    static float t, speed, fuel = 12000.0f;
    t += dt_s;

    float target = 60.0f + 40.0f * sinf(t / 11.0f);      /* km/h */
    if (target < 0.0f) target = 0.0f;
    speed += (target - speed) * dt_s * 0.6f;

    uint8_t gear = (speed < 12) ? 1 : (speed < 28) ? 2 : (speed < 45) ? 3
                 : (speed < 70) ? 4 : 5;
    float rpm = 1200.0f + (speed / (float)gear) * 160.0f;

    fuel -= dt_s * 0.35f;
    if (fuel < 0.0f) fuel = 12000.0f;

    /* Simulated distance has its own count: it is shown, never added to the bike's. */
    s_sim_frac_m += (double)(speed / 3.6f) * (double)dt_s;
    while (s_sim_frac_m >= 1.0) { s_sim_frac_m -= 1.0; s_sim_m++; }

    bool blink = fmodf(t, 2.0f) < 1.0f;

    out->speed_mps = speed / 3.6f;
    out->rpm = (uint16_t)rpm;
    out->fuel_ml = (uint32_t)fuel;
    out->odo_m = s_odo_m + s_sim_m;
    out->battery_mv = 14100;            /* engine running: charging voltage */
    out->battery_valid = true;
    out->gear = (speed < 1.0f) ? FZC_GEAR_NEUTRAL : gear;
    out->flags = FZC_F_SPEED_VALID | FZC_F_TACHO_VALID | FZC_F_FUEL_VALID |
                 FZC_F_GEAR_OK | FZC_F_ENGINE_RUNNING | FZC_F_IGNITION |
                 (blink ? FZC_F_TURN_LEFT : 0) |
                 (speed < 1.0f ? FZC_F_NEUTRAL : 0) |
                 FZC_F_HEADLIGHT |
                 (s_cal.calibrated ? 0 : FZC_F_UNCALIBRATED);
}
