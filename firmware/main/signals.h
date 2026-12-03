/* Sensor capture for the Fazer: two pulse trains, one analogue sender, four
 * discretes. Everything scaling-related is a runtime constant from NVS, because
 * none of it can be known until the bike is instrumented. */
#ifndef SIGNALS_H
#define SIGNALS_H

#include <stdbool.h>
#include <stdint.h>

/* Calibration constants. Defaults are placeholders, not measurements - the
 * UNCALIBRATED flag stays set while any of them is still at its default. */
typedef struct {
    uint16_t spd_ppr;     /* speed sensor pulses per wheel revolution */
    uint16_t wheel_mm;    /* rolling circumference, mm */
    uint16_t tach_ppr;    /* tacho pulses per engine revolution */
    uint16_t fuel_r_e;    /* sender resistance at empty, ohms */
    uint16_t fuel_r_f;    /* sender resistance at full, ohms */
    uint32_t fuel_cap_ml; /* tank capacity, ml */
    uint16_t gear_ratio[6]; /* rpm-per-kph centre per gear; [0] unused */
    bool     calibrated;  /* false while any value is still a default */
    bool     sim;         /* synthesise a ride, for bench work with no bike */
} fzc_cal_t;

typedef struct {
    float    speed_mps;
    uint16_t rpm;
    uint32_t fuel_ml;
    uint32_t odo_m;
    uint8_t  gear;
    uint16_t flags;
    uint16_t battery_mv;    /* bike battery, millivolts; valid only with battery_valid */
    bool     battery_valid;
} fzc_state_t;

void signals_init(const fzc_cal_t *cal);
void signals_set_cal(const fzc_cal_t *cal);
/* Battery divider ratio x1000 (e.g. 5700 for 47k over 10k); 0 leaves the battery input off,
 * so an unwired, floating pin never reads as a voltage. */
void signals_set_battery_divider(uint16_t div_x1000);

/* The distance count to continue from (the one kept in flash), metres. Call before sampling. */
void signals_set_odo(uint32_t odo_m);

/* Recompute from the edge counters. Call at the publish rate; it integrates
 * distance using the interval since the previous call. */
void signals_sample(fzc_state_t *out);

#endif /* SIGNALS_H */
