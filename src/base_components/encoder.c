#include "encoder.h"
#include <stddef.h>

/*
 * Quadrature decoder. With state = (a << 1) | b one detent in the positive direction is
 *   3 (rest) -> 1 -> 0 -> 2 -> 3,   in the negative direction   3 -> 2 -> 0 -> 1 -> 3.
 * Every valid transition is a quarter step of +1 or -1; anything else (no change, or both lines
 * at once because an edge was missed) counts 0. A bouncing contact goes back and forth between
 * two neighbouring states and adds up to nothing.
 *
 * A detent is counted when the lines are back at rest with at least two quarter steps in one
 * direction: after a missed edge (the first one after a wake-up, typically) the rest of the cycle
 * still tells the direction.
 *
 * encoder_feed() runs inside the GPIO interrupt where the platform offers it
 * (hal_gpio_isr_pair), because the lines of a quickly turned knob change faster than the
 * delayed GPIO callbacks are delivered. It only counts; the application gets the detents from
 * encoder_poll() in the main loop (nothing is scheduled from the interrupt). `produced` is only
 * written by the decoder and `consumed` only by encoder_poll, so no lock is needed.
 */
static const int8_t quarter_step[4][4] = {
    /* from 0 */ { 0, -1, 1, 0 },
    /* from 1 */ { 1, 0, 0, -1 },
    /* from 2 */ { -1, 0, 0, 1 },
    /* from 3 */ { 0, 1, -1, 0 },
};

void encoder_poll(encoder_t *encoder) {
    int8_t detents = (int8_t)(encoder->produced - encoder->consumed);

    if (detents == 0) {
        return;
    }
    encoder->consumed += detents;
    if (encoder->on_step != NULL) {
        encoder->on_step(encoder->callback_param, detents);
    }
}

void encoder_feed(encoder_t *encoder, uint8_t level_a, uint8_t level_b) {
    uint8_t state = (level_a ? 2 : 0) | (level_b ? 1 : 0);

    if (state == encoder->state) {
        return;
    }
    encoder->quarter_steps += quarter_step[encoder->state][state];
    encoder->state          = state;
    if (state == 3) {
        if (encoder->quarter_steps >= 2) {
            encoder->produced++;
        } else if (encoder->quarter_steps <= -2) {
            encoder->produced--;
        }
        encoder->quarter_steps = 0;
    }
}

static uint8_t encoder_isr_feed(void *arg, uint8_t level_a, uint8_t level_b) {
    encoder_t *encoder  = (encoder_t *)arg;
    uint8_t    produced = encoder->produced;

    encoder_feed(encoder, level_a, level_b);
    return encoder->produced != produced;
}

// without interrupt level decoding: the ordinary, delayed GPIO callbacks
static void encoder_gpio_callback(hal_gpio_pin_t pin, void *arg) {
    encoder_t *encoder = (encoder_t *)arg;

    encoder_feed(encoder, hal_gpio_read(encoder->pin_a), hal_gpio_read(encoder->pin_b));
}

void encoder_init(encoder_t *encoder) {
    encoder->state         = 3;
    encoder->quarter_steps = 0;
    encoder->produced      = 0;
    encoder->consumed      = 0;

    if (!hal_gpio_isr_pair(encoder->pin_a, encoder->pin_b, encoder_isr_feed, encoder)) {
        hal_gpio_callback(encoder->pin_a, encoder_gpio_callback, encoder);
        hal_gpio_callback(encoder->pin_b, encoder_gpio_callback, encoder);
    }
}
