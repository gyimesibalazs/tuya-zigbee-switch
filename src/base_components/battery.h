#ifndef _BATTERY_H_
#define _BATTERY_H_

#include "hal/gpio.h"

typedef struct {
    hal_gpio_pin_t pin;
    uint16_t       charge_range;  // value of a full cell (200 = 100 % in ZCL 0.5 % steps)
    uint16_t       filtered_mv;   // last reported voltage, 0 = none yet
} battery_t;

typedef struct {
    uint16_t voltage_mv;
    uint16_t charge;
} battery_status_t;

void battery_init(battery_t *battery);

battery_status_t battery_get_status(battery_t *battery);

#endif // _BATTERY_H_
