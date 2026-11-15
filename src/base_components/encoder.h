#ifndef _ENCODER_H_
#define _ENCODER_H_

#include "hal/gpio.h"
#include <stdint.h>

/* Rotary encoder with two contacts (quadrature) and one full cycle per detent:
 * both lines rest high, the line that goes low first tells the direction. */

typedef void (*encoder_callback_t)(void *param, int8_t detents);

typedef struct {
    hal_gpio_pin_t     pin_a;          // falls first when turned in the positive direction
    hal_gpio_pin_t     pin_b;
    encoder_callback_t on_step;        // called with the detents since the last call, signed
    void *             callback_param;

    // decoder, fed on every edge (inside the interrupt where the platform can do it)
    uint8_t          state;            // (a << 1) | b
    int8_t           quarter_steps;    // since the lines were last at rest
    volatile uint8_t produced;         // detents counted, written by the decoder only
    uint8_t          consumed;         // detents delivered, written by encoder_poll only
} encoder_t;

void encoder_init(encoder_t *encoder);

/* Hand the detents counted since the last call to on_step. Call from the main loop. */
void encoder_poll(encoder_t *encoder);

/* Give the decoder the current levels of the two lines. May be called from an interrupt. */
void encoder_feed(encoder_t *encoder, uint8_t level_a, uint8_t level_b);

#endif
