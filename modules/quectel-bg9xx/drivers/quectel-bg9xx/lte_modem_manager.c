#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include "quectel-bg9xx.h"
#include "zephyr/drivers/quectel-bg9x-api.h"

LOG_MODULE_REGISTER(modem_sm, LOG_LEVEL_INF);


/**
 * @brief Modem state
 */
typedef enum {

    MODEM_STATE_OFF = 0,
    MODEM_STATE_POWERING_ON,
    MODEM_STATE_INITIALIZING,
    MODEM_STATE_REGISTERING,
    MODEM_STATE_REGISTERED,
    MODEM_STATE_PDP_ACTIVATING,
    MODEM_STATE_PDP_ACTIVE,
    MODEM_STATE_POWERING_OFF,
    MODEM_STATE_ERROR,
    MODEM_STATE_COUNT,

} modem_state_t;

/*
 * Context
*/
typedef struct {

    modem_state_t state;

    bool pdp_requested;

    struct k_timer timer;

    /* Callback */
    modem_event_callback_t event_cb;

} modem_ctx_t;

static modem_ctx_t ctx;

/*===========================================================================*/
/* Event Queue                                                               */
/*===========================================================================*/

K_MSGQ_DEFINE(evt_q, sizeof(modem_ievt_t), 16, 4);

static void post_event(modem_ievt_t evt) {

    if(k_msgq_put(&evt_q, &evt, K_NO_WAIT) != 0) {

        LOG_ERR("Event queue full!");
    }
}

static void timer_handler(struct k_timer *t) {

    post_event(IEVT_TIMEOUT);
}

/*===========================================================================*/
/* State Handlers                                                            */
/*===========================================================================*/

static void on_start(modem_ctx_t *c);
static void on_stop_async(modem_ctx_t *c);
static void on_stop_direct(modem_ctx_t *c);
static void on_powered_off(modem_ctx_t *c);
static void on_rdy(modem_ctx_t *c);
static void on_power_timeout(modem_ctx_t *c);
static void on_setup_ok(modem_ctx_t *c);
static void on_setup_fail(modem_ctx_t *c);
static void on_registered(modem_ctx_t *c);
static void on_reg_searching(modem_ctx_t *c);
static void on_reg_fail(modem_ctx_t *c);
static void on_reg_timeout(modem_ctx_t *c);
static void on_pdp_request(modem_ctx_t *c);
static void on_pdp_ok(modem_ctx_t *c);
static void on_pdp_fail(modem_ctx_t *c);
static void on_pdp_deact(modem_ctx_t *c);
static void on_disconnect(modem_ctx_t *c);

typedef void (*modem_state_handler_t)(modem_ctx_t *c);

/*===========================================================================*/
/* State Table                                                               */
/*===========================================================================*/

typedef struct {

    modem_state_t state;
    modem_ievt_t event;
    modem_state_t next;
    modem_state_handler_t handler;

} modem_state_transition_t;

static const modem_state_transition_t transitions[] = {
    /* OFF state */
    { MODEM_STATE_OFF,           IEVT_START,        MODEM_STATE_POWERING_ON,   on_start },
    { MODEM_STATE_OFF,           IEVT_CONNECT,      MODEM_STATE_POWERING_ON,   on_start },  /* Auto-start */

    /* POWERING_ON state */
    { MODEM_STATE_POWERING_ON,   IEVT_RDY,          MODEM_STATE_INITIALIZING,  on_rdy },
    { MODEM_STATE_POWERING_ON,   IEVT_TIMEOUT,      MODEM_STATE_OFF,           on_power_timeout },
    { MODEM_STATE_POWERING_ON,   IEVT_STOP,         MODEM_STATE_OFF,           on_stop_direct },

    /* SETUP state */
    { MODEM_STATE_INITIALIZING,         IEVT_SETUP_OK,     MODEM_STATE_REGISTERING,   on_setup_ok },
    { MODEM_STATE_INITIALIZING,         IEVT_SETUP_FAIL,   MODEM_STATE_OFF,           on_setup_fail },
    //{ MODEM_STATE_INITIALIZING,         IEVT_TIMEOUT,      MODEM_STATE_OFF,           on_setup_fail },
    { MODEM_STATE_INITIALIZING,         IEVT_STOP,         MODEM_STATE_OFF,           on_stop_direct },

    /* REGISTERING state */
    { MODEM_STATE_REGISTERING,   IEVT_REG_HOME,     MODEM_STATE_REGISTERED,    on_registered },
    { MODEM_STATE_REGISTERING,   IEVT_REG_ROAMING,  MODEM_STATE_REGISTERED,    on_registered },
    { MODEM_STATE_REGISTERING,   IEVT_REG_SEARCHING,MODEM_STATE_REGISTERING,   NULL },  /* Stay, no action */
    { MODEM_STATE_REGISTERING,   IEVT_REG_DENIED,   MODEM_STATE_OFF,           on_reg_fail },
    { MODEM_STATE_REGISTERING,   IEVT_REG_LOST,     MODEM_STATE_REGISTERING,   on_setup_ok },
    { MODEM_STATE_REGISTERING,   IEVT_TIMEOUT,      MODEM_STATE_OFF,           on_reg_timeout },
    { MODEM_STATE_REGISTERING,   IEVT_STOP,         MODEM_STATE_OFF,           on_stop_direct },

    /* REGISTERED state */
    { MODEM_STATE_REGISTERED,    IEVT_CONNECT,      MODEM_STATE_PDP_ACTIVATING,on_pdp_request },
    { MODEM_STATE_REGISTERED,    IEVT_REG_LOST,     MODEM_STATE_REGISTERING,   on_reg_searching },
    { MODEM_STATE_REGISTERED,    IEVT_REG_SEARCHING,MODEM_STATE_REGISTERING,   on_reg_searching },
    { MODEM_STATE_REGISTERED,    IEVT_REG_DENIED,   MODEM_STATE_OFF,           on_reg_fail },
    { MODEM_STATE_REGISTERED,    IEVT_STOP,         MODEM_STATE_POWERING_OFF,  on_stop_async },

    /* PDP_ACTIVATING state */
    { MODEM_STATE_PDP_ACTIVATING,IEVT_PDP_OK,       MODEM_STATE_PDP_ACTIVE,     on_pdp_ok },
    { MODEM_STATE_PDP_ACTIVATING,IEVT_PDP_FAIL,     MODEM_STATE_REGISTERED,    on_pdp_fail },
    { MODEM_STATE_PDP_ACTIVATING,IEVT_TIMEOUT,      MODEM_STATE_REGISTERED,    on_pdp_fail },
    { MODEM_STATE_PDP_ACTIVATING,IEVT_REG_LOST,     MODEM_STATE_REGISTERING,   on_reg_searching },
    { MODEM_STATE_PDP_ACTIVATING,IEVT_STOP,         MODEM_STATE_POWERING_OFF,  on_stop_async },

    /* PDP_ACTIVE state */
    { MODEM_STATE_PDP_ACTIVE,     IEVT_DISCONNECT,   MODEM_STATE_REGISTERED,    on_disconnect },
    { MODEM_STATE_PDP_ACTIVE,     IEVT_PDP_DEACT,    MODEM_STATE_REGISTERED,    on_pdp_deact },
    { MODEM_STATE_PDP_ACTIVE,     IEVT_REG_LOST,     MODEM_STATE_REGISTERING,   on_reg_searching },
    { MODEM_STATE_PDP_ACTIVE,     IEVT_STOP,         MODEM_STATE_POWERING_OFF,  on_stop_async },

    /* POWERING_OFF state */
    { MODEM_STATE_POWERING_OFF,  IEVT_POWERED_DOWN, MODEM_STATE_OFF,           on_powered_off },
    { MODEM_STATE_POWERING_OFF,  IEVT_TIMEOUT,      MODEM_STATE_OFF,           on_powered_off }, 
};

#define TRANSITION_COUNT ARRAY_SIZE(transitions)

/*===========================================================================*/
/* State Names (for logging)                                                 */
/*===========================================================================*/

static const char *state_names[] = {
    [MODEM_STATE_OFF]            = "OFF",
    [MODEM_STATE_POWERING_ON]    = "POWERING_ON",
    [MODEM_STATE_INITIALIZING]   = "INITIALIZING",
    [MODEM_STATE_REGISTERING]    = "REGISTERING",
    [MODEM_STATE_REGISTERED]     = "REGISTERED",
    [MODEM_STATE_PDP_ACTIVATING] = "PDP_ACTIVATING",
    [MODEM_STATE_PDP_ACTIVE]     = "CONNECTED",
    [MODEM_STATE_POWERING_OFF]   = "POWERING_OFF",
};

static const char *event_names[] = {
    [IEVT_START]        = "START",
    [IEVT_STOP]         = "STOP",
    [IEVT_CONNECT]      = "CONNECT",
    [IEVT_DISCONNECT]   = "DISCONNECT",
    [IEVT_TIMEOUT]      = "TIMEOUT",
    [IEVT_RDY]          = "RDY",
    [IEVT_POWERED_DOWN] = "POWERED_DOWN",
    [IEVT_SETUP_OK]     = "SETUP_OK",
    [IEVT_SETUP_FAIL]   = "SETUP_FAIL",
    [IEVT_REG_HOME]     = "REG_HOME",
    [IEVT_REG_ROAMING]  = "REG_ROAMING",
    [IEVT_REG_SEARCHING]= "REG_SEARCHING",
    [IEVT_REG_DENIED]   = "REG_DENIED",
    [IEVT_REG_LOST]     = "REG_LOST",
    [IEVT_PDP_OK]       = "PDP_OK",
    [IEVT_PDP_FAIL]     = "PDP_FAIL",
    [IEVT_PDP_DEACT]    = "PDP_DEACT",
};

/*===========================================================================*/
/* State Machine Core                                                        */
/*===========================================================================*/

static void dispatch_event(modem_evt_t evt) {

    if(ctx.event_cb) {
        ctx.event_cb(evt);
    }
}

static void process_event(modem_ievt_t evt) {

    for (int i = 0; i < TRANSITION_COUNT; i++) {
        if (transitions[i].state == ctx.state &&
            transitions[i].event == evt) {

            modem_state_t old = ctx.state;
            modem_state_t new = transitions[i].next;

            LOG_INF("[%s] --%s--> [%s]",
                    state_names[old],
                    event_names[evt],
                    state_names[new]);
            /* Stop any pending timer on state change */
            if(old != new) {
                k_timer_stop(&ctx.timer);
            }
            /* Execute handler */
            if(transitions[i].handler) {
                transitions[i].handler(&ctx);
            }
            /* Update state */
            ctx.state = new;
            return;
        }
    }

    LOG_WRN("Ignored: %s in state %s", event_names[evt], state_names[ctx.state]);
}

/*===========================================================================*/
/* Handler Implementations                                                   */
/*===========================================================================*/

static void on_start(modem_ctx_t *c) {

    LOG_INF("Starting modem...");
    modem_pin_power_on();
    k_timer_start(&c->timer, MDM_MAX_BOOT_TIME, K_NO_WAIT);
}

/* Modem never made it past bring-up (no PDP/registration to tear down);
 * fall back to the power pin directly rather than waiting on AT commands. */
static void on_stop_direct(modem_ctx_t *c) {

    LOG_INF("Stopping modem (not fully up)...");
    modem_pin_power_off();
    dispatch_event(MODEM_EVT_OFF);
}

/* Modem is registered/connected; ask it to tear down gracefully and wait
 * for NORMAL POWER DOWN (or the timeout) before announcing MODEM_EVT_OFF. */
static void on_stop_async(modem_ctx_t *c) {

    LOG_INF("Stopping modem...");
    if(mdata.pdp_active) {
        modem_cmd_send_sync("AT+QIDEACT=1", K_SECONDS(5));
        mdata.pdp_active = false;
    }

    modem_cmd_send_sync("AT+QPOWD=1", K_SECONDS(5));
    k_timer_start(&c->timer, MDM_POWER_OFF_TIMEOUT, K_NO_WAIT);
}

static void on_powered_off(modem_ctx_t *c) {

    LOG_INF("Modem powered off");
    modem_pin_power_off();
    dispatch_event(MODEM_EVT_OFF);
}

static void on_rdy(modem_ctx_t *c) {

    LOG_INF("Modem ready, running setup...");
    k_timer_stop(&c->timer);
    //k_timer_start(&c->timer, MDM_SETUP_TIMEOUT, K_NO_WAIT);
    k_msleep(5000);
    int ret = modem_run_setup_cmds();
    if(ret < 0) {

        post_event(IEVT_SETUP_FAIL);
        return;
    }
    post_event(IEVT_SETUP_OK);
}

static void on_power_timeout(modem_ctx_t *c) {

    LOG_ERR("Power-on timeout!");
    modem_pin_power_off();
    dispatch_event(MODEM_EVT_ERROR);
}

static void on_setup_ok(modem_ctx_t *c) {

    LOG_INF("Setup complete, checking registration...");
    k_timer_stop(&c->timer);
    k_timer_start(&c->timer, MDM_REGISTRATION_TIMEOUT, K_NO_WAIT);
    
    query_roaming_service_status();
    /* Query initial registration status */
    modem_request_registration_status();
    //dispatch_event(MODEM_EVT_READY);
}

static void on_setup_fail(modem_ctx_t *c) {

    LOG_ERR("Setup failed!");
    modem_pin_power_off();
    dispatch_event(MODEM_EVT_ERROR);
}

static void on_registered(modem_ctx_t *c) {

    LOG_INF("Registered on network");
    k_timer_stop(&c->timer);

    // int ret = quectel_bgxx_enable_roaming_service();
    // if(ret < 0) {
    //
    //     LOG_WRN("Failed to enable roaming service: %d", ret);
    // } else {
    //
    //     LOG_INF("Roaming service enabled");
    // }
    // /* Query operator before PDP activation so it's available once REGISTERED fires */
    // int ret = modem_query_operator();
    // if(ret < 0) {
    //     LOG_WRN("Operator query failed: %d", ret);
    // }
    dispatch_event(MODEM_EVT_REGISTERED);
    run_modem_diagnostics();
    k_msleep(10000);
    /* Auto-connect if requested */
    if(c->pdp_requested) {

        post_event(IEVT_CONNECT);
    }
}

static void on_reg_searching(modem_ctx_t *c) {

    LOG_INF("Network lost, searching...");
    mdata.pdp_active = false;
    memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));
    k_timer_start(&c->timer, MDM_REGISTRATION_TIMEOUT, K_NO_WAIT);
}

static void on_reg_fail(modem_ctx_t *c) {

    LOG_ERR("Registration denied!");
    modem_pin_power_off();
    dispatch_event(MODEM_EVT_ERROR);
}

static void on_reg_timeout(modem_ctx_t *c) {

    LOG_ERR("Registration timeout!");
    modem_pin_power_off();
    dispatch_event(MODEM_EVT_ERROR);
}

static void on_pdp_request(modem_ctx_t *c) {

    LOG_INF("Activating PDP context...");
    k_timer_start(&c->timer, MDM_PDP_TIMEOUT, K_NO_WAIT);
    int ret = modem_cmd_send_sync("AT+QIACT=1", MDM_PDP_TIMEOUT);
    int retry_count = 0;
    while (ret == -EIO && retry_count < MDM_PDP_ACT_RETRY_COUNT) {

        LOG_WRN("PDP activation failed, retry %d", retry_count + 1);
        
        if(modem_get_ceer() < 0) {

            LOG_WRN("CEER command failed");
        }
        // Deactivate first
        modem_cmd_send_sync("AT+QIDEACT=1", MDM_CMD_TIMEOUT);
        k_sleep(K_SECONDS(1));
        // Try again
        ret = modem_cmd_send_sync("AT+QIACT=1", MDM_PDP_TIMEOUT);
        retry_count++;
    }
    if(ret < 0) {

        post_event(IEVT_PDP_FAIL);
        return;
    }

    /* Query context info to confirm activation and pick up the IP */
    ret = modem_query_pdp_context();
    if(ret < 0 || !mdata.pdp_active || strlen(mdata.pdp_ip_address) == 0) {
        LOG_WRN("PDP query failed or no IP assigned (ret=%d)", ret);
        post_event(IEVT_PDP_FAIL);
        return;
    }
    post_event(IEVT_PDP_OK);
}

static void on_pdp_ok(modem_ctx_t *c) {

    LOG_INF("Connected! IP: %s", mdata.pdp_ip_address);
    k_timer_stop(&c->timer);
    dispatch_event(MODEM_EVT_CONNECTED);
}

static void on_pdp_fail(modem_ctx_t *c) {

    LOG_WRN("PDP activation failed");
    k_timer_stop(&c->timer);

    /* Deactivate to clean up */
    modem_cmd_send_sync("AT+QIDEACT=1", K_SECONDS(5));
    mdata.pdp_active = false;
    memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));
    dispatch_event(MODEM_EVT_DISCONNECTED);
}

static void on_pdp_deact(modem_ctx_t *c) {

    LOG_WRN("PDP deactivated by network");
    /* mdata.pdp_active / pdp_ip_address already cleared by the URC handler */
    dispatch_event(MODEM_EVT_DISCONNECTED);
}

static void on_disconnect(modem_ctx_t *c) {

    LOG_INF("Disconnecting...");
    modem_cmd_send_sync("AT+QIDEACT=1", K_SECONDS(5));
    mdata.pdp_active = false;
    memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));
    c->pdp_requested = false;
    dispatch_event(MODEM_EVT_DISCONNECTED);
}

/*===========================================================================*/
/* State Machine Thread                                                      */
/*===========================================================================*/

static void sm_thread(void *p1, void *p2, void *p3) {

    modem_ievt_t evt;
    LOG_INF("Modem state machine started");
    while (1) {
        if (k_msgq_get(&evt_q, &evt, K_FOREVER) == 0) {
            process_event(evt);
        }
    }
}

K_THREAD_DEFINE(modem_sm, 4096, sm_thread, NULL, NULL, NULL, 7, 0, 0);

/*===========================================================================*/
/* Internal Event Bridge (called from core.c URC handlers)                   */
/*===========================================================================*/

void modem_post_internal_event(modem_ievt_t event) {
    post_event(event);
}

/*===========================================================================*/
/* Public API                                                                */
/*===========================================================================*/

static int modem_sm_init(void) {

    memset(&ctx, 0, sizeof(ctx));
    ctx.state = MODEM_STATE_OFF;
    k_timer_init(&ctx.timer, timer_handler, NULL);
    return 0;
}

SYS_INIT(modem_sm_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

int modem_start(void) {

    if(ctx.state != MODEM_STATE_OFF) {
        return -EBUSY;
    }
    post_event(IEVT_START);
    return 0;
}

int modem_connect(void) {

    ctx.pdp_requested = true;
    if(ctx.state == MODEM_STATE_OFF) {
        post_event(IEVT_START);  /* Auto-start */
    } else if (ctx.state == MODEM_STATE_REGISTERED) {
        post_event(IEVT_CONNECT);
    } else if (ctx.state == MODEM_STATE_PDP_ACTIVE) {
        return -EALREADY;
    }
    return 0;
}

int modem_disconnect(void) {

    ctx.pdp_requested = false;
    if(ctx.state != MODEM_STATE_PDP_ACTIVE) {

        return -ENOTCONN;
    }
    post_event(IEVT_DISCONNECT);
    return 0;
}

int modem_stop(void) {

    if(ctx.state == MODEM_STATE_OFF) {

        return -EALREADY;
    }
    ctx.pdp_requested = false;
    post_event(IEVT_STOP);
    return 0;
}

int modem_register_callback(modem_event_callback_t callback) {
    ctx.event_cb = callback;
    return 0;
}

int modem_unregister_callback(void) {

    ctx.event_cb = NULL;
    return 0;
}

modem_state_t modem_get_state(void) {

    return ctx.state;
}

bool modem_is_connected(void) {

    return (ctx.state == MODEM_STATE_PDP_ACTIVE && mdata.pdp_active);
}
