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

// A line that stays low this long after the last level change is a contact resting closed (knob
// left between two detents), not a detent in progress: the device may sleep again. Well above the
// time between the edges of one detent, even when turned slowly.
#define PAIR_IDLE_US           1000000
// This many level changes without a completed step, each less than PAIR_IDLE_US after the
// previous one, is a chattering contact: the pair interrupts are switched off for
// PAIR_MUTE_MIN_MS, doubled on every repeat up to PAIR_MUTE_MAX_MS, so that it cannot keep the
// device awake. A quick turn completes a step every 4 level changes.
#define PAIR_CHATTER_CHANGES    48
#define PAIR_MUTE_MIN_MS        2000
#define PAIR_MUTE_MAX_MS        64000

static uint8_t       pair_levels    = 0xff;  // (a << 1) | b as last given to the handler
static volatile u32  pair_change_tick;       // clock_time() of the last level change
static volatile bool pair_change_recent = false;
static uint8_t       pair_changes_without_step = 0;
static bool          pair_muted   = false;
static uint32_t      pair_mute_ms = PAIR_MUTE_MIN_MS;
static hal_task_t    pair_unmute_task;

static void pair_mute(void);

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
        uint8_t levels = (a << 1) | b;
        if (levels != pair_levels) {
            if (!pair_change_recent || clock_time_exceed(pair_change_tick, PAIR_IDLE_US)) {
                pair_changes_without_step = 0;
            }
            pair_levels        = levels;
            pair_change_tick   = clock_time();
            pair_change_recent = true;
            if (pair_handler(pair_arg, a, b)) {
                pair_changes_without_step = 0;
                pair_mute_ms = PAIR_MUTE_MIN_MS;
            } else if (++pair_changes_without_step >= PAIR_CHATTER_CHANGES) {
                pair_mute();
                return;
            }
        }
        if (hal_gpio_read(pair_pin_a) == a && hal_gpio_read(pair_pin_b) == b) {
            break;
        }
    }
}

static void pair_irq_enable(void) {
    drv_gpio_irq_en((u32)pair_pin_a);
    drv_gpio_irq_en((u32)pair_pin_b);
}

static void pair_unmute(void *arg) {
    pair_muted = false;
    u32 r = irq_disable(); // the interrupt of another pin runs pair_update() too
    pair_update();
    irq_restore(r);
    if (!pair_muted) {
        pair_irq_enable();
    }
}

// May run inside the interrupt.
static void pair_mute(void) {
    drv_gpio_irq_dis((u32)pair_pin_a);
    drv_gpio_irq_dis((u32)pair_pin_b);
    pair_muted                = true;
    pair_change_recent        = false;
    pair_changes_without_step = 0;
    hal_tasks_schedule(&pair_unmute_task, pair_mute_ms);
    if (pair_mute_ms < PAIR_MUTE_MAX_MS) {
        pair_mute_ms *= 2;
    }
}

void telink_zigbee_network_user_input(void); // hal/zigbee_network.c

static void gpio_isr_callback(void) {
    if (!pair_muted) {
        pair_update();
    }
    telink_zigbee_network_user_input();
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
    pair_unmute_task.handler = pair_unmute;
    pair_unmute_task.arg     = NULL;
    hal_tasks_init(&pair_unmute_task);
    pair_update();
    if (!pair_muted) {
        pair_irq_enable();
    }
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
    if (pair_handler != NULL && !pair_muted) {
        // same for the pair: read what happened while asleep, arm the edges again
        pair_update();
        if (!pair_muted) {
            pair_irq_enable();
        }
    }
}

// For the main loop: the pair is in the middle of a cycle (a line is away from its rest level and
// changed recently). Sleeping now would cost a wake-up per edge and lose edges. A line that has
// been low for longer than PAIR_IDLE_US does not count: the knob rests with a contact closed, and
// the wake-up on the opposite level (telink_gpio_hal_setup_wake_ups) catches the next change.
bool telink_gpio_pair_active(void) {
    if (pair_handler == NULL || pair_muted ||
        (hal_gpio_read(pair_pin_a) && hal_gpio_read(pair_pin_b))) {
        return false;
    }
    u32  r      = irq_disable();
    bool active = pair_change_recent && !clock_time_exceed(pair_change_tick, PAIR_IDLE_US);
    if (!active) {
        pair_change_recent = false; // also keeps a wrap of clock_time() from reviving it
    }
    irq_restore(r);
    return active;
}

void telink_gpio_hal_setup_wake_ups() {
    if (pair_handler != NULL && !pair_muted) {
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
