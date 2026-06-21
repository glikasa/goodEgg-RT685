
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/logging/log.h>
#include <zephyr/zbus/zbus.h>
#include <services/network_manager.h>
#include <services/wifi_service.h>
#include <services/lte_service.h>
#include <zephyr/net/wifi_mgmt.h>



LOG_MODULE_REGISTER(nm_test, LOG_LEVEL_INF);

/*===========================================================================*/
/* ZBus Observers                                                            */
/*===========================================================================*/
/* Declare channels */
ZBUS_CHAN_DECLARE(network_event_chan);
//ZBUS_CHAN_DECLARE(network_state_chan);

//static void network_state_listener(const struct zbus_channel *chan);
static void network_event_listener(const struct zbus_channel *chan);
/* Declare observers with channel references */
//ZBUS_LISTENER_DEFINE(test_state_listener, network_state_listener);
ZBUS_LISTENER_DEFINE(test_event_listener, network_event_listener);

/* Link observers to channels at compile time */
//ZBUS_CHAN_ADD_OBS(network_state_chan, test_state_listener, 0);
ZBUS_CHAN_ADD_OBS(network_event_chan, test_event_listener, 0);

/* State change observer */
// static void network_state_listener(const struct zbus_channel *chan){
//
//     network_state_msg_t msg;
//
//     if (zbus_chan_read(chan, &msg, K_NO_WAIT) == 0) {
//         LOG_INF("╔════════════════════════════════════════════════════════╗");
//         LOG_INF("║ STATE CHANGE:                                          ║");
//         LOG_INF("║   From: %-42s ║", 
//                 network_manager_state_str(msg.previous_state));
//         LOG_INF("║   To:   %-42s ║", 
//                 network_manager_state_str(msg.current_state));
//         LOG_INF("║   Transport: %-37s ║",
//                 msg.transport == NETWORK_TYPE_WIFI ? "WiFi" :
//                 msg.transport == NETWORK_TYPE_LTE ? "LTE" : "None");
//         LOG_INF("║   Time: %u ms                                      ║", 
//                 msg.timestamp);
//         LOG_INF("╚════════════════════════════════════════════════════════╝");
//     }
// }
//
static void network_event_listener(const struct zbus_channel *chan){

    network_event_msg_t msg;
    if (zbus_chan_read(chan, &msg, K_NO_WAIT) == 0) {
        const char *icon = 
            msg.event == NETWORK_EVENT_ONLINE ? "✓" :
            msg.event == NETWORK_EVENT_OFFLINE ? "✗" :
            msg.event == NETWORK_EVENT_TRANSPORT_CHANGED ? "🔄" :
            msg.event == NETWORK_EVENT_FAILOVER_STARTED ? "⚠" :
            msg.event == NETWORK_EVENT_RECOVERY_STARTED ? "🔧" : "•";
        
        const char *transport_str = 
            msg.transport == NETWORK_TYPE_WIFI ? "WiFi" :
            msg.transport == NETWORK_TYPE_LTE ? "LTE" : "None";
        
        LOG_INF("┌────────────────────────────────────────────────────────┐");
        LOG_INF("│ %s EVENT: %-42s │", icon,
                network_manager_event_str(msg.event));
        LOG_INF("│   Transport: %-37s │", transport_str);
        
        if ((msg.event == NETWORK_EVENT_ONLINE || 
             msg.event == NETWORK_EVENT_TRANSPORT_CHANGED) && 
             msg.ip_address[0] != '\0') {
            LOG_INF("│   IP: %-44s │", msg.ip_address);
        }
        
        LOG_INF("└────────────────────────────────────────────────────────┘");
    }
}
// //Event observer 
// static void network_event_listener(const struct zbus_channel *chan){
//
//     network_event_msg_t msg;
//
//     if (zbus_chan_read(chan, &msg, K_NO_WAIT) == 0) {
//         const char *icon = "";
//
//         switch (msg.event) {
//         case NETWORK_EVENT_ONLINE:
//             icon = "✓";
//             break;
//         case NETWORK_EVENT_OFFLINE:
//             icon = "✗";
//             break;
//         // case NETWORK_EVENT_WIFI_ACTIVE:
//         //     icon = "📶";
//         //     break;
//         // case NETWORK_EVENT_LTE_ACTIVE:
//         //     icon = "📡";
//         //     break;
//         case NETWORK_EVENT_TRANSPORT_CHANGED:
//             icon = "🔄";
//             break;
//         case NETWORK_EVENT_FAILOVER_STARTED:
//             icon = "⚠";
//             break;
//         case NETWORK_EVENT_RECOVERY_STARTED:
//             icon = "🔧";
//             break;
//         default:
//             icon = "•";
//             break;
//         }
//
//         LOG_INF("┌────────────────────────────────────────────────────────┐");
//         LOG_INF("│ %s EVENT: %-42s │", icon,
//                 network_manager_event_str(msg.event));
//         // LOG_INF("│   State: %-42s │",
//         //         network_manager_state_str(msg.state));
//         LOG_INF("│   Transport: %-37s │",
//                 msg.transport == NETWORK_TYPE_WIFI ? "WiFi" :
//                 msg.transport == NETWORK_TYPE_LTE ? "LTE" : "None");
//         LOG_INF("└────────────────────────────────────────────────────────┘");
//     }
// }

ZBUS_LISTENER_DEFINE(event_listener, network_event_listener);

/*===========================================================================*/
/* Status Monitoring Thread                                                  */
/*===========================================================================*/

static void status_monitor_thread(void *p1, void *p2, void *p3){

    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);
    while (1) {

        k_sleep(K_SECONDS(10));
        network_status_t status;
        if (network_manager_get_status(&status) == 0) {
            LOG_INF("");
            LOG_INF("═══════════════════ STATUS REPORT ═══════════════════");
            LOG_INF("State:        %s", network_manager_state_str(status.state));
            LOG_INF("Online:       %s", status.online ? "YES" : "NO");
            LOG_INF("Policy:       %s", network_manager_policy_str(status.policy));
            LOG_INF("Transport:    %s",
                    status.active_transport == NETWORK_TYPE_WIFI ? "WiFi" :
                    status.active_transport == NETWORK_TYPE_LTE ? "LTE" : "None");
            LOG_INF("Uptime:       %u seconds", status.uptime_seconds);
            LOG_INF("Failovers:    %u", status.failover_count);
            LOG_INF("");
            LOG_INF("WiFi Status:");
            LOG_INF("  Initialized: %s", status.wifi.initialized ? "Yes" : "No");
            LOG_INF("  Enabled:     %s", status.wifi.enabled ? "Yes" : "No");
            LOG_INF("  Connected:   %s", status.wifi.connected ? "Yes" : "No");
            LOG_INF("  IP Ready:    %s", status.wifi.ip_acquired ? "Yes" : "No");
            LOG_INF("  Signal:      %d%% (%d dBm)",
                    status.wifi.signal_quality,
                    status.wifi.signal_strength);
            LOG_INF("");
            LOG_INF("LTE Status:");
            LOG_INF("  Initialized: %s", status.lte.initialized ? "Yes" : "No");
            LOG_INF("  Enabled:     %s", status.lte.enabled ? "Yes" : "No");
            LOG_INF("  Connected:   %s", status.lte.connected ? "Yes" : "No");
            LOG_INF("  IP Ready:    %s", status.lte.ip_acquired ? "Yes" : "No");
            LOG_INF("  Signal:      %d%% (%d dBm)",
                    status.lte.signal_quality,
                    status.lte.signal_strength);
            LOG_INF("════════════════════════════════════════════════════");
            LOG_INF("");
        }
    }
}

// K_THREAD_DEFINE(status_monitor_tid, 2048,
//                 status_monitor_thread, NULL, NULL, NULL,
//                 7, 0, 0);

/*===========================================================================*/
/* Shell Commands for Testing                                                */
/*===========================================================================*/

static int cmd_nm_start(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_print(sh, "Starting Network Manager...");
    int ret = network_manager_start();
    if(ret < 0) {

        shell_error(sh, "Failed to start: %d", ret);
        return ret;
    }
    shell_print(sh, "Network Manager started successfully");
    return 0;
}

static int cmd_nm_stop(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_print(sh, "Stopping Network Manager...");
    int ret = network_manager_stop();
    if(ret < 0) {
        shell_error(sh, "Failed to stop: %d", ret);
        return ret;
    }
    shell_print(sh, "Network Manager stopped");
    return 0;
}

static int cmd_nm_status(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    network_status_t status;
    if (network_manager_get_status(&status) < 0) {
        shell_error(sh, "Failed to get status");
        return -1;
    }
    shell_print(sh, "\nNetwork Manager Status:");
    shell_print(sh, "  State:        %s", network_manager_state_str(status.state));
    shell_print(sh, "  Online:       %s", status.online ? "YES" : "NO");
    shell_print(sh, "  Policy:       %s", network_manager_policy_str(status.policy));
    shell_print(sh, "  Transport:    %s",
                status.active_transport == NETWORK_TYPE_WIFI ? "WiFi" :
                status.active_transport == NETWORK_TYPE_LTE ? "LTE" : "None");
    shell_print(sh, "  Uptime:       %u sec", status.uptime_seconds);
    shell_print(sh, "  Failovers:    %u", status.failover_count);
    
    shell_print(sh, "\nWiFi: %s%s%s",
                status.wifi.initialized ? "Init " : "",
                status.wifi.enabled ? "Enabled " : "",
                status.wifi.connected ? "Connected" : "");
    
    shell_print(sh, "LTE:  %s%s%s",
                status.lte.initialized ? "Init " : "",
                status.lte.enabled ? "Enabled " : "",
                status.lte.connected ? "Connected" : "");
    return 0;
}

static int cmd_set_policy(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 2) {
        shell_error(sh, "Usage: nm policy <wifi_pref|lte_pref|wifi_only|lte_only>");
        return -EINVAL;
    }
    
    network_policy_t policy;
    
    if (strcmp(argv[1], "wifi_pref") == 0) {
        policy = NETWORK_POLICY_WIFI_PREFERRED;
    } else if (strcmp(argv[1], "lte_pref") == 0) {
        policy = NETWORK_POLICY_LTE_PREFERRED;
    } else if (strcmp(argv[1], "wifi_only") == 0) {
        policy = NETWORK_POLICY_WIFI_ONLY;
    } else if (strcmp(argv[1], "lte_only") == 0) {
        policy = NETWORK_POLICY_LTE_ONLY;
    } else {
        shell_error(sh, "Invalid policy: %s", argv[1]);
        return -EINVAL;
    }
    
    int ret = network_manager_set_policy(policy);
    if (ret < 0) {
        shell_error(sh, "Failed to set policy: %d", ret);
        return ret;
    }
    
    shell_print(sh, "Policy set to: %s", network_manager_policy_str(policy));
    return 0;
}

static int cmd_failover(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    
    shell_print(sh, "Triggering manual failover...");
    
    int ret = network_manager_trigger_failover();
    if (ret < 0) {
        shell_error(sh, "Failed to trigger failover: %d", ret);
        return ret;
    }
    
    shell_print(sh, "Failover triggered");
    return 0;
}

static int cmd_acquire(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    
    shell_print(sh, "Acquiring network (test client)...");
    
    int ret = network_manager_acquire(NETWORK_CLIENT_USER_1);
    if (ret < 0) {
        shell_error(sh, "Failed to acquire: %d", ret);
        return ret;
    }
    shell_print(sh, "Network acquired");
    return 0;
}

static int cmd_release(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    
    shell_print(sh, "Releasing network (test client)...");
    
    int ret = network_manager_release(NETWORK_CLIENT_USER_1);
    if (ret < 0) {
        shell_error(sh, "Failed to release: %d", ret);
        return ret;
    }
    
    shell_print(sh, "Network released");
    return 0;
}

/* Simulate WiFi availability changes */
static int cmd_wifi_simulate(const struct shell *sh, size_t argc, char **argv)
{
    if (argc < 2) {
        shell_error(sh, "Usage: wifi simulate <on|off>");
        return -EINVAL;
    }
    
    if (strcmp(argv[1], "off") == 0) {
        shell_print(sh, "Simulating WiFi unavailable (disabling WiFi service)...");
        wifi_service_disable();
        shell_print(sh, "WiFi disabled - should trigger failover to LTE");
    } else if (strcmp(argv[1], "on") == 0) {
        shell_print(sh, "Simulating WiFi available (enabling WiFi service)...");
        wifi_service_enable();
        shell_print(sh, "WiFi enabled - should trigger recovery from LTE");
    } else {
        shell_error(sh, "Invalid option: %s", argv[1]);
        return -EINVAL;
    }
    
    return 0;
}

static int cmd_lte_power(const struct shell *sh, size_t argc, char **argv)
{
    // if (argc < 2) {
    //     shell_error(sh, "Usage: lte power <on|off>");
    //     return -EINVAL;
    // }
    //
    // int ret;
    //
    // if (strcmp(argv[1], "on") == 0) {
    //     shell_print(sh, "Powering on LTE modem...");
    //     ret = modem_power_on();
    // } else if (strcmp(argv[1], "off") == 0) {
    //     shell_print(sh, "Powering off LTE modem...");
    //     ret = modem_power_off();
    // } else {
    //     shell_error(sh, "Invalid option: %s", argv[1]);
    //     return -EINVAL;
    // }
    //
    // if (ret < 0) {
    //     shell_error(sh, "Command failed: %d", ret);
    //     return ret;
    // }
    
    shell_print(sh, "Command sent (async operation)");
    return 0;
}

/*===========================================================================*/
/* Automated Test Sequences                                                  */
/*===========================================================================*/

static void test_sequence_work_handler(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(test_sequence_work, test_sequence_work_handler);

static int test_step = 0;

static void test_sequence_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);
    
    LOG_INF("");
    LOG_INF("╔══════════════════════════════════════════════════════════╗");
    LOG_INF("║           TEST SEQUENCE STEP %d                           ║", test_step);
    LOG_INF("╚══════════════════════════════════════════════════════════╝");
    
    switch (test_step) {
    case 0:
        LOG_INF("Starting Network Manager with WiFi Preferred policy...");
        network_manager_set_policy(NETWORK_POLICY_WIFI_PREFERRED);
        network_manager_start();
        LOG_INF("→ Expecting: WiFi connection attempt");
        k_work_schedule(&test_sequence_work, K_SECONDS(60));
        break;
        
    case 1:
        LOG_INF("Waiting for WiFi connection to establish...");
        if (network_manager_is_online()) {
            LOG_INF("✓ Network is ONLINE");
            LOG_INF("→ Next: Will disable WiFi to trigger failover");
            k_work_schedule(&test_sequence_work, K_SECONDS(10));
        } else {
            LOG_WRN("Still connecting... waiting longer");
            k_work_schedule(&test_sequence_work, K_SECONDS(10));
            test_step--;  /* Retry this step */
        }
        break;
        
    case 2:
        LOG_INF("Disabling WiFi to simulate connection loss...");
        wifi_service_disable();
        LOG_INF("→ Expecting: FAILOVER to LTE");
        k_work_schedule(&test_sequence_work, K_SECONDS(8));
        break;
        
    case 3:
        LOG_INF("Checking failover status...");
        net_state_t state = network_manager_get_state();
        if (state == NET_STATE_FAILOVER || 
            state == NET_STATE_LTE_CONNECTING ||
            state == NET_STATE_LTE_ACTIVE) {
            LOG_INF("✓ Failover initiated/in progress");
            k_work_schedule(&test_sequence_work, K_SECONDS(30));
        } else {
            LOG_WRN("State: %s - waiting...", network_manager_state_str(state));
            k_work_schedule(&test_sequence_work, K_SECONDS(10));
            test_step--;  /* Retry */
        }
        break;
        
    case 4:
        LOG_INF("Waiting for LTE connection...");
        if (network_manager_get_active_transport() == NETWORK_TYPE_LTE &&
            network_manager_is_online()) {
            LOG_INF("✓ Successfully failed over to LTE");
            LOG_INF("→ Next: Will re-enable WiFi to trigger recovery");
            k_work_schedule(&test_sequence_work, K_SECONDS(15));
        } else {
            LOG_WRN("Not on LTE yet... waiting");
            k_work_schedule(&test_sequence_work, K_SECONDS(10));
            test_step--;
        }
        break;
        
    case 5:
        LOG_INF("Re-enabling WiFi to trigger recovery...");
        wifi_service_enable();
        LOG_INF("→ Expecting: RECOVERY back to WiFi (with hysteresis)");
        k_work_schedule(&test_sequence_work, K_SECONDS(10));
        break;
        
    case 6:
        LOG_INF("Monitoring recovery process...");
        net_state_t s = network_manager_get_state();
        if (s == NET_STATE_RECOVERY || s == NET_STATE_WIFI_ACTIVE) {
            LOG_INF("Recovery in progress or complete");
            k_work_schedule(&test_sequence_work, K_SECONDS(60));
        } else {
            LOG_INF("State: %s - recovery timer waiting...", 
                    network_manager_state_str(s));
            k_work_schedule(&test_sequence_work, K_SECONDS(20));
            test_step--;
        }
        break;
        
    case 7:
        LOG_INF("Final check...");
if (network_manager_get_active_transport() == NETWORK_TYPE_WIFI &&
network_manager_is_online()) {
            LOG_INF("");
            LOG_INF("╔══════════════════════════════════════════════════════════╗");
            LOG_INF("║              ✓ TEST SEQUENCE COMPLETE ✓                 ║");
            LOG_INF("╠══════════════════════════════════════════════════════════╣");
            LOG_INF("║  1. Started on WiFi             ✓                        ║");
            LOG_INF("║  2. Failed over to LTE          ✓                        ║");
            LOG_INF("║  3. Recovered back to WiFi      ✓                        ║");
            LOG_INF("╚══════════════════════════════════════════════════════════╝");
            LOG_INF("");
        } else {
            LOG_WRN("Not back on WiFi yet... state: %s, transport: %d",
                    network_manager_state_str(network_manager_get_state()),
                    network_manager_get_active_transport());
            k_work_schedule(&test_sequence_work, K_SECONDS(15));
            test_step--;
        }
        break;
        
    default:
        LOG_INF("Test sequence complete");
        return;
    }
    
    test_step++;
}

static int cmd_test_auto(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    
    shell_print(sh, "Starting automated test sequence...");
    shell_print(sh, "This will:");
    shell_print(sh, "  1. Connect to WiFi");
    shell_print(sh, "  2. Disable WiFi → failover to LTE");
    shell_print(sh, "  3. Re-enable WiFi → recovery back to WiFi");
    shell_print(sh, "");
    shell_print(sh, "Watch the logs for state transitions...");
    
    test_step = 0;
    k_work_schedule(&test_sequence_work, K_SECONDS(2));
    return 0;
}

/*===========================================================================*/
/* Shell Command Registration                                                */
/*===========================================================================*/

SHELL_STATIC_SUBCMD_SET_CREATE(nm_cmds,
    SHELL_CMD(start, NULL, "Start network manager", cmd_nm_start),
    SHELL_CMD(stop, NULL, "Stop network manager", cmd_nm_stop),
    SHELL_CMD(status, NULL, "Show status", cmd_nm_status),
    SHELL_CMD(policy, NULL, "Set policy <wifi_pref|lte_pref|wifi_only|lte_only>", 
              cmd_set_policy),
    SHELL_CMD(failover, NULL, "Trigger manual failover", cmd_failover),
    SHELL_CMD(acquire, NULL, "Acquire network", cmd_acquire),
    SHELL_CMD(release, NULL, "Release network", cmd_release),
    SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(wifi_cmds,
    SHELL_CMD(simulate, NULL, "Simulate WiFi <on|off>", cmd_wifi_simulate),
    SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(lte_cmds,
    SHELL_CMD(power, NULL, "LTE power <on|off>", cmd_lte_power),
    SHELL_SUBCMD_SET_END
);

SHELL_STATIC_SUBCMD_SET_CREATE(test_cmds,
    SHELL_CMD(auto, NULL, "Run automated test sequence", cmd_test_auto),
    SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(nm, &nm_cmds, "Network Manager commands", NULL);
SHELL_CMD_REGISTER(wifi, &wifi_cmds, "WiFi commands", NULL);
SHELL_CMD_REGISTER(lte, &lte_cmds, "LTE commands", NULL);
SHELL_CMD_REGISTER(test, &test_cmds, "Test commands", NULL);

/*===========================================================================*/
/* Main                                                                      */
/*===========================================================================*/

int main(void)
{
    LOG_INF("");
    LOG_INF("╔══════════════════════════════════════════════════════════╗");
    LOG_INF("║       Network Manager Test Application                  ║");
    LOG_INF("╚══════════════════════════════════════════════════════════╝");
    LOG_INF("");
    
    /* Initialize Network Manager */
    int ret = network_manager_init();
    if (ret < 0) {
        LOG_ERR("Network Manager init failed: %d", ret);
        return ret;
    }
    
    /* Set WiFi credentials */
    wifi_credentials_t wifi_creds = {
        .ssid = CONFIG_TEST_WIFI_SSID,
        .password = CONFIG_TEST_WIFI_PASSWORD,
        .security_type = WIFI_SECURITY_TYPE_PSK,
    };
    wifi_service_set_credentials(&wifi_creds);
    
    LOG_INF("Initialization complete");
    LOG_INF("");
    LOG_INF("Available commands:");
    LOG_INF("  nm start           - Start network manager");
    LOG_INF("  nm status          - Show current status");
    LOG_INF("  nm policy <type>   - Change policy");
    LOG_INF("  wifi simulate off  - Disable WiFi (trigger failover)");
    LOG_INF("  wifi simulate on   - Enable WiFi (trigger recovery)");
    LOG_INF("  test auto          - Run full automated test");
    LOG_INF("");
    LOG_INF("Ready for testing!");
    return 0;
}
