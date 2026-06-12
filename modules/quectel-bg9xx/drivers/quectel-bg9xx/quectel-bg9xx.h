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
#define MDM_REGISTRATION_TIMEOUT	  K_SECONDS(180)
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

/* Internal work items */
typedef enum {
    MODEM_WORK_POWER_ON,
    MODEM_WORK_POWER_OFF,
    MODEM_WORK_CONNECT,
    MODEM_WORK_DISCONNECT,
    MODEM_WORK_RSSI_QUERY,
    MODEM_WORK_REGISTRATION_CHECK
} modem_work_type_t;


/* driver data */
struct modem_data {
	struct net_if *net_iface;
	uint8_t mac_addr[6];

	/* modem interface */
	struct modem_iface_uart_data iface_data;
	uint8_t iface_rb_buf[MDM_MAX_DATA_LENGTH];

	/* modem cmds */
	struct modem_cmd_handler_data cmd_handler_data;
	uint8_t cmd_match_buf[MDM_RECV_BUF_SIZE + 1];

	/* socket data */
	struct modem_socket_config socket_config;
	struct modem_socket sockets[MDM_MAX_SOCKETS];

	/* modem data */
	char mdm_manufacturer[MDM_MANUFACTURER_LENGTH];
	char mdm_model[MDM_MODEL_LENGTH];
	char mdm_revision[MDM_REVISION_LENGTH];
	char mdm_imei[MDM_IMEI_LENGTH];
	char mdm_firmware[MDM_REVISION_LENGTH];
#if defined(CONFIG_MODEM_SIM_NUMBERS)
	//char mdm_sim_status[16];
	char mdm_imsi[MDM_IMSI_LENGTH];
	char mdm_iccid[MDM_ICCID_LENGTH];
#endif /* #if defined(CONFIG_MODEM_SIM_NUMBERS) */
	int mdm_rssi;

	/* bytes written to socket in last transaction */
	int sock_written;

	/* Socket from which we are currently reading data. */
	int sock_fd;

	/* Semaphore(s) */
	struct k_sem sem_response;
	struct k_sem sem_tx_ready;
	struct k_sem sem_sock_conn;
#if !DT_INST_NODE_HAS_PROP(0, mdm_reset_gpios)
	struct k_sem sem_pin_busy;
#endif
    struct k_sem sem_state_change;
    /*state management */
    modem_state_t state;
    modem_state_t target_state;
    modem_error_t last_error;
    struct k_mutex state_mutex;

    /* SIM information */
    bool sim_ready;
    char mdm_sim_status[16];

    /*network status */
    modem_reg_status_t registration;

    /*PDP context */
    bool pdp_active;
    int pdp_context_id;
    int pdp_type;
    char pdp_ip_address[46];

    /* Work items */
    struct k_work_delayable rssi_query_work;
    struct k_work power_on_work;
    struct k_work power_off_work;
    struct k_work connect_work;
    struct k_work disconnect_work;
    struct k_work_delayable registration_work;

    /* RSSI monitoring */
    bool rssi_monitor_active;
    uint32_t rssi_interval_sec;

    /* Callback */
    modem_event_callback_t event_callback;
    void *callback_user_data;

    /* Flags */
    bool initialized;
    bool powered_on;
};

/* Socket read callback data */
struct socket_read_data {
	char *recv_buf;
	size_t recv_buf_len;
	struct net_sockaddr *recv_addr;
	uint16_t recv_read_len;
};

/* Internal state management */
void modem_set_state(modem_state_t new_state);
void modem_set_error(modem_error_t error);
void modem_notify_event(modem_event_t event);
void modem_notify_event_with_data(const modem_event_data_t *event_data);

/* Internal command helpers */
int modem_cmd_send_sync(const char *cmd, k_timeout_t timeout);
int modem_cmd_send_with_handler(const struct modem_cmd *cmds,
                                 size_t cmds_len,
                                 const char *cmd,
                                 k_timeout_t timeout);

/* Work handlers */
void modem_power_on_work_handler(struct k_work *work);
void modem_power_off_work_handler(struct k_work *work);
void modem_connect_work_handler(struct k_work *work);
void modem_disconnect_work_handler(struct k_work *work);
void modem_rssi_query_work_handler(struct k_work *work);
void modem_registration_work_handler(struct k_work *work);

/* Hardware control */
void modem_pin_power_on(void);
void modem_pin_power_off(void);
void modem_pin_reset(void);

#endif /* QUECTEL_BG9X_H */
