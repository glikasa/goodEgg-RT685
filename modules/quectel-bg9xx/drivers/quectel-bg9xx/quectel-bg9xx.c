/*
 * Copyright (c) 2020 Analog Life LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/socket_offload.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/quectel-bg9x-api.h>
#include "modem_cmd_handler.h"
#include "quectel-bg9xx.h"

#define DT_DRV_COMPAT quectel_bg9xx

LOG_MODULE_REGISTER(modem_quectel_bg9xx, CONFIG_MODEM_LOG_LEVEL);



/*===========================================================================*/
/* Static Data                                                               */
/*===========================================================================*/

static struct k_thread modem_rx_thread;
static struct k_work_q modem_workq;
struct modem_data mdata;
struct modem_context mctx;

static K_KERNEL_STACK_DEFINE(modem_rx_stack, CONFIG_MODEM_QUECTEL_BG9X_RX_STACK_SIZE);
static K_KERNEL_STACK_DEFINE(modem_workq_stack, CONFIG_MODEM_QUECTEL_BG9X_RX_WORKQ_STACK_SIZE);
NET_BUF_POOL_DEFINE(mdm_recv_pool, MDM_RECV_MAX_BUF, MDM_RECV_BUF_SIZE, 0, NULL);

/* GPIO specifications */
static const struct gpio_dt_spec power_gpio = GPIO_DT_SPEC_INST_GET(0, mdm_power_gpios);
#if DT_INST_NODE_HAS_PROP(0, mdm_reset_gpios)
static const struct gpio_dt_spec reset_gpio = GPIO_DT_SPEC_INST_GET(0, mdm_reset_gpios);
#endif
#if DT_INST_NODE_HAS_PROP(0, mdm_dtr_gpios)
static const struct gpio_dt_spec dtr_gpio = GPIO_DT_SPEC_INST_GET(0, mdm_dtr_gpios);
#endif
#if DT_INST_NODE_HAS_PROP(0, mdm_wdisable_gpios)
static const struct gpio_dt_spec wdisable_gpio = GPIO_DT_SPEC_INST_GET(0, mdm_wdisable_gpios);
#endif

/* Forward declarations for socket offload */
static const struct socket_op_vtable offload_socket_fd_op_vtable;
static int offload_socket(int family, int type, int proto);

/* String tables */
static const char *state_strings[] = {
    [MODEM_STATE_OFF] = "OFF",
    [MODEM_STATE_POWERING_ON] = "POWERING_ON",
    [MODEM_STATE_INITIALIZED] = "INITIALIZED",
    [MODEM_STATE_SEARCHING] = "SEARCHING",
    [MODEM_STATE_REGISTERED] = "REGISTERED",
    [MODEM_STATE_CONNECTING] = "CONNECTING",
    [MODEM_STATE_CONNECTED] = "CONNECTED",
    [MODEM_STATE_DISCONNECTING] = "DISCONNECTING",
    [MODEM_STATE_POWERING_OFF] = "POWERING_OFF",
    [MODEM_STATE_ERROR] = "ERROR",
};

static const char *event_strings[] = {
    [MODEM_EVENT_NONE] = "NONE",
    [MODEM_EVENT_POWERED_ON] = "POWERED_ON",
    [MODEM_EVENT_POWERED_OFF] = "POWERED_OFF",
    [MODEM_EVENT_REGISTERED] = "REGISTERED",
    [MODEM_EVENT_REGISTRATION_LOST] = "REGISTRATION_LOST",
    [MODEM_EVENT_PDP_ACTIVATED] = "PDP_ACTIVATED",
    [MODEM_EVENT_PDP_DEACTIVATED] = "PDP_DEACTIVATED",
    [MODEM_EVENT_SIGNAL_UPDATE] = "SIGNAL_UPDATE",
    [MODEM_EVENT_ERROR] = "ERROR",
};

static const char *reg_status_strings[] = {
    [MODEM_REG_NOT_REGISTERED] = "NOT_REGISTERED",
    [MODEM_REG_REGISTERED_HOME] = "HOME",
    [MODEM_REG_SEARCHING] = "SEARCHING",
    [MODEM_REG_DENIED] = "DENIED",
    [MODEM_REG_UNKNOWN] = "UNKNOWN",
    [MODEM_REG_REGISTERED_ROAMING] = "ROAMING",
};

/*===========================================================================*/
/* Utility Functions                                                         */
/*===========================================================================*/

const char *modem_state_str(modem_state_t state){

    if(state < ARRAY_SIZE(state_strings)) {
        return state_strings[state];
    }
    return "INVALID";
}

const char *modem_event_str(modem_event_t event){

    if(event < ARRAY_SIZE(event_strings)) {
        return event_strings[event];
    }
    return "INVALID";
}

const char *modem_reg_status_str(modem_reg_status_t status){

    if(status < ARRAY_SIZE(reg_status_strings)) {
        return reg_status_strings[status];
    }
    return "INVALID";
}

static inline int digits(int n){

    int count = 0;
    while (n != 0) {
        n /= 10;
        ++count;
    }
    return count;
}

static inline uint32_t hash32(char *str, int len)
{
#define HASH_MULTIPLIER 37
    uint32_t h = 0;
    for (int i = 0; i < len; ++i) {
        h = (h * HASH_MULTIPLIER) + str[i];
    }
    return h;
}

static inline uint8_t *modem_get_mac(const struct device *dev)
{
    struct modem_data *data = dev->data;
    uint32_t hash_value;

    data->mac_addr[0] = 0x00;
    data->mac_addr[1] = 0x10;

    /* Use IMEI for MAC address */
    hash_value = hash32(mdata.mdm_imei, strlen(mdata.mdm_imei));
    UNALIGNED_PUT(hash_value, (uint32_t *)(data->mac_addr + 2));

    return data->mac_addr;
}

static int modem_atoi(const char *s, const int err_value,
                      const char *desc, const char *func)
{
    int ret;
    char *endptr;

    ret = (int)strtol(s, &endptr, 10);
    if (!endptr || *endptr != '\0') {
        LOG_ERR("bad %s '%s' in %s", s, desc, func);
        return err_value;
    }
    return ret;
}

//#define ATOI(s_, err_, desc_) modem_atoi(s_, err_, desc_, __func__)

static inline int find_len(char *data)
{
    char buf[10] = {0};
    for (int i = 0; i < 10; i++) {
        if (data[i] == '\r') {
            break;
        }
        buf[i] = data[i];
    }
    return ATOI(buf, 0, "rx_buf");
}

/*===========================================================================*/
/* State Management                                                          */
/*===========================================================================*/

void modem_set_state(modem_state_t new_state) {

    k_mutex_lock(&mdata.state_mutex, K_FOREVER);

    if (mdata.state != new_state) {
        LOG_INF("State: %s -> %s",
                modem_state_str(mdata.state),
                modem_state_str(new_state));
        mdata.state = new_state;
        k_sem_give(&mdata.sem_state_change);
    }
    k_mutex_unlock(&mdata.state_mutex);
}

void modem_set_error(modem_error_t error){

    mdata.last_error = error;
    if(error != MODEM_ERROR_NONE) {

        LOG_ERR("Modem error: %d", error);
        modem_set_state(MODEM_STATE_ERROR);
    }
}

void modem_notify_event(modem_event_t event){

    modem_event_data_t event_data = {
        .event = event,
        .state = mdata.state,
        .error = mdata.last_error,
    };
    modem_notify_event_with_data(&event_data);
}

void modem_notify_event_with_data(const modem_event_data_t *event_data){

    LOG_DBG("Event: %s (state=%s)",
            modem_event_str(event_data->event),
            modem_state_str(event_data->state));

    if(mdata.event_callback) {
        mdata.event_callback(event_data, mdata.callback_user_data);
    }
}

/*===========================================================================*/
/* Command Helpers                                                           */
/*===========================================================================*/

int modem_cmd_send_sync(const char *cmd, k_timeout_t timeout)
{
    return modem_cmd_send(&mctx.iface, &mctx.cmd_handler,
                          NULL, 0U, cmd,
                          &mdata.sem_response, timeout);
}

int modem_cmd_send_with_handler(const struct modem_cmd *cmds,
                                 size_t cmds_len,
                                 const char *cmd,
                                 k_timeout_t timeout)
{
    return modem_cmd_send(&mctx.iface, &mctx.cmd_handler,
                          cmds, cmds_len, cmd,
                          &mdata.sem_response, timeout);
}

/*===========================================================================*/
/* Basic AT Command Handlers                                                 */
/*===========================================================================*/

/* Handler: OK */
MODEM_CMD_DEFINE(on_cmd_ok)
{
    modem_cmd_handler_set_error(data, 0);
    k_sem_give(&mdata.sem_response);
    return 0;
}

/* Handler: ERROR */
MODEM_CMD_DEFINE(on_cmd_error)
{
    LOG_ERR("Modem returned: ERROR");
    modem_cmd_handler_set_error(data, -EIO);
    k_sem_give(&mdata.sem_response);
    return 0;
}

/* Handler: +CME Error */
MODEM_CMD_DEFINE(on_cmd_exterror)
{
    char buf[64];
    size_t out_len;
    int error_code;

    out_len = net_buf_linearize(buf, sizeof(buf) - 1, data->rx_buf, 0, len);
    buf[out_len] = '\0';

    error_code = atoi(buf);
    if (error_code == 0 && buf[0] != '0') {
        LOG_ERR("+CME ERROR: %s", buf);
    } else {
        LOG_ERR("+CME ERROR: %d", error_code);
    }

    modem_cmd_handler_set_error(data, -EIO);
    k_sem_give(&mdata.sem_response);
    return 0;
}

/*===========================================================================*/
/* Information Query Handlers                                                */
/*===========================================================================*/

/* Handler: +CSQ: <signal_power>, <qual> */
MODEM_CMD_DEFINE(on_cmd_atcmdinfo_rssi_csq)
{
    int rssi = ATOI(argv[0], 0, "signal_power");

    if (rssi == 31) {
        mdata.mdm_rssi = -51;
    } else if (rssi >= 0 && rssi <= 31) {
        mdata.mdm_rssi = -114 + ((rssi * 2) + 1);
    } else {
        mdata.mdm_rssi = -1000;
    }

    LOG_DBG("RSSI: %d dBm", mdata.mdm_rssi);
    return 0;
}

/* Handler: <manufacturer> */
MODEM_CMD_DEFINE(on_cmd_atcmdinfo_manufacturer)
{
    size_t out_len = net_buf_linearize(mdata.mdm_manufacturer,
                                        sizeof(mdata.mdm_manufacturer) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_manufacturer[out_len] = '\0';
    LOG_INF("Manufacturer: %s", mdata.mdm_manufacturer);
    return 0;
}

/* Handler: <model> */
MODEM_CMD_DEFINE(on_cmd_atcmdinfo_model)
{
    size_t out_len = net_buf_linearize(mdata.mdm_model,
                                        sizeof(mdata.mdm_model) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_model[out_len] = '\0';
    LOG_INF("Model: %s", mdata.mdm_model);
    return 0;
}

/* Handler: <revision> */
MODEM_CMD_DEFINE(on_cmd_atcmdinfo_revision)
{
    size_t out_len = net_buf_linearize(mdata.mdm_revision,
                                        sizeof(mdata.mdm_revision) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_revision[out_len] = '\0';
    LOG_INF("Revision: %s", mdata.mdm_revision);
    return 0;
}

/* Handler: AT+QGMR response (firmware version) */
MODEM_CMD_DEFINE(on_cmd_atcmdinfo_qgmr)
{
    size_t out_len = net_buf_linearize(mdata.mdm_firmware,
                                        sizeof(mdata.mdm_firmware) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_firmware[out_len] = '\0';
    LOG_INF("Firmware: %s", mdata.mdm_firmware);
    return 0;
}

/* Handler: <IMEI> */
MODEM_CMD_DEFINE(on_cmd_atcmdinfo_imei)
{
    size_t out_len = net_buf_linearize(mdata.mdm_imei,
                                        sizeof(mdata.mdm_imei) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_imei[out_len] = '\0';
    LOG_INF("IMEI: %s", mdata.mdm_imei);
    return 0;
}

/* Handler: +CPIN: <status> */
MODEM_CMD_DEFINE(on_cmd_atcmdinfo_cpin)
{
    size_t out_len = net_buf_linearize(mdata.mdm_sim_status,
                                        sizeof(mdata.mdm_sim_status) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_sim_status[out_len] = '\0';

    mdata.sim_ready = (strcmp(mdata.mdm_sim_status, "READY") == 0);
    LOG_INF("SIM Status: %s (ready=%d)", mdata.mdm_sim_status, mdata.sim_ready);
    return 0;
}

// #if defined(CONFIG_MODEM_SIM_NUMBERS)
// /* Handler: <IMSI> */
// MODEM_CMD_DEFINE(on_cmd_atcmdinfo_imsi)
// {
//     size_t out_len = net_buf_linearize(mdata.mdm_imsi,
//                                         sizeof(mdata.mdm_imsi) - 1,
//                                         data->rx_buf, 0, len);
//     mdata.mdm_imsi[out_len] = '\0';
//     LOG_INF("IMSI: %s", mdata.mdm_imsi);
//     return 0;
// }
//
// /* Handler: <ICCID> */
// MODEM_CMD_DEFINE(on_cmd_atcmdinfo_iccid)
// {
//     size_t out_len;
//     char *p;
//
//     out_len = net_buf_linearize(mdata.mdm_iccid, sizeof(mdata.mdm_iccid) - 1,
//                                 data->rx_buf, 0, len);
//     mdata.mdm_iccid[out_len] = '\0';
//
//     /* Skip over the +CCID prefix if present */
//     if (mdata.mdm_iccid[0] == '+') {
//         p = strchr(mdata.mdm_iccid, ' ');
//         if (p) {
//             out_len = strlen(p + 1);
//             memmove(mdata.mdm_iccid, p + 1, len + 1);
//         }
//     }
//
//     LOG_INF("ICCID: %s", mdata.mdm_iccid);
//     return 0;
// }
// #endif /* CONFIG_MODEM_SIM_NUMBERS */

/*===========================================================================*/
/* Registration Handlers                                                     */
/*===========================================================================*/

/* Handler: +CREG: <n>,<stat> or +CREG: <stat> (URC) */
MODEM_CMD_DEFINE(on_cmd_creg)
{
    int stat;
    modem_reg_status_t old_reg = mdata.registration;

    /* Check if this is response to query (has <n>) or URC */
    if (argc >= 2) {
        stat = ATOI(argv[1], 0, "stat");
    } else {
        stat = ATOI(argv[0], 0, "stat");
    }

    switch (stat) {
    case 0:
        mdata.registration = MODEM_REG_NOT_REGISTERED;
        break;
    case 1:
        mdata.registration = MODEM_REG_REGISTERED_HOME;
        break;
    case 2:
        mdata.registration = MODEM_REG_SEARCHING;
        break;
    case 3:
        mdata.registration = MODEM_REG_DENIED;
        break;
    case 5:
        mdata.registration = MODEM_REG_REGISTERED_ROAMING;
        break;
    default:
        mdata.registration = MODEM_REG_UNKNOWN;
        break;
    }

    LOG_INF("Registration: %s", modem_reg_status_str(mdata.registration));

    /* Notify on registration changes */
    if (old_reg != mdata.registration) {
        modem_event_data_t event_data = {
            .state = mdata.state,
            .error = MODEM_ERROR_NONE,
            .data.registration.status = mdata.registration,
        };

        if (mdata.registration == MODEM_REG_REGISTERED_HOME ||
            mdata.registration == MODEM_REG_REGISTERED_ROAMING) {

            event_data.event = MODEM_EVENT_REGISTERED;

            /* Update state if we were searching */
            if (mdata.state == MODEM_STATE_SEARCHING ||
                mdata.state == MODEM_STATE_INITIALIZED) {
                modem_set_state(MODEM_STATE_REGISTERED);
            }

            modem_notify_event_with_data(&event_data);

        } else if (old_reg == MODEM_REG_REGISTERED_HOME ||
                   old_reg == MODEM_REG_REGISTERED_ROAMING) {

            event_data.event = MODEM_EVENT_REGISTRATION_LOST;

            /* If we had PDP active, it's now gone */
            if (mdata.pdp_active) {
                mdata.pdp_active = false;
                memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));
            }

            if (mdata.state == MODEM_STATE_CONNECTED ||
                mdata.state == MODEM_STATE_REGISTERED) {
                modem_set_state(MODEM_STATE_SEARCHING);
            }

            modem_notify_event_with_data(&event_data);
        }
    }

    return 0;
}


/*===========================================================================*/
/* PDP Context Handlers                                                      */
/*===========================================================================*/

/* Handler: +QIACT: <contextID>,<context_state>,<context_type>,<IP_address> */
MODEM_CMD_DEFINE(on_cmd_qiact_response)
{
    char buf[64];
    size_t out_len;
    char *p;

    out_len = net_buf_linearize(buf, sizeof(buf) - 1, data->rx_buf, 0, len);
    buf[out_len] = '\0';

    LOG_DBG("QIACT raw: [%s]", buf);

    p = buf;
    while (*p == ' ') p++;

    /* Parse context ID */
    mdata.pdp_context_id = atoi(p);

    /* Find state */
    p = strchr(p, ',');
    if (!p) return -EINVAL;
    p++;
    int state = atoi(p);
    mdata.pdp_active = (state == 1);

    /* Find type */
    p = strchr(p, ',');
    if (!p) return -EINVAL;
    p++;
    mdata.pdp_type = atoi(p);

    /* Find IP address */
    p = strchr(p, ',');
    if (p) {
        p++;
        if (*p == '"') p++;

        int i = 0;
        while (*p != '"' && *p != '\0' && *p != '\r' &&
               i < sizeof(mdata.pdp_ip_address) - 1) {
            mdata.pdp_ip_address[i++] = *p++;
        }
        mdata.pdp_ip_address[i] = '\0';
    }

    LOG_INF("PDP Context %d: active=%d, type=%d, IP=%s",
            mdata.pdp_context_id, mdata.pdp_active,
            mdata.pdp_type, mdata.pdp_ip_address);

    return 0;
}

/* Handler: +QIURC: "pdpdeact",<contextID> */
MODEM_CMD_DEFINE(on_cmd_unsol_pdpdeact)
{
    int context_id = ATOI(argv[0], 0, "context_id");

    LOG_WRN("PDP context %d deactivated by network", context_id);

    mdata.pdp_active = false;
    memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));

    if (mdata.state == MODEM_STATE_CONNECTED) {
        modem_set_state(MODEM_STATE_REGISTERED);
        modem_notify_event(MODEM_EVENT_PDP_DEACTIVATED);
    }

    return 0;
}

/*===========================================================================*/
/* Socket Handlers                                                           */
/*===========================================================================*/

/* Handler: +QIOPEN: <connect_id>, <err> */
MODEM_CMD_DEFINE(on_cmd_atcmdinfo_sockopen)
{
    int err = ATOI(argv[1], 0, "sock_err");
    LOG_INF("AT+QIOPEN: %d", err);
    modem_cmd_handler_set_error(data, err);
    k_sem_give(&mdata.sem_sock_conn);
    return 0;
}

/* Handler: TX Ready (>) */
MODEM_CMD_DIRECT_DEFINE(on_cmd_tx_ready)
{
    k_sem_give(&mdata.sem_tx_ready);
    return len;
}

/* Handler: SEND OK */
MODEM_CMD_DEFINE(on_cmd_send_ok)
{
    modem_cmd_handler_set_error(data, 0);
    k_sem_give(&mdata.sem_response);
    return 0;
}

/* Handler: SEND FAIL */
MODEM_CMD_DEFINE(on_cmd_send_fail)
{
    mdata.sock_written = 0;
    modem_cmd_handler_set_error(data, -EIO);
    k_sem_give(&mdata.sem_response);
    return 0;
}

/* Helper for socket read */
static int on_cmd_sockread_common(int socket_fd,
                                   struct modem_cmd_handler_data *data,
                                   uint16_t len)
{
    struct modem_socket *sock = NULL;
    struct socket_read_data *sock_data;
    int ret, i;
    int socket_data_length;
    int bytes_to_skip;

    if (!len) {
        LOG_ERR("Invalid length");
        return -EAGAIN;
    }

    if (!data->rx_buf) {
        LOG_ERR("No rx_buf");
        return -EINVAL;
    }

    socket_data_length = find_len(data->rx_buf->data);
    if (socket_data_length <= 0) {
        LOG_ERR("Length problem (%d)", socket_data_length);
        return -EAGAIN;
    }

    bytes_to_skip = digits(socket_data_length) + 2 + 4;

    if (net_buf_frags_len(data->rx_buf) < (socket_data_length + bytes_to_skip)) {
        LOG_DBG("Not enough data -- wait");
        return -EAGAIN;
    }

    /* Skip length and CRLF */
    bytes_to_skip = digits(socket_data_length) + 2;
    for (i = 0; i < bytes_to_skip; i++) {
        net_buf_pull_u8(data->rx_buf);
    }

    if (!data->rx_buf->len) {
        data->rx_buf = net_buf_frag_del(NULL, data->rx_buf);
    }

    sock = modem_socket_from_fd(&mdata.socket_config, socket_fd);
    if (!sock) {
        LOG_ERR("Socket not found (%d)", socket_fd);
        ret = -EINVAL;
        goto exit;
    }

    sock_data = (struct socket_read_data *)sock->data;
    if (!sock_data) {
        LOG_ERR("Socket data not found (%d)", socket_fd);
        ret = -EINVAL;
        goto exit;
    }

    ret = net_buf_linearize(sock_data->recv_buf, sock_data->recv_buf_len,
                            data->rx_buf, 0, (uint16_t)socket_data_length);
    data->rx_buf = net_buf_skip(data->rx_buf, ret);
    sock_data->recv_read_len = ret;

    if (ret != socket_data_length) {
        LOG_ERR("Data mismatch: copied=%d, received=%d", ret, socket_data_length);
        ret = -EINVAL;
    }

exit:
    (void)modem_socket_packet_size_update(&mdata.socket_config, sock,
                                          -socket_data_length);
    return ret;
}

/* Handler: +QIRD: <len>\r\n<data> */
MODEM_CMD_DEFINE(on_cmd_sock_readdata)
{
    return on_cmd_sockread_common(mdata.sock_fd, data, len);
}

/* Handler: +QIURC: "recv",<connectID> */
MODEM_CMD_DEFINE(on_cmd_unsol_recv)
{
    struct modem_socket *sock;
    int connect_id = ATOI(argv[0], 0, "connect_id");

    sock = modem_socket_from_id(&mdata.socket_config, connect_id);
    if (!sock) {
        LOG_ERR("Socket not found for connectID: %d", connect_id);
        return 0;
    }

    modem_socket_packet_size_update(&mdata.socket_config, sock, 1);
    modem_socket_data_ready(&mdata.socket_config, sock);

    return 0;
}

/* Handler: +QIURC: "closed",<connectID> */
MODEM_CMD_DEFINE(on_cmd_unsol_close)
{
    struct modem_socket *sock;
    int connect_id = ATOI(argv[0], 0, "connect_id");

    sock = modem_socket_from_id(&mdata.socket_config, connect_id);
    if (!sock) {
        return 0;
    }

    LOG_INF("Socket close indication: %d", sock->sock_fd);

    /* Mark socket as not connected */
    sock->is_connected = false;

    return 0;
}

/*===========================================================================*/
/* Unsolicited Response Handlers                                             */
/*===========================================================================*/

/* Handler: RDY */
MODEM_CMD_DEFINE(on_cmd_unsol_rdy)
{
    LOG_INF("Modem RDY received");
    k_sem_give(&mdata.sem_response);
    return 0;
}

/* Handler: NORMAL POWER DOWN */
MODEM_CMD_DEFINE(on_cmd_unsol_power_down)
{
    LOG_INF("Modem powered down");

    mdata.powered_on = false;
    mdata.pdp_active = false;
    mdata.registration = MODEM_REG_NOT_REGISTERED;
    memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));

    modem_set_state(MODEM_STATE_OFF);
    modem_notify_event(MODEM_EVENT_POWERED_OFF);

    return 0;
}

/*===========================================================================*/
/* Command Tables                                                            */
/*===========================================================================*/

static const struct modem_cmd response_cmds[] = {
    MODEM_CMD("OK", on_cmd_ok, 0U, ""),
    MODEM_CMD("ERROR", on_cmd_error, 0U, ""),
    MODEM_CMD("+CME ERROR: ", on_cmd_exterror, 1U, ""),
};

static const struct modem_cmd unsol_cmds[] = {
    /* Socket URCs */
    MODEM_CMD("+QIURC: \"recv\",", on_cmd_unsol_recv, 1U, ""),
    MODEM_CMD("+QIURC: \"closed\",", on_cmd_unsol_close, 1U, ""),
    MODEM_CMD("+QIURC: \"pdpdeact\",", on_cmd_unsol_pdpdeact, 1U, ""),

    /* Registration URCs */
    MODEM_CMD("+CREG: ", on_cmd_creg, 1U, ","),
    //MODEM_CMD("+CEREG: ", on_cmd_cereg, 1U, ","),

    /* Power/ready URCs */
    MODEM_CMD("RDY", on_cmd_unsol_rdy, 0U, ""),
    MODEM_CMD("NORMAL POWER DOWN", on_cmd_unsol_power_down, 0U, ""),
};

/*===========================================================================*/
/* Hardware Control                                                          */
/*===========================================================================*/

void modem_pin_power_on(void) {

    LOG_INF("Power on sequence");

#if DT_INST_NODE_HAS_PROP(0, mdm_wdisable_gpios)
    gpio_pin_set_dt(&wdisable_gpio, 0);
    k_sleep(K_MSEC(250));
#endif

    /* Power key pulse: high for 500-1000ms */
    gpio_pin_set_dt(&power_gpio, 1);
    k_sleep(K_MSEC(750));
    gpio_pin_set_dt(&power_gpio, 0);

    /* Wait for UART to become active */
    k_sleep(K_SECONDS(2));
}

void modem_pin_power_off(void){

    LOG_INF("Power off sequence");
    /* Long press power key to power off */
    gpio_pin_set_dt(&power_gpio, 1);
    k_sleep(K_MSEC(800));
    gpio_pin_set_dt(&power_gpio, 0);
}

void modem_pin_reset(void) {

#if DT_INST_NODE_HAS_PROP(0, mdm_reset_gpios)
    LOG_INF("Hardware reset");
    gpio_pin_set_dt(&reset_gpio, 1);
    k_sleep(K_MSEC(200));
    gpio_pin_set_dt(&reset_gpio, 0);
    k_sleep(K_SECONDS(2));
#else
    /* Use power cycle as reset */
    modem_pin_power_off();
    k_sleep(K_SECONDS(2));
    modem_pin_power_on();
#endif
}

/*===========================================================================*/
/* Work Handlers                                                             */
/*===========================================================================*/

void modem_power_on_work_handler(struct k_work *work){

    int ret;
    LOG_INF("Power on work started");
    modem_set_state(MODEM_STATE_POWERING_ON);

    //Hardware power on
    modem_pin_power_on();

    // Wait for RDY
    k_sem_reset(&mdata.sem_response);
    ret = k_sem_take(&mdata.sem_response, MDM_MAX_BOOT_TIME);
    if(ret < 0) {

        LOG_ERR("Timeout waiting for RDY");
        modem_set_error(MODEM_ERROR_TIMEOUT);
        modem_notify_event(MODEM_EVENT_ERROR);
        return;
    }

    /* Basic AT setup */
    static const struct setup_cmd setup_cmds[] = {
        SETUP_CMD_NOHANDLE("ATE0"),
        SETUP_CMD_NOHANDLE("ATH"),
        SETUP_CMD_NOHANDLE("AT+CMEE=2"),
        /* Enable registration URCs */
        SETUP_CMD_NOHANDLE("AT+CREG=1"),
        //SETUP_CMD_NOHANDLE("AT+CEREG=1"),
        /* Query modem info */
        SETUP_CMD("AT+CGMI", "", on_cmd_atcmdinfo_manufacturer, 0U, ""),
        SETUP_CMD("AT+CGMM", "", on_cmd_atcmdinfo_model, 0U, ""),
        SETUP_CMD("AT+CGMR", "", on_cmd_atcmdinfo_revision, 0U, ""),
        SETUP_CMD("AT+QGMR", "", on_cmd_atcmdinfo_qgmr, 0U, ""),
        SETUP_CMD("AT+CGSN", "", on_cmd_atcmdinfo_imei, 0U, ""),
        /* SIM status */
        SETUP_CMD("AT+CPIN?", "+CPIN: ", on_cmd_atcmdinfo_cpin, 1U, ""),
// #if defined(CONFIG_MODEM_SIM_NUMBERS)
//         SETUP_CMD("AT+CIMI", "", on_cmd_atcmdinfo_imsi, 0U, ""),
// #endif
    };

    ret = modem_cmd_handler_setup_cmds(&mctx.iface, &mctx.cmd_handler,
                                        setup_cmds, ARRAY_SIZE(setup_cmds),
                                        &mdata.sem_response, MDM_CMD_TIMEOUT);
    if (ret < 0) {
        LOG_ERR("Setup commands failed: %d", ret);
        modem_set_error(MODEM_ERROR_COMMAND_FAILED);
        modem_notify_event(MODEM_EVENT_ERROR);
        return;
    }

    // Check SIM */
    if(!mdata.sim_ready) {

        LOG_ERR("SIM not ready");
        modem_set_error(MODEM_ERROR_SIM_NOT_READY);
        modem_notify_event(MODEM_EVENT_ERROR);
        return;
    }

    //configure APN
    char apn_cmd[128];
    snprintk(apn_cmd, sizeof(apn_cmd),
             "AT+QICSGP=1,1,\"%s\",\"%s\",\"%s\",1",
             MDM_APN, MDM_USERNAME, MDM_PASSWORD);

    ret = modem_cmd_send_sync(apn_cmd, MDM_CMD_TIMEOUT);
    if(ret < 0) {
        LOG_ERR("APN configuration failed: %d", ret);
        modem_set_error(MODEM_ERROR_COMMAND_FAILED);
        modem_notify_event(MODEM_EVENT_ERROR);
        return;
    }

    mdata.powered_on = true;
    modem_set_state(MODEM_STATE_INITIALIZED);

    LOG_INF("Modem powered on successfully");
    modem_notify_event(MODEM_EVENT_POWERED_ON);

    //Check current registration
    struct modem_cmd reg_cmd[] = {
        MODEM_CMD("+CREG: ", on_cmd_creg, 2U, ","),
    };
    modem_cmd_send_with_handler(reg_cmd, ARRAY_SIZE(reg_cmd),
                                 "AT+CREG?", MDM_CMD_TIMEOUT);

    /* If not registered, start searching */
    if(mdata.registration != MODEM_REG_REGISTERED_HOME &&
        mdata.registration != MODEM_REG_REGISTERED_ROAMING) {
        modem_set_state(MODEM_STATE_SEARCHING);

        //schedule registration check
        k_work_schedule_for_queue(&modem_workq, &mdata.registration_work,
                                   K_SECONDS(5));
    } else {

        modem_set_state(MODEM_STATE_REGISTERED);
    }
}

void modem_power_off_work_handler(struct k_work *work) {

    int ret;

    LOG_INF("Power off work started");
    modem_set_state(MODEM_STATE_POWERING_OFF);

    /* Cancel ongoing work */
    k_work_cancel_delayable(&mdata.rssi_query_work);
    k_work_cancel_delayable(&mdata.registration_work);

    /* Graceful shutdown via AT command */
    ret = modem_cmd_send_sync("AT+QPOWD=1", MDM_CMD_TIMEOUT);
    if (ret < 0) {
        LOG_WRN("Graceful shutdown failed, using hardware power off");
        modem_pin_power_off();
    }

    /* Wait for NORMAL POWER DOWN or timeout */
    ret = k_sem_take(&mdata.sem_response, MDM_POWER_OFF_TIMEOUT);
    if(ret < 0) {

        LOG_WRN("Timeout waiting for power down confirmation");
        modem_pin_power_off();
    }

    mdata.powered_on = false;
    mdata.pdp_active = false;
    mdata.registration = MODEM_REG_NOT_REGISTERED;
    memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));

    modem_set_state(MODEM_STATE_OFF);
    modem_notify_event(MODEM_EVENT_POWERED_OFF);
}

void modem_connect_work_handler(struct k_work *work) {

    int ret;
    int retry_count = 0;
    LOG_INF("Connect work started");

    //Must be registered first
    if(mdata.registration != MODEM_REG_REGISTERED_HOME &&
        mdata.registration != MODEM_REG_REGISTERED_ROAMING) {
        LOG_ERR("Not registered, cannot connect");
        modem_set_error(MODEM_ERROR_REGISTRATION_FAILED);
        modem_notify_event(MODEM_EVENT_ERROR);
        return;
    }

    modem_set_state(MODEM_STATE_CONNECTING);

    //Activate PDP context
    ret = modem_cmd_send_sync("AT+QIACT=1", MDM_PDP_TIMEOUT);

    while (ret == -EIO && retry_count < MDM_PDP_ACT_RETRY_COUNT) {
        LOG_WRN("PDP activation failed, retry %d", retry_count + 1);

        // Deactivate first
        modem_cmd_send_sync("AT+QIDEACT=1", MDM_CMD_TIMEOUT);
        k_sleep(K_SECONDS(1));

        // Try again
        ret = modem_cmd_send_sync("AT+QIACT=1", MDM_PDP_TIMEOUT);
        retry_count++;
    }

    if(ret < 0) {

        LOG_ERR("PDP activation failed: %d", ret);
        modem_set_error(MODEM_ERROR_PDP_ACTIVATION_FAILED);
        modem_set_state(MODEM_STATE_REGISTERED);
        modem_notify_event(MODEM_EVENT_ERROR);
        return;
    }

    //Query PDP context info
    struct modem_cmd qiact_cmd[] = {
        MODEM_CMD("+QIACT: ", on_cmd_qiact_response, 1U, ""),
    };

    ret = modem_cmd_send_with_handler(qiact_cmd, ARRAY_SIZE(qiact_cmd),
                                       "AT+QIACT?", MDM_CMD_TIMEOUT);
    if(ret < 0) {

        LOG_WRN("Failed to query PDP context: %d", ret);
    }

    if(!mdata.pdp_active || strlen(mdata.pdp_ip_address) == 0) {

        LOG_ERR("PDP active but no IP address");
        modem_set_error(MODEM_ERROR_PDP_ACTIVATION_FAILED);
        modem_set_state(MODEM_STATE_REGISTERED);
        modem_notify_event(MODEM_EVENT_ERROR);
        return;
    }

    modem_set_state(MODEM_STATE_CONNECTED);

    //Notify with IP address
    modem_event_data_t event_data = {
        .event = MODEM_EVENT_PDP_ACTIVATED,
        .state = MODEM_STATE_CONNECTED,
        .error = MODEM_ERROR_NONE,
    };
    strncpy(event_data.data.pdp.ip_address, mdata.pdp_ip_address,
            sizeof(event_data.data.pdp.ip_address));

    modem_notify_event_with_data(&event_data);
    LOG_INF("Connected with IP: %s", mdata.pdp_ip_address);
}

void modem_disconnect_work_handler(struct k_work *work){

    int ret;
    LOG_INF("Disconnect work started");
    modem_set_state(MODEM_STATE_DISCONNECTING);

    //Deactivate PDP context
    ret = modem_cmd_send_sync("AT+QIDEACT=1", MDM_CMD_TIMEOUT);
    if (ret < 0) {
        LOG_WRN("PDP deactivation failed: %d", ret);
    }

    mdata.pdp_active = false;
    memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));

    modem_set_state(MODEM_STATE_REGISTERED);
    modem_notify_event(MODEM_EVENT_PDP_DEACTIVATED);
}

void modem_rssi_query_work_handler(struct k_work *work){

    struct modem_cmd csq_cmd[] = {
        MODEM_CMD("+CSQ: ", on_cmd_atcmdinfo_rssi_csq, 2U, ","),
    };

    int ret = modem_cmd_send_with_handler(csq_cmd, ARRAY_SIZE(csq_cmd),
                                           "AT+CSQ", MDM_CMD_TIMEOUT);
    if(ret < 0) {

        LOG_WRN("RSSI query failed: %d", ret);
    } else {
        /* Notify signal update */
        modem_event_data_t event_data = {
            .event = MODEM_EVENT_SIGNAL_UPDATE,
            .state = mdata.state,
            .error = MODEM_ERROR_NONE,
            .data.signal.rssi = mdata.mdm_rssi,
        };
        modem_notify_event_with_data(&event_data);
    }

    // Reschedule if still monitoring
    if(mdata.rssi_monitor_active) {
        k_work_schedule_for_queue(&modem_workq, &mdata.rssi_query_work,
                                   K_SECONDS(mdata.rssi_interval_sec));
    }
}

void modem_registration_work_handler(struct k_work *work) {

    //Query registration status
    struct modem_cmd reg_cmd[] = {
        MODEM_CMD("+CREG: ", on_cmd_creg, 2U, ","),
    };

    modem_cmd_send_with_handler(reg_cmd, ARRAY_SIZE(reg_cmd),
                                 "AT+CREG?", MDM_CMD_TIMEOUT);

    //If still searching, reschedule
    if (mdata.state == MODEM_STATE_SEARCHING) {
        k_work_schedule_for_queue(&modem_workq,
				  &mdata.registration_work,
                                   K_SECONDS(5));
    }
}

/*===========================================================================*/
/* RX Thread                                                                 */
/*===========================================================================*/

static void modem_rx(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    while (true) {
        modem_iface_uart_rx_wait(&mctx.iface, K_FOREVER);
        modem_cmd_handler_process(&mctx.cmd_handler, &mctx.iface);
    }
}

/*===========================================================================*/
/* Socket Offload Implementation                                             */
/*===========================================================================*/

static void socket_close(struct modem_socket *sock)
{
    char buf[sizeof("AT+QICLOSE=##")] = {0};

    snprintk(buf, sizeof(buf), "AT+QICLOSE=%d", sock->id);
    modem_cmd_send_sync(buf, MDM_CMD_TIMEOUT);
    modem_socket_put(&mdata.socket_config, sock->sock_fd);
}

static ssize_t send_socket_data(struct modem_socket *sock,
                                 const struct sockaddr *dst_addr,
                                 struct modem_cmd *handler_cmds,
                                 size_t handler_cmds_len,
                                 const char *buf, size_t buf_len,
                                 k_timeout_t timeout)
{
    int ret;
    char send_buf[sizeof("AT+QISEND=##,####")] = {0};
    char ctrlz = 0x1A;

    if (buf_len > MDM_MAX_DATA_LENGTH) {
        buf_len = MDM_MAX_DATA_LENGTH;
    }

    mdata.sock_written = buf_len;
    snprintk(send_buf, sizeof(send_buf), "AT+QISEND=%d,%ld",
             sock->id, (long)buf_len);

    (void)k_sem_take(&mdata.cmd_handler_data.sem_tx_lock, K_FOREVER);
    k_sem_reset(&mdata.sem_tx_ready);

    ret = modem_cmd_send_nolock(&mctx.iface, &mctx.cmd_handler,
                                 NULL, 0U, send_buf, NULL, K_NO_WAIT);
    if (ret < 0) {
        goto exit;
    }

    ret = modem_cmd_handler_update_cmds(&mdata.cmd_handler_data,
                                         handler_cmds, handler_cmds_len, true);
    if (ret < 0) {
        goto exit;
    }

    /* Wait for '>' */
    ret = k_sem_take(&mdata.sem_tx_ready, K_MSEC(5000));
    if (ret < 0) {
        LOG_DBG("Timeout waiting for tx prompt");
        goto exit;
    }

    modem_cmd_send_data_nolock(&mctx.iface, buf, buf_len);
    modem_cmd_send_data_nolock(&mctx.iface, &ctrlz, 1);

    k_sem_reset(&mdata.sem_response);
    ret = k_sem_take(&mdata.sem_response, timeout);
    if (ret < 0) {
        LOG_DBG("No send response");
        goto exit;
    }

    ret = modem_cmd_handler_get_error(&mdata.cmd_handler_data);
    if (ret != 0) {
        LOG_DBG("Send failed");
    }

exit:
    (void)modem_cmd_handler_update_cmds(&mdata.cmd_handler_data, NULL, 0U, false);
    k_sem_give(&mdata.cmd_handler_data.sem_tx_lock);

    if (ret < 0) {
        return ret;
    }

    return mdata.sock_written;
}

static ssize_t offload_sendto(void *obj, const void *buf, size_t len,
                               int flags, const struct sockaddr *to,
                               socklen_t tolen)
{
    int ret;
    struct modem_socket *sock = (struct modem_socket *)obj;

    struct modem_cmd cmd[] = {
        MODEM_CMD_DIRECT(">", on_cmd_tx_ready),
        MODEM_CMD("SEND OK", on_cmd_send_ok, 0, ","),
        MODEM_CMD("SEND FAIL", on_cmd_send_fail, 0, ","),
    };

    if (!buf || len == 0) {
        errno = EINVAL;
        return -1;
    }

    if (sock->ip_proto == IPPROTO_UDP) {
        errno = ENOTSUP;
        return -1;
    }

    if (!sock->is_connected) {
        errno = ENOTCONN;
        return -1;
    }

    ret = send_socket_data(sock, to, cmd, ARRAY_SIZE(cmd), buf, len,
                           MDM_CMD_TIMEOUT);
    if (ret < 0) {
        errno = -ret;
        return -1;
    }

    errno = 0;
    return ret;
}

static ssize_t offload_recvfrom(void *obj, void *buf, size_t len,
                                 int flags, struct sockaddr *from,
                                 socklen_t *fromlen)
{
    struct modem_socket *sock = (struct modem_socket *)obj;
    char sendbuf[sizeof("AT+QIRD=##,####")] = {0};
    int ret;
    struct socket_read_data sock_data;

    struct modem_cmd data_cmd[] = {
        MODEM_CMD("+QIRD: ", on_cmd_sock_readdata, 0U, ""),
    };

    if (!buf || len == 0) {
        errno = EINVAL;
        return -1;
    }

    if (flags & ZSOCK_MSG_PEEK) {
        errno = ENOTSUP;
        return -1;
    }

    if (!(flags & ZSOCK_MSG_DONTWAIT)) {
        if (sock->packet_sizes[0] == 0) {
            modem_socket_wait_data(&mdata.socket_config, sock);
        }
    }

    snprintk(sendbuf, sizeof(sendbuf), "AT+QIRD=%d,%zd", sock->id, len);

    memset(&sock_data, 0, sizeof(sock_data));
    sock_data.recv_buf = buf;
    sock_data.recv_buf_len = len;
    sock_data.recv_addr = from;
    sock->data = &sock_data;
    mdata.sock_fd = sock->sock_fd;

    ret = modem_cmd_send_with_handler(data_cmd, ARRAY_SIZE(data_cmd),
                                       sendbuf, MDM_CMD_TIMEOUT);
    if (ret < 0) {
        errno = -ret;
        ret = -1;
        goto exit;
    }

    if (from && fromlen) {
        *fromlen = sizeof(sock->dst);
        memcpy(from, &sock->dst, *fromlen);
    }

    errno = 0;
    ret = sock_data.recv_read_len;

exit:
    sock->data = NULL;
    return ret;
}

static ssize_t offload_read(void *obj, void *buffer, size_t count)
{
    return offload_recvfrom(obj, buffer, count, 0, NULL, 0);
}

static ssize_t offload_write(void *obj, const void *buffer, size_t count)
{
    return offload_sendto(obj, buffer, count, 0, NULL, 0);
}

static int offload_ioctl(void *obj, unsigned int request, va_list args)
{
    switch (request) {
    case ZFD_IOCTL_POLL_PREPARE: {
        struct zsock_pollfd *pfd;
        struct k_poll_event **pev;
        struct k_poll_event *pev_end;

        pfd = va_arg(args, struct zsock_pollfd *);
        pev = va_arg(args, struct k_poll_event **);
        pev_end = va_arg(args, struct k_poll_event *);

        return modem_socket_poll_prepare(&mdata.socket_config, obj,
                                          pfd, pev, pev_end);
    }
    case ZFD_IOCTL_POLL_UPDATE: {
        struct zsock_pollfd *pfd;
        struct k_poll_event **pev;

        pfd = va_arg(args, struct zsock_pollfd *);
        pev = va_arg(args, struct k_poll_event **);

        return modem_socket_poll_update(obj, pfd, pev);
    }
    default:
        errno = EINVAL;
        return -1;
    }
}

static int offload_connect(void *obj, const struct sockaddr *addr,
                            socklen_t addrlen)
{
    struct modem_socket *sock = (struct modem_socket *)obj;
    uint16_t dst_port = 0;
    char *protocol = "TCP";
    struct modem_cmd cmd[] = {
        MODEM_CMD("+QIOPEN: ", on_cmd_atcmdinfo_sockopen, 2U, ","),
    };
    char buf[128] = {0};
    int ret;
    char ip_str[NET_IPV6_ADDR_LEN];

    /* Verify modem is connected */
    if (mdata.state != MODEM_STATE_CONNECTED) {
        LOG_ERR("Modem not connected");
        errno = ENETUNREACH;
        return -1;
    }

    if (modem_socket_is_allocated(&mdata.socket_config, sock) == false) {
        LOG_ERR("Invalid socket_id(%d)", sock->id);
        errno = EINVAL;
        return -1;
    }

    if (sock->is_connected == true) {
        LOG_ERR("Socket already connected");
        errno = EISCONN;
        return -1;
    }

    if (addr->sa_family == AF_INET6) {
        dst_port = ntohs(net_sin6(addr)->sin6_port);
    } else if (addr->sa_family == AF_INET) {
        dst_port = ntohs(net_sin(addr)->sin_port);
    }

    if (sock->ip_proto == IPPROTO_UDP) {
        errno = ENOTSUP;
        return -1;
    }

    k_sem_reset(&mdata.sem_sock_conn);

    ret = modem_context_sprint_ip_addr(addr, ip_str, sizeof(ip_str));
    if (ret != 0) {
        LOG_ERR("IP format error: %d", ret);
        socket_close(sock);
        errno = -ret;
        return -1;
    }

    snprintk(buf, sizeof(buf), "AT+QIOPEN=%d,%d,\"%s\",\"%s\",%d,0,0",
             1, sock->id, protocol, ip_str, dst_port);

    ret = modem_cmd_send_sync(buf, K_SECONDS(1));
    if (ret < 0) {
        LOG_ERR("%s ret:%d", buf, ret);
        socket_close(sock);
        errno = -ret;
        return -1;
    }

    ret = modem_cmd_handler_update_cmds(&mdata.cmd_handler_data,
                                         cmd, ARRAY_SIZE(cmd), true);
    if (ret < 0) {
        goto exit;
    }

    ret = k_sem_take(&mdata.sem_sock_conn, MDM_CMD_CONN_TIMEOUT);
    if (ret < 0) {
        LOG_ERR("Socket open timeout");
        socket_close(sock);
        goto exit;
    }

    ret = modem_cmd_handler_get_error(&mdata.cmd_handler_data);
    if (ret != 0) {
        LOG_ERR("Socket open failed");
        socket_close(sock);
        goto exit;
    }

    sock->is_connected = true;
    errno = 0;
    return 0;

exit:
    (void)modem_cmd_handler_update_cmds(&mdata.cmd_handler_data, NULL, 0U, false);
    errno = -ret;
    return -1;
}

static int offload_close(void *obj)
{
    struct modem_socket *sock = (struct modem_socket *)obj;

    if (modem_socket_is_allocated(&mdata.socket_config, sock) == false) {
        return 0;
    }

    if (sock->is_connected) {
        socket_close(sock);
    }

    return 0;
}

static ssize_t offload_sendmsg(void *obj, const struct msghdr *msg, int flags)
{
    ssize_t sent = 0;
    int rc;

    for (int i = 0; i < msg->msg_iovlen; i++) {
        const char *buf = msg->msg_iov[i].iov_base;
        size_t len = msg->msg_iov[i].iov_len;

        while (len > 0) {
            rc = offload_sendto(obj, buf, len, flags,
                                msg->msg_name, msg->msg_namelen);
            if (rc < 0) {
                if (rc == -EAGAIN) {
                    k_sleep(K_MSEC(100));
                } else {
                    sent = rc;
                    break;
                }
            } else {
                sent += rc;
                buf += rc;
                len -= rc;
            }
        }
    }

    return sent;
}

static const struct socket_op_vtable offload_socket_fd_op_vtable = {
    .fd_vtable = {
        .read = offload_read,
        .write = offload_write,
        .close = offload_close,
        .ioctl = offload_ioctl,
    },
    .bind = NULL,
    .connect = offload_connect,
    .sendto = offload_sendto,
    .recvfrom = offload_recvfrom,
    .listen = NULL,
    .accept = NULL,
    .sendmsg = offload_sendmsg,
    .getsockopt = NULL,
    .setsockopt = NULL,
};

static bool offload_is_supported(int family, int type, int proto)
{
    if (family != AF_INET && family != AF_INET6) {
        return false;
    }
    if (type != SOCK_STREAM) {
        return false;
    }
    if (proto != IPPROTO_TCP) {
        return false;
    }
    return true;
}

static int offload_socket(int family, int type, int proto)
{
    int ret;

    ret = modem_socket_get(&mdata.socket_config, family, type, proto);
    if (ret < 0) {
        errno = -ret;
        return -1;
    }

    errno = 0;
    return ret;
}

/*===========================================================================*/
/* Network Interface                                                         */
/*===========================================================================*/

static void modem_net_iface_init(struct net_if *iface)
{
    const struct device *dev = net_if_get_device(iface);
    struct modem_data *data = dev->data;

    net_if_set_link_addr(iface, modem_get_mac(dev),
                         sizeof(data->mac_addr), NET_LINK_ETHERNET);
    data->net_iface = iface;

    net_if_socket_offload_set(iface, offload_socket);
}

static struct offloaded_if_api api_funcs = {
    .iface_api.init = modem_net_iface_init,
};

/*===========================================================================*/
/* Public API Implementation                                                 */
/*===========================================================================*/

int modem_power_on(void) {

    if(!mdata.initialized) {

        return -ENODEV;
    }
    if(mdata.state != MODEM_STATE_OFF &&
        mdata.state != MODEM_STATE_ERROR) {
        LOG_WRN("Modem not in OFF state");
        return -EBUSY;
    }
    k_work_submit_to_queue(&modem_workq, &mdata.power_on_work);
    return 0;
}

int modem_power_off(void) {

    if(!mdata.initialized) {

        return -ENODEV;
    }

    if(mdata.state == MODEM_STATE_OFF ||
        mdata.state == MODEM_STATE_POWERING_OFF) {
        return -EALREADY;
    }
    k_work_submit_to_queue(&modem_workq, &mdata.power_off_work);
    return 0;
}

int modem_connect(void){

    if(!mdata.initialized || !mdata.powered_on) {
        return -ENODEV;
    }

    if(mdata.state == MODEM_STATE_CONNECTED) {
        return -EALREADY;
    }

    if(mdata.state != MODEM_STATE_REGISTERED) {

        LOG_ERR("Must be registered before connecting");
        return -ENOTCONN;
    }

    k_work_submit_to_queue(&modem_workq, &mdata.connect_work);
    return 0;
}

int modem_disconnect(void) {

    if(!mdata.initialized || !mdata.powered_on) {

        return -ENODEV;
    }

    if(mdata.state != MODEM_STATE_CONNECTED) {

        return -ENOTCONN;
    }
    k_work_submit_to_queue(&modem_workq, &mdata.disconnect_work);
    return 0;
}


modem_state_t modem_get_state(void) {

    return mdata.state;
}

int modem_get_status(modem_status_t *status) {


    k_mutex_lock(&mdata.state_mutex, K_FOREVER);

    status->state = mdata.state;
    status->last_error = mdata.last_error;

    /* Info */
    strncpy(status->info.manufacturer, mdata.mdm_manufacturer,
            sizeof(status->info.manufacturer));
    strncpy(status->info.model, mdata.mdm_model,
            sizeof(status->info.model));
    strncpy(status->info.revision, mdata.mdm_revision,
            sizeof(status->info.revision));
    strncpy(status->info.firmware, mdata.mdm_firmware,
            sizeof(status->info.firmware));
    strncpy(status->info.imei, mdata.mdm_imei,
            sizeof(status->info.imei));

    /* SIM */
    status->sim.ready = mdata.sim_ready;
    strncpy(status->sim.status, mdata.mdm_sim_status,
            sizeof(status->sim.status));
#if defined(CONFIG_MODEM_SIM_NUMBERS)
    strncpy(status->sim.imsi, mdata.mdm_imsi,
            sizeof(status->sim.imsi));
    strncpy(status->sim.iccid, mdata.mdm_iccid,
            sizeof(status->sim.iccid));
#endif

    /* Network */
    status->network.registration = mdata.registration;
    status->network.rssi = mdata.mdm_rssi;

    /* Signal bars calculation */
    if (mdata.mdm_rssi >= -70) {
        status->network.signal_bars = 5;
    } else if (mdata.mdm_rssi >= -85) {
        status->network.signal_bars = 4;
    } else if (mdata.mdm_rssi >= -100) {
        status->network.signal_bars = 3;
    } else if (mdata.mdm_rssi >= -110) {
        status->network.signal_bars = 2;
    } else if (mdata.mdm_rssi >= -120) {
        status->network.signal_bars = 1;
    } else {
        status->network.signal_bars = 0;
    }

    /* PDP */
    status->pdp.active = mdata.pdp_active;
    status->pdp.context_id = mdata.pdp_context_id;
    status->pdp.type = mdata.pdp_type;
    strncpy(status->pdp.ip_address, mdata.pdp_ip_address,
            sizeof(status->pdp.ip_address));

    k_mutex_unlock(&mdata.state_mutex);

    return 0;
}

int modem_get_info(modem_info_t *info) {

    strncpy(info->manufacturer, mdata.mdm_manufacturer,
            sizeof(info->manufacturer));
    strncpy(info->model, mdata.mdm_model, sizeof(info->model));
    strncpy(info->revision, mdata.mdm_revision, sizeof(info->revision));
    strncpy(info->firmware, mdata.mdm_firmware, sizeof(info->firmware));
    strncpy(info->imei, mdata.mdm_imei, sizeof(info->imei));

    return 0;
}

int modem_get_rssi(int16_t *rssi) {

    *rssi = mdata.mdm_rssi;
    return 0;
}

modem_reg_status_t modem_get_registration(void){

    return mdata.registration;
}

bool modem_is_connected(void) {

    return (mdata.state == MODEM_STATE_CONNECTED && mdata.pdp_active);
}

int modem_get_ip_address(char *ip_buf, size_t ip_buf_len) {


    if(!mdata.pdp_active) {
        return -ENOTCONN;
    }

    strncpy(ip_buf, mdata.pdp_ip_address, ip_buf_len);
    ip_buf[ip_buf_len - 1] = '\0';

    return 0;
}

int modem_rssi_monitor_start(uint32_t interval_sec) {

    if(!mdata.initialized || !mdata.powered_on) {
        return -ENODEV;
    }

    mdata.rssi_interval_sec = interval_sec;
    mdata.rssi_monitor_active = true;

    k_work_schedule_for_queue(&modem_workq, &mdata.rssi_query_work,
                               K_SECONDS(interval_sec));

    LOG_INF("RSSI monitoring started (interval=%ds)", interval_sec);
    return 0;
}

int modem_rssi_monitor_stop(void) {

    mdata.rssi_monitor_active = false;
    k_work_cancel_delayable(&mdata.rssi_query_work);

    LOG_INF("RSSI monitoring stopped");
    return 0;
}

int modem_register_callback(modem_event_callback_t callback, void *user_data) {

    mdata.event_callback = callback;
    mdata.callback_user_data = user_data;
    return 0;
}

int modem_unregister_callback(void) {

    mdata.event_callback = NULL;
    mdata.callback_user_data = NULL;
    return 0;
}

/*===========================================================================*/
/* Driver Initialization (Infrastructure Only)                               */
/*===========================================================================*/

static int modem_init(const struct device *dev) {

    int ret;
    ARG_UNUSED(dev);

    LOG_INF("Initializing Quectel BG9x driver");

    /* Initialize state */
    memset(&mdata, 0, sizeof(mdata));
    mdata.state = MODEM_STATE_OFF;
    mdata.registration = MODEM_REG_NOT_REGISTERED;
    mdata.mdm_rssi = -1000;

    /* Initialize synchronization */
#if !DT_INST_NODE_HAS_PROP(0, mdm_reset_gpios)
    k_sem_init(&mdata.sem_pin_busy, 1, 1);
#endif
    k_sem_init(&mdata.sem_response, 0, 1);
    k_sem_init(&mdata.sem_tx_ready, 0, 1);
    k_sem_init(&mdata.sem_sock_conn, 0, 1);
    k_sem_init(&mdata.sem_state_change, 0, 1);
    k_mutex_init(&mdata.state_mutex);

    /* Start work queue */
    k_work_queue_start(&modem_workq, modem_workq_stack,
                       K_KERNEL_STACK_SIZEOF(modem_workq_stack),
                       K_PRIO_COOP(7), NULL);

    /* Initialize work items */
    k_work_init(&mdata.power_on_work, modem_power_on_work_handler);
    k_work_init(&mdata.power_off_work, modem_power_off_work_handler);
    k_work_init(&mdata.connect_work, modem_connect_work_handler);
    k_work_init(&mdata.disconnect_work, modem_disconnect_work_handler);
    k_work_init_delayable(&mdata.rssi_query_work, modem_rssi_query_work_handler);
    k_work_init_delayable(&mdata.registration_work, modem_registration_work_handler);

    /* Socket config */
    ret = modem_socket_init(&mdata.socket_config, &mdata.sockets[0],
                            ARRAY_SIZE(mdata.sockets), MDM_BASE_SOCKET_NUM,
                            true, &offload_socket_fd_op_vtable);
    if (ret < 0) {
        LOG_ERR("Socket init failed: %d", ret);
        goto error;
    }

    /* Command handler setup */
    const struct modem_cmd_handler_config cmd_handler_config = {
        .match_buf = &mdata.cmd_match_buf[0],
        .match_buf_len = sizeof(mdata.cmd_match_buf),
        .buf_pool = &mdm_recv_pool,
        .alloc_timeout = BUF_ALLOC_TIMEOUT,
        .eol = "\r\n",
        .user_data = NULL,
        .response_cmds = response_cmds,
        .response_cmds_len = ARRAY_SIZE(response_cmds),
        .unsol_cmds = unsol_cmds,
        .unsol_cmds_len = ARRAY_SIZE(unsol_cmds),
    };

    ret = modem_cmd_handler_init(&mctx.cmd_handler, &mdata.cmd_handler_data,
                                  &cmd_handler_config);
    if (ret < 0) {
        LOG_ERR("Command handler init failed: %d", ret);
        goto error;
    }

    /* UART interface */
    const struct modem_iface_uart_config uart_config = {
        .rx_rb_buf = &mdata.iface_rb_buf[0],
        .rx_rb_buf_len = sizeof(mdata.iface_rb_buf),
        .dev = MDM_UART_DEV,
        .hw_flow_control = DT_PROP(MDM_UART_NODE, hw_flow_control),
    };

    ret = modem_iface_uart_init(&mctx.iface, &mdata.iface_data, &uart_config);
    if (ret < 0) {
        LOG_ERR("UART init failed: %d", ret);
        goto error;
    }

    /* Modem data storage */
    mctx.data_manufacturer = mdata.mdm_manufacturer;
    mctx.data_model = mdata.mdm_model;
    mctx.data_revision = mdata.mdm_revision;
    mctx.data_imei = mdata.mdm_imei;
#if defined(CONFIG_MODEM_SIM_NUMBERS)
    mctx.data_imsi = mdata.mdm_imsi;
    mctx.data_iccid = mdata.mdm_iccid;
#endif
    mctx.data_rssi = &mdata.mdm_rssi;

    /* GPIO setup */
    ret = gpio_pin_configure_dt(&power_gpio, GPIO_OUTPUT_LOW);
    if (ret < 0) {
        LOG_ERR("Power GPIO config failed: %d", ret);
        goto error;
    }

#if DT_INST_NODE_HAS_PROP(0, mdm_reset_gpios)
    ret = gpio_pin_configure_dt(&reset_gpio, GPIO_OUTPUT_LOW);
    if (ret < 0) {
        LOG_ERR("Reset GPIO config failed: %d", ret);
        goto error;
    }
#endif

#if DT_INST_NODE_HAS_PROP(0, mdm_dtr_gpios)
    ret = gpio_pin_configure_dt(&dtr_gpio, GPIO_OUTPUT_LOW);
    if (ret < 0) {
        LOG_ERR("DTR GPIO config failed: %d", ret);
        goto error;
    }
#endif

#if DT_INST_NODE_HAS_PROP(0, mdm_wdisable_gpios)
    ret = gpio_pin_configure_dt(&wdisable_gpio, GPIO_OUTPUT_LOW);
    if (ret < 0) {
        LOG_ERR("WDisable GPIO config failed: %d", ret);
        goto error;
    }
#endif

    /* Modem context registration */
    mctx.driver_data = &mdata;
    ret = modem_context_register(&mctx);
    if (ret < 0) {
        LOG_ERR("Modem context register failed: %d", ret);
        goto error;
    }

    /* Start RX thread */
    k_thread_create(&modem_rx_thread, modem_rx_stack,
                    K_KERNEL_STACK_SIZEOF(modem_rx_stack),
                    modem_rx, NULL, NULL, NULL,
                    K_PRIO_COOP(7), 0, K_NO_WAIT);
    k_thread_name_set(&modem_rx_thread, "modem_rx");

    mdata.initialized = true;

    LOG_INF("Quectel BG9x driver initialized (modem OFF)");
    LOG_INF("Call modem_power_on() to start modem");

    return 0;

error:
    return ret;
}

/*===========================================================================*/
/* Device Registration                                                       */
/*===========================================================================*/

NET_DEVICE_DT_INST_OFFLOAD_DEFINE(0, modem_init, NULL,
                                   &mdata, NULL,
                                   CONFIG_MODEM_QUECTEL_BG9X_INIT_PRIORITY,
                                   &api_funcs, MDM_MAX_DATA_LENGTH);

NET_SOCKET_OFFLOAD_REGISTER(quectel_bg9x, CONFIG_NET_SOCKETS_OFFLOAD_PRIORITY,
                             AF_UNSPEC, offload_is_supported, offload_socket);


