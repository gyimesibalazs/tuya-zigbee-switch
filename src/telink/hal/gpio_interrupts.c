#pragma pack(push, 1)
#include "tl_common.h"
#pragma pack(pop)

#include "hal/gpio.h"
#include "hal/tasks.h"
#include <stdint.h>
#include <string.h>

// Maximum number of GPIO interrupts we can handle
#define MAX_GPIO_CALLBACKS    16
#define MAX_REARM_TRIES       50

static inline uint32_t pin_to_mask(hal_gpio_pin_t pin) {
    uint32_t pin_one_hot = (pin & 0xFF);
    uint32_t port        = (pin >> 8) & 0x07;

    return(pin_one_hot << (port * 8));
}

typedef struct {
    hal_gpio_pin_t  gpio_pin;
    gpio_callback_t callback;
    void *          arg;
} gpio_callback_info_t;

static gpio_callback_info_t gpio_callbacks[MAX_GPIO_CALLBACKS];
static hal_task_t           gpio_dispatch_task;

static void disable_all_gpio_irqs() {
    for (gpio_callback_info_t *info = gpio_callbacks;
         info < gpio_callbacks + MAX_GPIO_CALLBACKS; info++) {
        if (info->gpio_pin != HAL_INVALID_PIN) {
            drv_gpio_irq_dis((u32)info->gpio_pin);
        }
    }
}

static void enable_all_gpio_irqs() {
    for (gpio_callback_info_t *info = gpio_callbacks;
         info < gpio_callbacks + MAX_GPIO_CALLBACKS; info++) {
        if (info->gpio_pin != HAL_INVALID_PIN) {
            drv_gpio_irq_en((u32)info->gpio_pin);
        }
    }
}

static void ensure_valid_edges() {
    uint32_t current_state = 0;
    uint32_t prev_state    = 0;
    uint32_t used_pin_mask = 0;

    for (gpio_callback_info_t *info = gpio_callbacks;
         info < gpio_callbacks + MAX_GPIO_CALLBACKS; info++) {
        if (info->gpio_pin != HAL_INVALID_PIN) {
            used_pin_mask |= pin_to_mask(info->gpio_pin);
        }
    }
    drv_gpio_read_all((uint8_t *)&current_state);
    current_state &= used_pin_mask;
    uint8_t tries = 0;
    do {
        prev_state = current_state;
        for (gpio_callback_info_t *info = gpio_callbacks;
             info < gpio_callbacks + MAX_GPIO_CALLBACKS; info++) {
            if (info->gpio_pin == HAL_INVALID_PIN) {
                continue;
            }
            drv_gpio_irq_set((u32)info->gpio_pin,
                             (current_state & pin_to_mask(info->gpio_pin))
                           ? GPIO_FALLING_EDGE
                           : GPIO_RISING_EDGE);
        }
        drv_gpio_read_all((uint8_t *)&current_state);
        current_state &= used_pin_mask;
        tries++;
    } while (current_state != prev_state && tries < MAX_REARM_TRIES);
}

static void gpio_dispatch_handler(void *arg) {
    ensure_valid_edges();
    enable_all_gpio_irqs();

    for (gpio_callback_info_t *info = gpio_callbacks;
         info < gpio_callbacks + MAX_GPIO_CALLBACKS; info++) {
        if (info->gpio_pin == HAL_INVALID_PIN) {
            continue;
        }
        info->callback(info->gpio_pin, info->arg);
    }
}

static u8 pause = 3;

// A pair of pins decoded inside the interrupt (hal_gpio_isr_pair)
#define PAIR_REARM_TRIES    8

static hal_gpio_pin_t  pair_pin_a   = HAL_INVALID_PIN;
static hal_gpio_pin_t  pair_pin_b   = HAL_INVALID_PIN;
static gpio_pair_isr_t pair_handler = NULL;
static void *          pair_arg     = NULL;

// Report the levels and arm each pin for its next edge. The interrupt is edge triggered with one
// polarity per pin, so it is set to the opposite of the level just read; if a line changed while
// this was done, do it again.
static void pair_update(void) {
    if (pair_handler == NULL) {
        return;
    }
    for (uint8_t i = 0; i < PAIR_REARM_TRIES; i++) {
        uint8_t a = hal_gpio_read(pair_pin_a);
        uint8_t b = hal_gpio_read(pair_pin_b);

        drv_gpio_irq_set((u32)pair_pin_a, a ? GPIO_FALLING_EDGE : GPIO_RISING_EDGE);
        drv_gpio_irq_set((u32)pair_pin_b, b ? GPIO_FALLING_EDGE : GPIO_RISING_EDGE);
        pair_handler(pair_arg, a, b);
        if (hal_gpio_read(pair_pin_a) == a && hal_gpio_read(pair_pin_b) == b) {
            break;
        }
    }
}

static void gpio_isr_callback(void) {
    pair_update();
    // Schedule with small delay, and disable further IRQs until dispatched
    // So that constantly bouncing pins don't flood the system with interrupts
    hal_tasks_schedule(&gpio_dispatch_task, pause);
    pause = (pause * 3) % 7; // Avoid constant delay to reduce chance of
                             // repeated collisions if bounces are periodic
                             // e.g. AC mains hum
    disable_all_gpio_irqs();
}

static void gpio_dispatch_init(void) {
    if (gpio_dispatch_task.handler == NULL) {
        gpio_dispatch_task.handler = gpio_dispatch_handler;
        gpio_dispatch_task.arg     = NULL;
        hal_tasks_init(&gpio_dispatch_task);
        for (int i = 0; i < MAX_GPIO_CALLBACKS; ++i) {
            gpio_callbacks[i].gpio_pin = HAL_INVALID_PIN;
            gpio_callbacks[i].callback = NULL;
            gpio_callbacks[i].arg      = NULL;
        }
    }
}

static bool is_isr_initialized = false;

static void init_isr() {
    if (is_isr_initialized) {
        return;
    }
    // PIN and EDGE doesn't matter here, SDK selects callbacks only
    // by mode
    int result = drv_gpio_irq_config(GPIO_IRQ_MODE, 0, 0, gpio_isr_callback);
    if (result != 0) {
        printf("Failed to configure GPIO interrupt: %d\r\n", result);
    } else {
        is_isr_initialized = true;
    }
}

void hal_gpio_callback(hal_gpio_pin_t gpio_pin, gpio_callback_t callback,
                       void *arg) {
    gpio_dispatch_init();
    init_isr();

    gpio_callback_info_t *slot = NULL;

    for (gpio_callback_info_t *info = gpio_callbacks;
         info < gpio_callbacks + MAX_GPIO_CALLBACKS; info++) {
        if (info->gpio_pin == HAL_INVALID_PIN || info->gpio_pin == gpio_pin) {
            slot = info;
            break;
        }
    }

    if (slot == NULL) {
        return;
    }

    slot->gpio_pin = gpio_pin;
    slot->callback = callback;
    slot->arg      = arg;

    ensure_valid_edges();

    drv_gpio_irq_en((u32)gpio_pin);
}

uint8_t hal_gpio_isr_pair(hal_gpio_pin_t pin_a, hal_gpio_pin_t pin_b,
                          gpio_pair_isr_t handler, void *arg) {
    gpio_dispatch_init();
    init_isr();

    pair_pin_a   = pin_a;
    pair_pin_b   = pin_b;
    pair_arg     = arg;
    pair_handler = handler;
    pair_update();
    drv_gpio_irq_en((u32)pin_a);
    drv_gpio_irq_en((u32)pin_b);
    return 1;
}

void hal_gpio_unreg_callback(hal_gpio_pin_t gpio_pin) {
    for (uint8_t i = 0; i < MAX_GPIO_CALLBACKS; i++) {
        if (gpio_callbacks[i].gpio_pin == gpio_pin) {
            drv_gpio_irq_dis((u32)gpio_pin);

            gpio_callbacks[i].gpio_pin = HAL_INVALID_PIN;

            break;
        }
    }
}

void telink_gpio_reinit_interrupts(void) {
    // Reset ISR flag so it gets reconfigured (SFRs lost during deep retention)
    is_isr_initialized = false;
    init_isr();
    gpio_dispatch_handler(NULL); // Trigger all, as we may slept through gpio change
    if (pair_handler != NULL) {
        // same for the pair: read what happened while asleep, arm the edges again
        pair_update();
        drv_gpio_irq_en((u32)pair_pin_a);
        drv_gpio_irq_en((u32)pair_pin_b);
    }
}

// For the main loop: the pair is in the middle of a cycle (a line is away from its rest level).
// Sleeping now would cost a wake-up per edge and lose edges.
bool telink_gpio_pair_active(void) {
    return pair_handler != NULL &&
           (!hal_gpio_read(pair_pin_a) || !hal_gpio_read(pair_pin_b));
}

void telink_gpio_hal_setup_wake_ups() {
    if (pair_handler != NULL) {
        cpu_set_gpio_wakeup(pair_pin_a, hal_gpio_read(pair_pin_a) ? 0 : 1, 1);
        cpu_set_gpio_wakeup(pair_pin_b, hal_gpio_read(pair_pin_b) ? 0 : 1, 1);
    }
    for (gpio_callback_info_t *info = gpio_callbacks;
         info < gpio_callbacks + MAX_GPIO_CALLBACKS; info++) {
        if (info->gpio_pin == HAL_INVALID_PIN) {
            continue;
        }
        cpu_set_gpio_wakeup(info->gpio_pin, (hal_gpio_read(info->gpio_pin)) ? 0 : 1,
                            1);
    }
}
