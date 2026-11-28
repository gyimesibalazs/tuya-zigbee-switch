#pragma pack(push, 1)
#include "tl_common.h"
#include "zb_api.h"
#include "zcl_include.h"
#pragma pack(pop)

#include "ota.h"

#include "telink_size_t_hack.h"

#include "hal/tasks.h"
#include "hal/zigbee.h"
#include "telink_zigbee_hal.h"
#include "version_cfg.h"

// Forward definitions
void bdb_init_callback(u8 status, u8 joinedNetwork);
void bdb_commissioning_callback(u8 status, void *arg);
void bdb_identify_callback(u8 endpoint, u16 srcAddr, u16 identifyTime);

void zdo_leave_indication_callback(nlme_leave_ind_t *pLeaveInd);
void zdo_leave_confirmation_callback(nlme_leave_cnf_t *pLeaveCnf);

// Network status tracking
static hal_network_status_change_callback_t network_status_change_callback =
    NULL;
static bool steeringInProgress = 0;

// Telink ZDO callbacks
zdo_appIndCb_t zdo_callbacks = {
    bdb_zdoStartDevCnf,              // start device cnf cb
    NULL,                            // reset cnf cb
    NULL,                            // device announce indication cb
    zdo_leave_indication_callback,   // leave ind cb
    zdo_leave_confirmation_callback, // leave cnf cb
    NULL,                            // nwk update ind cb
    NULL,                            // permit join ind cb
    NULL,                            // nlme sync cnf cb
    NULL,                            // tc join ind cb
    NULL,                            // tc detects that the frame counter is near limit
};

// Telink BDB storage
static bdb_commissionSetting_t bdb_commission_setting = {
    .linkKey.tcLinkKey.keyType = SS_GLOBAL_LINK_KEY,
    .linkKey.tcLinkKey.key     = (u8 *)tcLinkKeyCentralDefault,

    .linkKey.distributeLinkKey.keyType = MASTER_KEY,
    .linkKey.distributeLinkKey.key     = (u8 *)linkKeyDistributedMaster,

    .linkKey.touchLinkKey.keyType = MASTER_KEY,
    .linkKey.touchLinkKey.key     = (u8 *)touchLinkKeyMaster,

    .touchlinkEnable       =                              0,
    .touchlinkChannel      = DEFAULT_CHANNEL,
    .touchlinkLqiThreshold =                           0xA0,
};

static bdb_appCb_t device_bdb_cb = {
    bdb_init_callback,
    bdb_commissioning_callback,
    bdb_identify_callback,
    NULL,
};

#ifdef ZB_ED_ROLE
// Battery devices: joining (factory new) and rejoining (parent lost) are retried at growing
// intervals and given up after the last one, until a button or the encoder is used
// (telink_zigbee_network_user_input). Every attempt scans the channels with the receiver on;
// retrying without a pause while the network was away emptied a coin cell in days.
#define NETWORK_QUICK_TRIES    3 // attempts one after the other before the first pause
static const uint16_t network_retry_delays_s[] = { 60, 300, 900, 3600, 3600, 3600, 3600, 3600 };
#define NETWORK_RETRY_DELAYS \
    (sizeof(network_retry_delays_s) / sizeof(network_retry_delays_s[0]))

static uint8_t       network_attempts = 0;    // since the last success or user input
static bool          network_retry_wait = false; // pausing, or given up
static bool          network_retry_due  = false; // the pause is over: the next attempt may start
static bool          network_rejoin_pending = false;
static volatile bool network_user_input     = false;
static hal_task_t    network_retry_task;

static void network_rejoin(void);

// true: start an attempt now. false: not now; network_retry_task starts the pause or user input
// ends it.
static bool network_retry_take(void) {
    if (network_retry_wait) {
        return false;
    }
    if (network_attempts < NETWORK_QUICK_TRIES || network_retry_due) {
        network_retry_due = false;
        if (network_attempts < 0xff) {
            network_attempts++;
        }
        return true;
    }
    uint8_t pause = network_attempts - NETWORK_QUICK_TRIES;
    network_retry_wait = true;
    if (pause < NETWORK_RETRY_DELAYS) {
        hal_tasks_schedule(&network_retry_task, (uint32_t)network_retry_delays_s[pause] * 1000);
    } else {
        printf("Network: giving up until a button is used\r\n");
    }
    return false;
}

static void network_retry_reset(void) {
    hal_tasks_unschedule(&network_retry_task);
    network_attempts   = 0;
    network_retry_wait = false;
    network_retry_due  = false;
}

static void network_retry_handler(void *arg) {
    if (network_user_input) {
        network_user_input = false;
        network_retry_reset();
    } else {
        network_retry_wait = false;
        network_retry_due  = true;
    }
    // steering is started again by app_task()
    if (network_rejoin_pending) {
        network_rejoin();
    }
}

static void network_rejoin(void) {
    network_rejoin_pending = true;
    if (network_retry_take()) {
        network_rejoin_pending = false;
        zb_rejoinReq(zb_apsChannelMaskGet(), g_bdbAttrs.scanDuration);
    }
}

static void network_on_joined(void) {
    network_rejoin_pending = false;
    network_retry_reset();
}
#else
static void network_rejoin(void) {
    zb_rejoinReqWithBackOff(zb_apsChannelMaskGet(), g_bdbAttrs.scanDuration);
}

static void network_on_joined(void) {
}
#endif

// From the GPIO interrupt: a button or the encoder was used. Ends a pause of the retries.
void telink_zigbee_network_user_input(void) {
#ifdef ZB_ED_ROLE
    if (network_retry_wait && !network_user_input) {
        network_user_input = true;
        hal_tasks_schedule(&network_retry_task, 1);
    }
#endif
}

static void notify_about_network_status_change() {
    if (network_status_change_callback != NULL) {
        network_status_change_callback(hal_zigbee_get_network_status());
    }
}

void zdo_leave_indication_callback(nlme_leave_ind_t *pLeaveInd) {
}

void zdo_leave_confirmation_callback(nlme_leave_cnf_t *pLeaveCnf) {
    notify_about_network_status_change();
}

void bdb_init_callback(u8 status, u8 joinedNetwork) {
    if (status == BDB_INIT_STATUS_SUCCESS) {
        if (joinedNetwork) {
            ota_queryStart(OTA_QUERY_INTERVAL);
      #ifdef ZB_ED_ROLE
            zb_setPollRate(POLL_RATE);
      #endif
        }
    } else {
        if (joinedNetwork) {
            network_rejoin();
        }
    }
    notify_about_network_status_change();
}

void bdb_commissioning_callback(u8 status, void *arg) {
    printf("BDB commissioning callback, status: %d\r\n", status);
    switch (status) {
    case BDB_COMMISSION_STA_SUCCESS:
        network_on_joined();
        ota_queryStart(OTA_QUERY_INTERVAL);
#ifdef ZB_ED_ROLE
        // Need set poll rate manually,
        // to avoid bugs related to no poll task
        // after fast re-connect.
        zb_setPollRate(POLL_RATE);
        printf("Set poll rate to %d\r\n", POLL_RATE);
#endif
        steeringInProgress = 0;
        break;
    case BDB_COMMISSION_STA_IN_PROGRESS:
        break;
    case BDB_COMMISSION_STA_NOT_AA_CAPABLE:
        break;
    case BDB_COMMISSION_STA_NO_NETWORK:
    case BDB_COMMISSION_STA_TCLK_EX_FAILURE:
    case BDB_COMMISSION_STA_TARGET_FAILURE: {
        steeringInProgress = 0;
    } break;
    case BDB_COMMISSION_STA_FORMATION_FAILURE:
        break;
    case BDB_COMMISSION_STA_NO_IDENTIFY_QUERY_RESPONSE:
        break;
    case BDB_COMMISSION_STA_BINDING_TABLE_FULL:
        break;
    case BDB_COMMISSION_STA_NOT_PERMITTED:
        break;
    case BDB_COMMISSION_STA_NO_SCAN_RESPONSE:
    case BDB_COMMISSION_STA_PARENT_LOST:
        network_rejoin();
        break;
    case BDB_COMMISSION_STA_REJOIN_FAILURE:
        if (!zb_isDeviceFactoryNew()) {
            network_rejoin();
        }
        break;
    default:
        break;
    }
    notify_about_network_status_change();
}

void bdb_identify_callback(u8 endpoint, u16 srcAddr, u16 identifyTime) {
    // Not implemented
}

hal_zigbee_network_status_t hal_zigbee_get_network_status(void) {
    if (zb_isDeviceJoinedNwk()) {
        return HAL_ZIGBEE_NETWORK_JOINED;
    }
    if (steeringInProgress) {
        return HAL_ZIGBEE_NETWORK_JOINING;
    }
    return HAL_ZIGBEE_NETWORK_NOT_JOINED;
}

void hal_register_on_network_status_change_callback(
    hal_network_status_change_callback_t callback) {
    network_status_change_callback = callback;
    notify_about_network_status_change();
}

void hal_zigbee_leave_network(void) {
    nlme_leave_req_t leaveReq;

    TL_SETSTRUCTCONTENT(leaveReq, 0);
    leaveReq.removeChildren = 1;
    leaveReq.rejoin         = 0;
    zb_nlmeLeaveReq(&leaveReq);
    notify_about_network_status_change();
}

void hal_zigbee_start_network_steering(void) {
    if (!zb_isDeviceFactoryNew()) {
        // Already part of a network and only out of reach for now: the stack rejoins by itself.
        // For such a device BDB steering does not join anything, it broadcasts
        // Mgmt_Permit_Joining_req and opens the whole network for 180 seconds.
        return;
    }
#ifdef ZB_ED_ROLE
    if (!network_retry_take()) {
        return;
    }
#endif
    printf("Starting network steering\r\n");
    u8 res = bdb_networkSteerStart();
    if (res == 0) {
        steeringInProgress = 1;
    } else {
        printf("Failed to start network steering, status: %d\r\n", res);
    }
}

hal_zigbee_status_t hal_zigbee_send_announce(void) {
    if (zb_zdoSendDevAnnance() != RET_OK) {
        return HAL_ZIGBEE_ERR_SEND_FAILED;
    }
    return HAL_ZIGBEE_OK;
}

/* RF_POWER_INDEX_* of the TLSR8258 in 0.1 dBm, index 0 = strongest */
static const s16 tx_power_table[] = {
    105, 103, 100, 98,   95,   92,   90,   87,   84,   81,
    78,  74,  70,  66,   61,   57,   51,   46,   39,   32,
    30,  28,  26,  24,   20,   17,   15,   12,   9,    6,
    0,   -1,  -10, -14,  -19,  -25,  -30,  -36,  -43,  -50,
    -58, -67, -77, -87,  -99,  -114, -133, -159, -193, -252
};
#define TX_POWER_TABLE_SIZE    (sizeof(tx_power_table) / sizeof(tx_power_table[0]))

static bool radio_started = 0;

void hal_zigbee_set_tx_power(int8_t dbm) {
    s16 want = (s16)dbm * 10;
    u8  idx  = TX_POWER_TABLE_SIZE - 1;

    // weakest level that is not below the request
    while (idx > 0 && tx_power_table[idx] < want) {
        idx--;
    }
    g_zb_txPowerSet = idx; // used whenever the stack sets up the radio
    if (radio_started) {
        rf_setTxPower(idx);
    }
}

void hal_zigbee_set_poll_rate_ms(uint32_t poll_rate_ms) {
    zb_setPollRate(poll_rate_ms);
}

uint32_t hal_zigbee_get_poll_rate_ms(void) {
    return zb_getPollRate();
}

// Internal interface functions

void telink_zigbee_hal_network_init(void) {
#ifdef ZB_ED_ROLE
    network_retry_task.handler = network_retry_handler;
    network_retry_task.arg     = NULL;
    hal_tasks_init(&network_retry_task);
#endif
    zb_init();
    radio_started = 1;
    zb_zdoCbRegister(&zdo_callbacks);
    af_powerDescPowerModeUpdate(POWER_MODE_RECEIVER_COMES_PERIODICALLY);
}

void telink_zigbee_hal_bdb_init(af_simple_descriptor_t *endpoint_descriptor) {
    // BDB init
    // TODO: Support from restore from deep sleep here
    bdb_init(endpoint_descriptor, &bdb_commission_setting, &device_bdb_cb, 1);
}
