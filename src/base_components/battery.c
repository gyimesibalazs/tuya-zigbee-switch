#include "battery.h"
#include "hal/adc.h"

#define BATTERY_SAMPLES    8

/* Remaining capacity of a lithium coin cell (CR2032, CR2430, ...) by its voltage under the light
 * load of a sleeping device: about 2.9 - 3.0 V for most of its life, then a fast drop. A straight
 * line from 2.0 to 3.0 V read 60 - 90 % for a cell with most of its capacity used, and every
 * 30 mV of noise moved it by 3 %. Same points as the "3V_2100" curve of
 * zigbee-herdsman-converters. */
typedef struct {
    uint16_t voltage_mv;
    uint8_t  percent;
} battery_curve_point_t;

static const battery_curve_point_t coin_cell_curve[] = {
    { 2100,   0 },
    { 2440,   6 },
    { 2740,  18 },
    { 2900,  42 },
    { 3000, 100 },
};
#define COIN_CELL_CURVE_POINTS    (sizeof(coin_cell_curve) / sizeof(coin_cell_curve[0]))

void battery_init(battery_t *battery) {
    hal_adc_init(HAL_ADC_INPUT_VBAT, battery->pin);
    if (battery->charge_range == 0) {
        battery->charge_range = 200;
    }
    battery->filtered_mv = 0;
}

static uint16_t battery_charge(battery_t *battery, uint16_t voltage_mv) {
    const battery_curve_point_t *hi = coin_cell_curve;

    if (voltage_mv <= hi->voltage_mv) {
        return 0;
    }
    for (uint8_t i = 1; i < COIN_CELL_CURVE_POINTS; i++) {
        const battery_curve_point_t *lo = &coin_cell_curve[i - 1];
        hi = &coin_cell_curve[i];
        if (voltage_mv < hi->voltage_mv) {
            uint32_t percent_x100 = (uint32_t)lo->percent * 100 +
                                    (uint32_t)(hi->percent - lo->percent) * 100 *
                                    (voltage_mv - lo->voltage_mv) /
                                    (hi->voltage_mv - lo->voltage_mv);
            return percent_x100 * battery->charge_range / 10000;
        }
    }
    return battery->charge_range;
}

battery_status_t battery_get_status(battery_t *battery) {
    uint32_t sum = 0;

    for (uint8_t i = 0; i < BATTERY_SAMPLES; i++) {
        sum += hal_adc_read_mv();
    }
    uint16_t voltage_mv = sum / BATTERY_SAMPLES;

    // A coin cell sags under the radio and recovers in milliseconds to seconds, so a reading
    // taken near a transmission is too low. Follow a lower voltage half way per reading, a
    // higher one (recovery, new cell) at once.
    if (battery->filtered_mv != 0 && voltage_mv < battery->filtered_mv) {
        voltage_mv = battery->filtered_mv - (battery->filtered_mv - voltage_mv + 1) / 2;
    }
    battery->filtered_mv = voltage_mv;

    battery_status_t status = {
        .voltage_mv = voltage_mv,
        .charge     = battery_charge(battery, voltage_mv),
    };
    return status;
}
