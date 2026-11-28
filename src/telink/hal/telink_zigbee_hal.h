#pragma once

#include "hal/zigbee.h"

#pragma pack(push, 1)
#include "tl_common.h"
#include "zb_api.h"
#include "zcl_include.h"
#pragma pack(pop)

// Shared constants
#define MAX_ENDPOINTS         8
#define MAX_IN_CLUSTERS       32
#define MAX_OUT_CLUSTERS      32
#define MAX_ATTRS             128
#ifdef ZB_ED_ROLE
// Seconds (u16). Battery devices: twice a day. An update started from the coordinator does not
// wait for this query: its Image Notify makes the device ask at once.
#define OTA_QUERY_INTERVAL    (12 * 3600)
#else
#define OTA_QUERY_INTERVAL    (15 * 60) // 15 minutes
#endif

// Network module functions (implemented in zigbee_network.c)
void telink_zigbee_hal_network_init(void);
void telink_zigbee_hal_bdb_init(af_simple_descriptor_t *endpoint_descriptor);
void telink_zigbee_network_user_input(void);

// ZCL module functions (implemented in zigbee_zcl.c)
void telink_zigbee_hal_zcl_init(hal_zigbee_endpoint *endpoints,
                                uint8_t endpoints_cnt);
af_simple_descriptor_t *telink_zigbee_hal_zcl_get_descriptors(void);

void telink_gpio_hal_setup_wake_ups();

void telink_gpio_reinit_after_deep_retention();
void telink_gpio_to_pull_for_deep_retention();
void telink_gpio_reinit_interrupts();
