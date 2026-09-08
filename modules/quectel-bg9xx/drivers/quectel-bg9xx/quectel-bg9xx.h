/*
 * Copyright (c) 2020 Analog Life LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef QUECTEL_BG9X_H
#define QUECTEL_BG9X_H

#include <zephyr/kernel.h>
#include <errno.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/device.h>
#include <zephyr/init.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/offloaded_netdev.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/socket_offload.h>
#include <zephyr/drivers/quectel-bg9x-api.h>
#include "modem_context.h"
#include "modem_socket.h"
#include "modem_cmd_handler.h"
#include "modem_iface_uart.h"

#define MDM_UART_NODE			  DT_INST_BUS(0)
#define MDM_UART_DEV			  DEVICE_DT_GET(MDM_UART_NODE)
#define MDM_CMD_TIMEOUT			  K_SECONDS(10)
#define MDM_CMD_CONN_TIMEOUT		  K_SECONDS(120)
#define MDM_REGISTRATION_TIMEOUT	  K_SECONDS(600)
#define MDM_SENDMSG_SLEEP		  K_MSEC(1)
#define MDM_MAX_DATA_LENGTH		  1024
#define MDM_RECV_MAX_BUF		  30
#define MDM_RECV_BUF_SIZE		  1024
#define MDM_MAX_SOCKETS			  5
#define MDM_BASE_SOCKET_NUM		  0
#define MDM_NETWORK_RETRY_COUNT		  10
#define MDM_INIT_RETRY_COUNT		  10
#define MDM_PDP_ACT_RETRY_COUNT		  3
#define MDM_WAIT_FOR_RSSI_COUNT		  10
#define MDM_WAIT_FOR_RSSI_DELAY		  K_SECONDS(2)
#define BUF_ALLOC_TIMEOUT		  K_SECONDS(1)
#define MDM_MAX_BOOT_TIME		  K_SECONDS(50)
#define MDM_SETUP_TIMEOUT		  K_SECONDS(15)
#define MDM_PDP_TIMEOUT			  K_SECONDS(60)
#define MDM_POWER_OFF_TIMEOUT		  K_SECONDS(30)

/* Default lengths of certain things. */
#define MDM_MANUFACTURER_LENGTH		  10
#define MDM_MODEL_LENGTH		  16
#define MDM_REVISION_LENGTH		  64
#define MDM_IMEI_LENGTH			  16
#define MDM_IMSI_LENGTH			  16
#define MDM_ICCID_LENGTH		  32
#define MDM_APN_LENGTH			  32
#define MDM_OPERATOR_LENGTH		  32
#define RSSI_TIMEOUT_SECS		  30

#define MDM_UNSOL_RDY			CONFIG_MODEM_QUECTEL_BG9X_UNSOL_RDY
#define MDM_APN				  CONFIG_MODEM_QUECTEL_BG9X_APN
#define MDM_USERNAME			  CONFIG_MODEM_QUECTEL_BG9X_USERNAME
#define MDM_PASSWORD			  CONFIG_MODEM_QUECTEL_BG9X_PASSWORD

/* Modem ATOI routine. */
#define ATOI(s_, value_, desc_)	  modem_atoi(s_, value_, desc_, __func__)

/* pin settings */
enum mdm_control_pins {
	MDM_POWER = 0,
	MDM_RESET,
#if DT_INST_NODE_HAS_PROP(0, mdm_dtr_gpios)
	MDM_DTR,
#endif
#if DT_INST_NODE_HAS_PROP(0, mdm_wdisable_gpios)
	MDM_WDISABLE,
#endif
};


/* Socket read data structure */
struct socket_read_data {
    char *recv_buf;
    size_t recv_buf_len;
    size_t recv_read_len;

    /* For length query */
    int total_receive_length;
    int have_read_length;
    int unread_length;
    struct sockaddr *recv_addr;
};


/*===========================================================================*/
/* Modem Data Structure                                                      */
/*===========================================================================*/
struct modem_data {

    bool initialized;

    bool powered_on;

    bool sim_ready;

    /* Modem info */
    char mdm_manufacturer[MDM_MANUFACTURER_LENGTH];
    char mdm_model[MDM_MODEL_LENGTH];
    char mdm_revision[MDM_REVISION_LENGTH];
    char mdm_imei[MDM_IMEI_LENGTH];
    char mdm_firmware[MDM_REVISION_LENGTH];
#if defined(CONFIG_MODEM_SIM_NUMBERS)
    char mdm_sim_status[16];
    char mdm_imsi[MDM_IMSI_LENGTH];
    char mdm_iccid[MDM_ICCID_LENGTH];
#endif /* #if defined(CONFIG_MODEM_SIM_NUMBERS) */

    /* Network status */
    modem_reg_status_t registration;
    int16_t mdm_rssi;
    char mdm_operator[MDM_OPERATOR_LENGTH];

    /* PDP context */
    bool pdp_active;
    int pdp_context_id;
    int pdp_type;
    char pdp_ip_address[46];

    /* Error tracking */
    modem_error_t last_error;

    /* Network interface */
    struct net_if *net_iface;
    uint8_t mac_addr[6];

    /* Sockets */
    struct modem_socket sockets[MDM_MAX_SOCKETS];
    struct modem_socket_config socket_config;

    /* bytes written to socket in last transaction */
    int sock_written;

    /* Socket from which we are currently reading data. */
    int sock_fd;

    /* Command handler data */
    struct modem_cmd_handler_data cmd_handler_data;
    uint8_t cmd_match_buf[MDM_RECV_BUF_SIZE];

    /* UART interface data */
    struct modem_iface_uart_data iface_data;
    uint8_t iface_rb_buf[MDM_MAX_DATA_LENGTH];

    /* Synchronization */
    struct k_sem sem_response;
    struct k_sem sem_tx_ready;
    struct k_sem sem_sock_conn;
#if !DT_INST_NODE_HAS_PROP(0, mdm_reset_gpios)
    struct k_sem sem_pin_busy;
#endif
};

/*===========================================================================*/
/* Global Instances (defined in core)                                        */
/*===========================================================================*/

extern struct modem_data mdata;
extern struct modem_context mctx;

/* Utility functions */
int modem_atoi(const char *s, int err_value, const char *desc, const char *func);

/* Command helpers */
int modem_cmd_send_sync(const char *cmd, k_timeout_t timeout);
int modem_cmd_send_with_handler(const struct modem_cmd *cmds,
                                 size_t cmds_len,
                                 const char *cmd,
                                 k_timeout_t timeout);
int modem_cmd_array_update(const struct setup_cmd *cmds,
                           size_t cmd_len,
                           k_timeout_t timeout);

/* Hardware control */
void modem_pin_power_on(void);
void modem_pin_power_off(void);
void modem_pin_reset(void);

/* Status queries (modem_reg_status_t comes from quectel-bg9x-api.h) */
bool modem_is_pdp_active(void);
const char *modem_get_ip_addr(void);
modem_reg_status_t modem_get_registration(void);
bool modem_is_sim_ready(void);
const char *modem_get_operator(void);

/* Driver init (registered as the Zephyr device init callback) */
int modem_init(const struct device *dev);

/*===========================================================================*/
/* Command sequences owned by core.c (tables use static handlers, so the     */
/* state machine drives them through these instead of touching the tables)  */
/*===========================================================================*/

/* Runs the post-RDY setup sequence (ATE0/CMEE/CREG/CPIN/APN). */
int modem_run_setup_cmds(void);

/* Sends AT+QIACT? and parses the response into mdata.pdp_*. */
int modem_query_pdp_context(void);

/*Query registration status */
int modem_request_registration_status();

/* Sends AT+COPS? and parses the response into mdata.mdm_operator. */
int modem_query_operator(void);

int quectel_bgxx_enable_roaming_service();

int modem_get_ceer();

int run_modem_diagnostics();

int query_roaming_service_status(void);

/*===========================================================================*/
/* Internal Event Bridge (core.c URC parsing -> lte_modem_manager.c state   */
/* machine). Not part of the public application API in quectel-bg9x-api.h. */
/*===========================================================================*/

typedef enum {
    IEVT_START,
    IEVT_STOP,
    IEVT_CONNECT,
    IEVT_DISCONNECT,
    IEVT_TIMEOUT,
    IEVT_RDY,
    IEVT_POWERED_DOWN,
    IEVT_SETUP_OK,
    IEVT_SETUP_FAIL,
    IEVT_REG_HOME,
    IEVT_REG_ROAMING,
    IEVT_REG_SEARCHING,
    IEVT_REG_DENIED,
    IEVT_REG_LOST,
    IEVT_PDP_OK,
    IEVT_PDP_FAIL,
    IEVT_PDP_DEACT,
    IEVT_COUNT,
} modem_ievt_t;

/* Internal event posting (for URC handlers in core.c) */
void modem_post_internal_event(modem_ievt_t event);

#endif /* QUECTEL_BG9X_H */
