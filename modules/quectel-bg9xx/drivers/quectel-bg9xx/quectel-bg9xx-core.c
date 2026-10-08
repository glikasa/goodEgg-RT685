/*
 * Copyright (c) 2020 Analog Life LLC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>

#include "modem_cmd_handler.h"
#include "quectel-bg9xx.h"
#include "quectel-bg9xx-socket.h"

#define DT_DRV_COMPAT quectel_bg9xx

LOG_MODULE_REGISTER(modem_core, CONFIG_MODEM_LOG_LEVEL);

static int on_cmd_qcfg_roamservice(struct modem_cmd_handler_data *data,
                                   uint16_t len, uint8_t **argv, uint16_t argc)
{
	/* Response format: +QCFG: "roamservice",<roam_mode> */
	if (argc < 1) {
		return 0;
	}

	int roam_mode = atoi((char *)argv[0]);
	const char *mode_str;

	switch (roam_mode) {
	case 1:   mode_str = "DISABLED (1)"; break;
	case 2:   mode_str = "ENABLED (2)"; break;
	case 255: mode_str = "AUTO MODE (255)"; break;
	default:  mode_str = "UNKNOWN"; break;
	}

	LOG_INF("[QCFG] Roaming Service Mode: %s", mode_str);

	if (roam_mode == 1) {
		LOG_WRN("Roaming is explicitly DISABLED on modem! Cellular attach to roaming towers will fail.");
	}

	return 0;
}

int query_roaming_service_status(void)
{
	int ret;

	static const struct setup_cmd roam_cmds[] = {
		SETUP_CMD("AT+QCFG=\"roamservice\"", "+QCFG: \"roamservice\",",
			  on_cmd_qcfg_roamservice, 1U, ","),
	};

	ret = modem_cmd_handler_setup_cmds(&mctx.iface, &mctx.cmd_handler,
					    roam_cmds, ARRAY_SIZE(roam_cmds),
					    &mdata.sem_response, MDM_CMD_TIMEOUT);
	if (ret < 0) {
		LOG_ERR("Failed to query roamservice setting: %d", ret);
		return ret;
	}

	return 0;
}
/* -------------------------------------------------------------------------
 * Response Callbacks (Parse & Log directly, zero memory allocation)
 * ------------------------------------------------------------------------- */
MODEM_CMD_DEFINE(on_cmd_cgreg) 
{
	/* Response: +CGREG: <n>,<stat>[,<lac>,<ci>[,<AcT>]] */
	if (argc < 2) {
		return 0;
	}

	int stat = atoi(argv[1]);
	const char *stat_str;

	switch (stat) {
	case 0: stat_str = "Not registered"; break;
	case 1: stat_str = "Registered (Home)"; break;
	case 2: stat_str = "Searching/Attaching"; break;
	case 3: stat_str = "Registration Denied"; break;
	case 4: stat_str = "Unknown"; break;
	case 5: stat_str = "Registered (Roaming)"; break;
	default: stat_str = "Invalid"; break;
	}

	/* Optional <AcT> field present when <n>=2 */
	if (argc >= 5) {
		int act = atoi(argv[4]);
		const char *act_str = (act == 0) ? "GSM" :
				      (act == 2) ? "UTRAN" :
				      (act == 3) ? "GSM/EGPRS" :
				      (act == 7) ? "E-UTRAN (LTE)" : "Other";

		LOG_INF("[CGREG] Stat: %d (%s) | AcT: %s (%d)", stat, stat_str, act_str, act);
	} else {
		LOG_INF("[CGREG] Stat: %d (%s)", stat, stat_str);
	}

	return 0;
}

MODEM_CMD_DEFINE(on_cmd_cereg)
{
    if (argc < 1) {
        return 0;
    }

    /* When AT+CEREG=1 URC fires, argv[0] contains <stat>. 
     * When responding to a query, argv[0] is <n> and argv[1] is <stat>. */
    int stat = (argc >= 2) ? atoi(argv[1]) : atoi(argv[0]);
    LOG_INF("CEREG URC Event: Stat=%d", stat);

    modem_ievt_t ievt;
    switch (stat) {
    case 0:
        mdata.registration = MODEM_REG_NOT_REGISTERED;
        ievt = IEVT_REG_LOST;
        break;
    case 1:
        mdata.registration = MODEM_REG_REGISTERED_HOME;
        ievt = IEVT_REG_HOME;
        break;
    case 2:
        mdata.registration = MODEM_REG_SEARCHING;
        ievt = IEVT_REG_SEARCHING;
        break;
    case 3:
        mdata.registration = MODEM_REG_DENIED;
        ievt = IEVT_REG_DENIED;
        break;
    case 5:
        mdata.registration = MODEM_REG_REGISTERED_ROAMING;
        ievt = IEVT_REG_ROAMING;
        break;
    default:
        mdata.registration = MODEM_REG_UNKNOWN;
        ievt = IEVT_REG_LOST;
        break;
    }
    modem_post_internal_event(ievt);
    return 0;
}

MODEM_CMD_DEFINE(on_cmd_cgatt)
{
	/* +CGATT: <state> */
	if (argc >= 1) {
		int state = atoi(argv[0]);
		LOG_INF("[CGATT] Packet Domain Attach Status: %s (%d)",
			state == 1 ? "ATTACHED" : "DETACHED", state);
	}
	return 0;
}

MODEM_CMD_DEFINE(on_cmd_cgdcont)
{

    /* Response: +CGDCONT: <cid>,<PDP_type>,<APN>,<PDP_addr>,<data_comp>,<head_comp>,<IPv4_addr_alloc>,<request_type> */
	if (argc < 3) {
		return 0;
	}

	const char *cid = argv[0];
	const char *pdp_type = argv[1];
	const char *apn = (argv[2][0] != '\0' && strcmp((char *)argv[2], "\"\"") != 0) 
			  ? (char *)argv[2] : "[NONE/DEFAULT]";

	/* Optional <PDP_addr> parameter at argv[3] */
	const char *pdp_addr = (argc >= 4 && argv[3][0] != '\0' && strcmp((char *)argv[3], "\"\"") != 0) 
			       ? (char *)argv[3] : "0.0.0.0";

	LOG_INF("[CGDCONT] CID: %s | Type: %s | APN: %s | Addr: %s",
		cid, pdp_type, apn, pdp_addr);

	return 0;
}

MODEM_CMD_DEFINE(on_cmd_qicsgp)
{
	/* +QICSGP: <context_type>,"<APN>","<user>","<pass>",<auth> */
	if (argc >= 5) {
		int auth = atoi(argv[4]);
		LOG_INF("[QICSGP] Type: %s | APN: %s | Auth Mode: %s (%d)",
			argv[0], argv[1],
			auth == 0 ? "NONE" : auth == 1 ? "PAP" : auth == 2 ? "CHAP" : "PAP/CHAP",
			auth);
	}
	return 0;
}


MODEM_CMD_DEFINE(on_cmd_qiact)
{
    char buf[64];
    size_t out_len;
    char *p;
    int state;

    out_len = net_buf_linearize(buf, sizeof(buf) - 1, data->rx_buf, 0, len);
    buf[out_len] = '\0';

    p = buf;
    while (*p == ' ') p++;

    /* Parse context ID */
    mdata.pdp_context_id = atoi(p);

    /* Find state */
    p = strchr(p, ',');
    if (!p) return -EINVAL;
    p++;
    state = atoi(p);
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

MODEM_CMD_DEFINE(on_cmd_cops)
{
	/* Response format: +COPS: <mode>[,<format>[,<oper>][,<Act>]] */
	if (argc < 1) {
		return 0;
	}

	int mode = atoi(argv[0]);
	const char *mode_str;

	switch (mode) {
	case 0: mode_str = "Automatic"; break;
	case 1: mode_str = "Manual"; break;
	case 2: mode_str = "Deregistered"; break;
	case 3: mode_str = "Set Format Only"; break;
	case 4: mode_str = "Manual/Automatic"; break;
	default: mode_str = "Unknown"; break;
	}

	/* If no operator is selected, modem returns only <mode> */
	if (argc < 3) {
		LOG_INF("[COPS] Mode: %s (%d) | No Operator Selected", mode_str, mode);
		return 0;
	}

	const char *oper = argv[2];
	const char *act_str = "N/A";

	if (argc >= 4) {
		int act = atoi(argv[3]);
		switch (act) {
		case 0:   act_str = "GSM"; break;
		case 2:   act_str = "UTRAN (3G)"; break;
		case 3:   act_str = "GSM W/EGPRS"; break;
		case 4:   act_str = "UTRAN W/HSDPA"; break;
		case 5:   act_str = "UTRAN W/HSUPA"; break;
		case 6:   act_str = "UTRAN HSDPA/HSUPA"; break;
		case 7:   act_str = "E-UTRAN (LTE)"; break;
		case 100: act_str = "CDMA"; break;
		default:  act_str = "Unknown"; break;
		}
	}

	LOG_INF("[COPS] Mode: %s (%d) | Operator: %s | Access Tech: %s",
		mode_str, mode, oper, act_str);

	return 0;
}

/*===========================================================================*/
/* Dual (U)SIM Card Switch (AT+QDSIM) Handler & API                          */
/*===========================================================================*/

/* Handler: +QDSIM: <slot> */
MODEM_CMD_DEFINE(on_cmd_qdsim)
{
    /*
     * The response string is +QDSIM: <slot>
     * argv[0] contains the <slot> integer string
     */
    if (argc >= 1) {

        int sim_slot = modem_atoi((const char *)argv[0], -1, "sim_slot", __func__);
        LOG_INF("QDSIM response sim slot: %d", sim_slot);
    } else {

        LOG_ERR("Invalid arguments for QDSIM response");
        return -EINVAL;
    }
    return 0;
}

/**
 * @brief Synchronously query the active (U)SIM card slot.
 *
 * @param slot Pointer to store the retrieved SIM slot (0 = Slot 1, 1 = Slot 2).
 * @return 0 on success, negative errno code on failure.
 */
int modem_get_sim_slot(){

    struct modem_cmd qdsim_cmd[] = {
        MODEM_CMD("+QDSIM: ", on_cmd_qdsim, 1U, ""),
    };
    return modem_cmd_send_with_handler(qdsim_cmd, 
			ARRAY_SIZE(qdsim_cmd), 
			"AT+QDSIM?", 
			MDM_CMD_TIMEOUT);
}

/**
 * @brief Synchronously set the active (U)SIM card slot.
 * 
 * Note: The configuration is saved automatically to NVRAM. 
 * The new SIM selection takes effect ONLY after the module is restarted.
 *
 * @param slot 0 to select SIM slot 1, 1 to select SIM slot 2.
 * @return 0 on success, negative errno code on failure.
 */
int modem_set_sim_slot(int slot){

    char cmd[32];
    int ret;
    /* Format the command */
    snprintk(cmd, sizeof(cmd), "AT+QDSIM=%d", slot);

    /* Send execution command */
    ret = modem_cmd_send_sync(cmd, MDM_CMD_TIMEOUT);
    if (ret < 0) {
        LOG_ERR("Failed to set SIM slot (AT+QDSIM): %d", ret);
        return ret;
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Command Array & Execution
 * ------------------------------------------------------------------------- */

int run_modem_diagnostics(void)
{
	int ret;

	static const struct setup_cmd diag_cmds[] = {
        SETUP_CMD("AT+COPS?", "+COPS: ", on_cmd_cops, 1U, ","),
		// SETUP_CMD("AT+CREG?",  "+CREG: ",  on_cmd_cregs,    1U, ","),
		// SETUP_CMD("AT+CGREG?", "+CGREG: ", on_cmd_cgreg,   1U, ","),
		// SETUP_CMD("AT+CEREG?", "+CEREG: ", on_cmd_cereg,   1U, ","),
		SETUP_CMD("AT+CGATT?", "+CGATT: ", on_cmd_cgatt,   1U, ","),
		SETUP_CMD("AT+CGDCONT?", "+CGDCONT: ", on_cmd_cgdcont, 3U, ","),
		SETUP_CMD("AT+QICSGP=1", "+QICSGP: ", on_cmd_qicsgp,  1U, ","),
		SETUP_CMD("AT+QIACT?", "+QIACT: ", on_cmd_qiact,   1U, ","),
	};

	ret = modem_cmd_handler_setup_cmds(&mctx.iface, &mctx.cmd_handler,
					    diag_cmds, ARRAY_SIZE(diag_cmds),
					    &mdata.sem_response, MDM_CMD_TIMEOUT);
	if (ret < 0) {
		LOG_ERR("Modem diagnostics failed: %d", ret);
		return ret;
	}
	return 0;
}


/*===========================================================================*/
/* Global Instances                                                          */
/*===========================================================================*/

struct modem_data mdata;
struct modem_context mctx;

/*===========================================================================*/
/* Thread Stacks                                                             */
/*===========================================================================*/

static struct k_thread modem_rx_thread;
static K_KERNEL_STACK_DEFINE(modem_rx_stack, CONFIG_MODEM_QUECTEL_BG9X_RX_STACK_SIZE);

NET_BUF_POOL_DEFINE(mdm_recv_pool, MDM_RECV_MAX_BUF, MDM_RECV_BUF_SIZE, 0, NULL);

/*===========================================================================*/
/* GPIO Specifications                                                       */
/*===========================================================================*/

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

/*===========================================================================*/
/* Utility Functions                                                         */
/*===========================================================================*/

int modem_atoi(const char *s, int err_value, const char *desc, const char *func){

    int ret;
    char *endptr;
    ret = (int)strtol(s, &endptr, 10);
    if(!endptr || *endptr != '\0') {
        LOG_ERR("bad %s '%s' in %s", desc, s, func);
        return err_value;
    }
    return ret;
}

/*===========================================================================*/
/* Command Helpers                                                           */
/*===========================================================================*/

int modem_cmd_send_sync(const char *cmd, k_timeout_t timeout){

    LOG_DBG("TX: %s", cmd);
    return modem_cmd_send(&mctx.iface, &mctx.cmd_handler,
                          NULL, 0U, cmd,
                          &mdata.sem_response, timeout);
}

int modem_cmd_send_with_handler(const struct modem_cmd *cmds,
                                 size_t cmds_len,
                                 const char *cmd,
                                 k_timeout_t timeout)
{
    LOG_DBG("TX: %s", cmd);
    return modem_cmd_send(&mctx.iface, &mctx.cmd_handler,
                          cmds, cmds_len, cmd,
                          &mdata.sem_response, timeout);
}

int modem_cmd_array_update(const struct setup_cmd *cmds,
                           size_t cmd_len,
                           k_timeout_t timeout)
{
    return modem_cmd_handler_setup_cmds(&mctx.iface,
                                         &mctx.cmd_handler,
                                         cmds, cmd_len,
                                         &mdata.sem_response,
                                         timeout);
}

/*===========================================================================*/
/* Status Helpers                                                            */
/*===========================================================================*/

bool modem_is_pdp_active(void){

    return mdata.pdp_active;
}

const char *modem_get_ip_addr(void){

    return mdata.pdp_ip_address;
}

modem_reg_status_t modem_get_registration(void){

    return mdata.registration;
}

bool modem_is_sim_ready(void){

    return mdata.sim_ready;
}

const char *modem_get_operator(void){

    return mdata.mdm_operator;
}

/*===========================================================================*/
/* Public API: Status Queries (quectel-bg9x-api.h)                          */
/*===========================================================================*/

int modem_get_ip_address(char *ip_buf, size_t ip_buf_len){

    if (!ip_buf || ip_buf_len == 0) {
        return -EINVAL;
    }
    if (!modem_is_pdp_active()) {
        return -ENOTCONN;
    }
    strncpy(ip_buf, modem_get_ip_addr(), ip_buf_len - 1);
    ip_buf[ip_buf_len - 1] = '\0';
    return 0;
}

struct net_if *modem_get_iface(void){

    return modem_socket_get_iface();
}

int modem_get_operator_name(char *name_buf, size_t name_buf_len){

    if (!name_buf || name_buf_len == 0) {
        return -EINVAL;
    }
    if (mdata.mdm_operator[0] == '\0') {
        return -ENOTCONN;
    }
    strncpy(name_buf, modem_get_operator(), name_buf_len - 1);
    name_buf[name_buf_len - 1] = '\0';
    return 0;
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

/* Handler: +CME ERROR */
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
/* Information Handlers (used by state machine)                              */
/*===========================================================================*/

MODEM_CMD_DEFINE(on_cmd_atcmdinfo_manufacturer)
{
    size_t out_len = net_buf_linearize(mdata.mdm_manufacturer,
                                        sizeof(mdata.mdm_manufacturer) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_manufacturer[out_len] = '\0';
    LOG_INF("Manufacturer: %s", mdata.mdm_manufacturer);
    return 0;
}

MODEM_CMD_DEFINE(on_cmd_atcmdinfo_model)
{
    size_t out_len = net_buf_linearize(mdata.mdm_model,
                                        sizeof(mdata.mdm_model) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_model[out_len] = '\0';
    LOG_INF("Model: %s", mdata.mdm_model);
    return 0;
}

MODEM_CMD_DEFINE(on_cmd_atcmdinfo_revision)
{
    size_t out_len = net_buf_linearize(mdata.mdm_revision,
                                        sizeof(mdata.mdm_revision) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_revision[out_len] = '\0';
    LOG_INF("Revision: %s", mdata.mdm_revision);
    return 0;
}

MODEM_CMD_DEFINE(on_cmd_atcmdinfo_imei)
{
    size_t out_len = net_buf_linearize(mdata.mdm_imei,
                                        sizeof(mdata.mdm_imei) - 1,
                                        data->rx_buf, 0, len);
    mdata.mdm_imei[out_len] = '\0';
    LOG_INF("IMEI: %s", mdata.mdm_imei);
    return 0;
}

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

int modem_get_rssi(int16_t *rssi){

    int ret;
    struct modem_cmd csq_cmd[] = {
        MODEM_CMD("+CSQ: ", on_cmd_atcmdinfo_rssi_csq, 2U, ","),
    };

    ret = modem_cmd_send_with_handler(csq_cmd, ARRAY_SIZE(csq_cmd),
                                       "AT+CSQ", MDM_CMD_TIMEOUT);
    if (ret < 0) {
        return ret;
    }
    *rssi = mdata.mdm_rssi;
    return 0;
}

/**
 * @brief Synchronously set the roaming service configuration.
 *
 * @param mode 1 (Disable), 2 (Enable), or 255 (Auto).
 * @param effect 0 (Take effect after reboot) or 1 (Take effect immediately).
 * @return 0 on success, negative errno code on failure.
 */
static int quectel_bgxx_set_roamservice(int mode, int effect){

    char cmd[64];
    int ret;
    /* Format the command using snprintk (standard in Zephyr drivers) */
    snprintk(cmd, sizeof(cmd), "AT+QCFG=\"roamservice\",%d,%d", mode, effect);

    ret = modem_cmd_send_sync(cmd, MDM_CMD_TIMEOUT);
    if(ret < 0) {

        LOG_ERR("Failed to set roaming service: %d", ret);
        return ret;
    }

    return 0;
}

int quectel_bgxx_enable_roaming_service() {

    return quectel_bgxx_set_roamservice(2, 1);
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
    int state;

    out_len = net_buf_linearize(buf, sizeof(buf) - 1, data->rx_buf, 0, len);
    buf[out_len] = '\0';

    p = buf;
    while (*p == ' ') p++;

    /* Parse context ID */
    mdata.pdp_context_id = atoi(p);

    /* Find state */
    p = strchr(p, ',');
    if (!p) return -EINVAL;
    p++;
    state = atoi(p);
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

/*===========================================================================*/
/* Operator Selection Handler                                                */
/*===========================================================================*/

/* Handler: +COPS: <mode>[,<format>[,<oper>][,<Act>]] */
MODEM_CMD_DEFINE(on_cmd_cops_response)
{
    if (argc >= 3) {
        char *oper = (char *)argv[2];
        size_t oper_len = strlen(oper);

        /* Strip surrounding quotes from the alphanumeric <oper> field */
        if (oper_len >= 2 && oper[0] == '"' && oper[oper_len - 1] == '"') {
            oper++;
            oper_len -= 2;
        }
        if (oper_len >= sizeof(mdata.mdm_operator)) {
            oper_len = sizeof(mdata.mdm_operator) - 1;
        }
        memcpy(mdata.mdm_operator, oper, oper_len);
        mdata.mdm_operator[oper_len] = '\0';
    } else {
        /* <oper> omitted (e.g. mode=0 with no operator selected yet) */
        mdata.mdm_operator[0] = '\0';
    }

    LOG_INF("Operator: %s", mdata.mdm_operator[0] ? mdata.mdm_operator : "unknown");
    return 0;
}

/*===========================================================================*/
/* Extended Error Report (AT+CEER) Handler & API                             */
/*===========================================================================*/

/* Handler: +CEER: <report> */
MODEM_CMD_DEFINE(on_cmd_ceer)
{
    char buf[128];
    size_t out_len = net_buf_linearize(buf, sizeof(buf) - 1, data->rx_buf, 0, len);
    buf[out_len] = '\0';

    char *p = buf;

    /* Trim leading whitespace */
    while (*p == ' ') {
        p++;
    }
    /* Strip surrounding quotes if present */
    size_t p_len = strlen(p);
    if (p_len >= 2 && p[0] == '"' && p[p_len - 1] == '"') {
        p++;
        p[p_len - 2] = '\0';
    }
    LOG_INF("CEER Report: %s", buf);
    return 0;
}

/**
 * @brief Synchronously query the extended error report from the modem.
 *
 * @param ceer_buf Pointer to destination buffer to store the error text.
 * @param ceer_buf_len Capacity of the destination buffer.
 * @return 0 on success, negative errno code on failure.
 */
int modem_get_ceer(){

    int ret;
    struct modem_cmd ceer_cmd[] = {
        MODEM_CMD("+CEER: ", on_cmd_ceer, 0U, ""),
    };
    ret = modem_cmd_send_with_handler(ceer_cmd, ARRAY_SIZE(ceer_cmd),
                                      "AT+CEER", MDM_CMD_TIMEOUT);
    if(ret < 0) {
        return ret;
    }
    return 0;
}

/* Turn functionality ON (AT+CFUN=1) or OFF (AT+CFUN=0) */
static int modem_soft_reboot(){

	int ret;

	static const struct setup_cmd reboot_cmds[] = {

		SETUP_CMD_NOHANDLE("AT+CFUN=0"),
		SETUP_CMD_NOHANDLE("AT+CFUN=1"), 
	};

	ret = modem_cmd_handler_setup_cmds(&mctx.iface, &mctx.cmd_handler,
					    reboot_cmds, ARRAY_SIZE(reboot_cmds),
					    &mdata.sem_response, MDM_CMD_TIMEOUT);
	if (ret < 0) {
		LOG_ERR("Modem soft reboot failed: %d", ret);
		return ret;
	}
	return 0;
}

/*===========================================================================*/
/* Command Sequences (state machine drives these; tables stay local since   */
/* MODEM_CMD_DEFINE handlers are always static)                              */
/*===========================================================================*/

int modem_run_setup_cmds(void)
{
    int ret;
    char apn_cmd[128];

    static const struct setup_cmd setup_cmds[] = {
        SETUP_CMD_NOHANDLE("ATE0"),
        SETUP_CMD_NOHANDLE("AT+CMEE=2"),
        SETUP_CMD_NOHANDLE("AT+CGEREP=1"),
        SETUP_CMD("AT+CGMI", "", on_cmd_atcmdinfo_manufacturer, 0U, ""),
        SETUP_CMD("AT+CGMM", "", on_cmd_atcmdinfo_model, 0U, ""),
        SETUP_CMD("AT+CGMR", "", on_cmd_atcmdinfo_revision, 0U, ""),
        SETUP_CMD("AT+CGSN", "", on_cmd_atcmdinfo_imei, 0U, ""),
        SETUP_CMD("AT+CPIN?", "+CPIN: ", on_cmd_atcmdinfo_cpin, 1U, ""),
        //SETUP_CMD_NOHANDLE("AT+CREG=1"),
        SETUP_CMD_NOHANDLE("AT+CEREG=1"), /* Enable 4G LTE network registration URCs */
    };

    ret = modem_cmd_handler_setup_cmds(&mctx.iface, &mctx.cmd_handler,
                                        setup_cmds, ARRAY_SIZE(setup_cmds),
                                        &mdata.sem_response, MDM_CMD_TIMEOUT);

    modem_set_sim_slot(0);
    modem_get_sim_slot();
    if(ret < 0) {

        LOG_ERR("Setup commands failed: %d", ret);
        return ret;
    }

    modem_set_sim_slot(0);
    modem_get_sim_slot();
    if(!mdata.sim_ready) {

        LOG_ERR("SIM not ready");
        return -ENODEV;
    }
    if(quectel_bgxx_enable_roaming_service() < 0) {

        LOG_WRN("Could not enable roaming service");
    } else {

        LOG_INF("Roaming service enabled");
    }
    snprintk(apn_cmd, sizeof(apn_cmd),
             "AT+QICSGP=1,1,\"%s\",\"%s\",\"%s\",1",
             MDM_APN, MDM_USERNAME, MDM_PASSWORD);
    LOG_INF("Sending APN configuration: %s", apn_cmd);
    ret = modem_cmd_send_sync(apn_cmd, MDM_CMD_TIMEOUT);
    if(ret < 0) {

        LOG_ERR("APN configuration failed: %d", ret);
        return ret;
    }
    return 0;
}

int modem_query_pdp_context(void){

    struct modem_cmd qiact_cmd[] = {
        MODEM_CMD("+QIACT: ", on_cmd_qiact_response, 1U, ""),
    };

    return modem_cmd_send_with_handler(qiact_cmd, ARRAY_SIZE(qiact_cmd),
                                        "AT+QIACT?", MDM_CMD_TIMEOUT);
}

int modem_query_operator(void){

    struct modem_cmd cops_cmd[] = {
        MODEM_CMD_ARGS_MAX("+COPS: ", on_cmd_cops_response, 1U, 4U, ","),
    };

    return modem_cmd_send_with_handler(cops_cmd, ARRAY_SIZE(cops_cmd),
                                        "AT+COPS?", MDM_CMD_TIMEOUT);
}



/*===========================================================================*/
/* URC Handlers                                                              */
/*===========================================================================*/

/* Handler: RDY - forward to state machine */
MODEM_CMD_DEFINE(on_cmd_unsol_rdy)
{
    LOG_INF("Modem RDY received");
    modem_post_internal_event(IEVT_RDY);
    return 0;
}

/* Handler: NORMAL POWER DOWN - forward to state machine */
MODEM_CMD_DEFINE(on_cmd_unsol_power_down)
{
    LOG_INF("Modem powered down");
    modem_post_internal_event(IEVT_POWERED_DOWN);
    return 0;
}

/* Handler: +QIURC: "recv" - forward to socket module */
MODEM_CMD_DEFINE(on_cmd_unsol_recv)
{
    int connect_id = ATOI(argv[0], 0, "connect_id");
    //LOG_INF("Unsolicited packet ready event: %d", connect_id);
    modem_socket_on_data_ready(connect_id);
    return 0;
}

/* Handler: +QIURC: "closed" - forward to socket module */
MODEM_CMD_DEFINE(on_cmd_unsol_close)
{
    int connect_id = ATOI(argv[0], 0, "connect_id");
    modem_socket_on_closed(connect_id);
    return 0;
}

/* Handler: +QIURC: "pdpdeact" - forward to state machine */
MODEM_CMD_DEFINE(on_cmd_unsol_pdpdeact)
{
    int context_id = ATOI(argv[0], 0, "context_id");
    LOG_WRN("PDP context %d deactivated by network", context_id);

    mdata.pdp_active = false;
    memset(mdata.pdp_ip_address, 0, sizeof(mdata.pdp_ip_address));

    modem_post_internal_event(IEVT_PDP_DEACT);
    return 0;
}

/* Handler: +CREG - forward to state machine.
 * Matches both the URC form ("+CREG: <stat>") and the query-response form
 * ("+CREG: <n>,<stat>"), hence the {1,2} arg range on the table entry below.
 */
MODEM_CMD_DEFINE(on_cmd_creg) {

    int stat;
    modem_ievt_t ievt;
    if (argc >= 2) {
        stat = ATOI(argv[1], 0, "stat");
    } else {
        stat = ATOI(argv[0], 0, "stat");
    }

    LOG_INF("+CREG: %d", stat);

    // switch (stat) {
    // case 0:
    //     mdata.registration = MODEM_REG_NOT_REGISTERED;
    //     ievt = IEVT_REG_LOST;
    //     break;
    // case 1:
    //     mdata.registration = MODEM_REG_REGISTERED_HOME;
    //     ievt = IEVT_REG_HOME;
    //     break;
    // case 2:
    //     mdata.registration = MODEM_REG_SEARCHING;
    //     ievt = IEVT_REG_SEARCHING;
    //     break;
    // case 3:
    //     mdata.registration = MODEM_REG_DENIED;
    //     ievt = IEVT_REG_DENIED;
    //     break;
    // case 5:
    //     mdata.registration = MODEM_REG_REGISTERED_ROAMING;
    //     ievt = IEVT_REG_ROAMING;
    //     break;
    // default:
    //     mdata.registration = MODEM_REG_UNKNOWN;
    //     ievt = IEVT_REG_LOST;
    //     break;
    // }
    // modem_post_internal_event(ievt);
    return 0;
}

//Query registration status
int modem_request_registration_status() {

    struct modem_cmd reg_cmd[] = {
        MODEM_CMD("+CEREG: ", on_cmd_cereg, 2U, ","),
    };

    return modem_cmd_send_with_handler(
                reg_cmd, 
                ARRAY_SIZE(reg_cmd),
                "AT+CEREG?", MDM_CMD_TIMEOUT);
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

    // /* Registration URCs (1 arg for URC form, 2 for AT+CREG? query response) */
    // MODEM_CMD_ARGS_MAX("+CREG: ", on_cmd_creg, 1U, 2U, ","),
    /* Registration URCs */
    MODEM_CMD("+CREG: ", on_cmd_creg, 1U, ","),
    /* 4G/LTE Registration URC (Handles 1 to 5 args) */
    MODEM_CMD_ARGS_MAX("+CEREG: ", on_cmd_cereg, 1U, 5U, ","),
    /* Power/ready URCs */
    MODEM_CMD("RDY", on_cmd_unsol_rdy, 0U, ""),
    MODEM_CMD("NORMAL POWER DOWN", on_cmd_unsol_power_down, 0U, ""),
};

/*===========================================================================*/
/* Hardware Control                                                          */
/*===========================================================================*/

void modem_pin_power_on(void){

    LOG_INF("Power on sequence");
    /* Power key pulse: high for 500-1000ms */
    gpio_pin_set_dt(&power_gpio, 1);
    k_sleep(K_MSEC(750));
    gpio_pin_set_dt(&power_gpio, 0);
    //Wait for UART to become active
    k_sleep(K_SECONDS(2));
}

void modem_pin_power_off(void){

    LOG_INF("Power off sequence");
    gpio_pin_set_dt(&power_gpio, 1);
}

void modem_pin_reset(void){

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
/* RX Thread                                                                 */
/*===========================================================================*/

static void modem_rx(void *p1, void *p2, void *p3){

    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);
    LOG_INF("RX thread started");
    while (true) {
        modem_iface_uart_rx_wait(&mctx.iface, K_FOREVER);
        modem_cmd_handler_process(&mctx.cmd_handler, &mctx.iface);
    }
}

/*===========================================================================*/
/* Driver Initialization                                                     */
/*===========================================================================*/

int modem_init(const struct device *dev){

    int ret;
    ARG_UNUSED(dev);
    LOG_INF("Initializing Quectel BG9x driver");

    /* Initialize state */
    memset(&mdata, 0, sizeof(mdata));
    mdata.registration = MODEM_REG_NOT_REGISTERED;
    mdata.mdm_rssi = -1000;

    /* Initialize synchronization primitives */
#if !DT_INST_NODE_HAS_PROP(0, mdm_reset_gpios)
    k_sem_init(&mdata.sem_pin_busy, 1, 1);
#endif
    k_sem_init(&mdata.sem_response, 0, 1);
    k_sem_init(&mdata.sem_tx_ready, 0, 1);
    k_sem_init(&mdata.sem_sock_conn, 0, 1);

    /* Initialize socket subsystem */
    ret = modem_socket_offload_init();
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

    //Turn off LTE modem
    modem_pin_power_off();

    /* Start RX thread */
    k_thread_create(&modem_rx_thread, modem_rx_stack,
                    K_KERNEL_STACK_SIZEOF(modem_rx_stack),
                    modem_rx, NULL, NULL, NULL,
                    K_PRIO_COOP(7), 0, K_NO_WAIT);
    k_thread_name_set(&modem_rx_thread, "modem_rx");

    mdata.initialized = true;
    LOG_INF("Quectel BG9x driver initialized (modem OFF)");
    LOG_INF("Call modem_start() to power on modem");
    return 0;

error:
    return ret;
}
