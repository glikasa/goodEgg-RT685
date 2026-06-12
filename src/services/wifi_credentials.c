
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <services/wifi_credentials.h>

LOG_MODULE_REGISTER(wifi_creds, LOG_LEVEL_INF);

/* Settings key prefix */
#define SETTINGS_KEY_WIFI       "wifi"
#define SETTINGS_KEY_NETWORKS   "wifi/networks"
#define SETTINGS_KEY_COUNT      "wifi/count"


static int wifi_settings_set(const char *name, size_t len,
                              settings_read_cb read_cb, void *cb_arg);

static int wifi_settings_export(int (*cb)(const char *name,
                                           const void *value,
                                           size_t val_len));
static int wifi_settings_commit(void);

/* Settings handler */
SETTINGS_STATIC_HANDLER_DEFINE(wifi_settings, SETTINGS_KEY_WIFI,
                               NULL,  /* No get handler needed */
                               wifi_settings_set,
                               wifi_settings_commit,
                               wifi_settings_export);

static wifi_credentials_storage_t storage;

static bool initialized = false;

K_MUTEX_DEFINE(creds_mutex);

/*
 * Settings Callbacks
 */
static int wifi_settings_set(const char *name, size_t len,
                              settings_read_cb read_cb, void *cb_arg) {

    const char *next;
    int rc;
    if(settings_name_steq(name, "networks", &next) && !next) {

        if(len > sizeof(storage.networks)) {

            LOG_ERR("Stored data too large: %zu", len);
            return -EINVAL;
        }
        rc = read_cb(cb_arg, &storage.networks, sizeof(storage.networks));
        if(rc < 0) {

            LOG_ERR("Failed to read networks: %d", rc);
            return rc;
        }
        LOG_INF("Loaded WiFi networks from storage");
        return 0;
    }

    if(settings_name_steq(name, "count", &next) && !next) {

        rc = read_cb(cb_arg, &storage.count, sizeof(storage.count));
        if(rc < 0) {

            LOG_ERR("Failed to read count: %d", rc);
            return rc;
        }
        LOG_INF("Network count: %d", storage.count);
        return 0;
    }
    return -ENOENT;
}

static int wifi_settings_export(int (*cb)(const char *name,
                                           const void *value,
                                           size_t val_len)) {

    int rc;
    /* Save network count */
    rc = cb(SETTINGS_KEY_COUNT, &storage.count, sizeof(storage.count));
    if (rc < 0) {
        return rc;
    }

    /* Save network array */
    rc = cb(SETTINGS_KEY_NETWORKS, &storage.networks, sizeof(storage.networks));
    if(rc < 0) {
        return rc;
    }
    return 0;
}

static int wifi_settings_commit(void){

    LOG_DBG("WiFi credentials committed");
    return 0;
}



int wifi_credentials_init(void) {

    int rc;
    if(initialized) {

        return -EALREADY;
    }
    memset(&storage, 0, sizeof(storage));

    //Load settings from flash
    rc = settings_subsys_init();
    if(rc) {

        LOG_ERR("Settings subsys init failed: %d", rc);
        return rc;
    }
    rc = settings_load();
    if(rc) {

        LOG_WRN("Settings load failed: %d (maybe first boot)", rc);
    }
    initialized = true;
    LOG_INF("WiFi credentials initialized, %d networks loaded", storage.count);
    return 0;
}

int wifi_credentials_store(const char *ssid, const char *psk, uint8_t security_type) {

    int rc;
    int free_idx = -1;
    bool updated = false;
    if(!initialized) {
        return -ENODEV;
    }
    if(!ssid || strlen(ssid) == 0 || strlen(ssid) > WIFI_SSID_MAX_LEN) {
        return -EINVAL;
    }
    if(psk && strlen(psk) > WIFI_PSK_MAX_LEN) {
        return -EINVAL;
    }
    k_mutex_lock(&creds_mutex, K_FOREVER);
    /* Check if network already exists or find free slot */
    for(int i = 0; i < WIFI_MAX_STORED_NETWORKS; i++) {

        if(storage.networks[i].valid &&
            strcmp(storage.networks[i].ssid, ssid) == 0) {
            // Update existing 
            free_idx = i;
            updated = true;
            break;
        }
        if(!storage.networks[i].valid && free_idx == -1) {

            free_idx = i;
        }
    }
    if(free_idx == -1) {

        LOG_ERR("No space for new network");
        k_mutex_unlock(&creds_mutex);
        return -ENOMEM;
    }
    // Store credentials 
    strncpy(storage.networks[free_idx].ssid, ssid, WIFI_SSID_MAX_LEN);
    storage.networks[free_idx].ssid[WIFI_SSID_MAX_LEN] = '\0';
    if(psk) {
        strncpy(storage.networks[free_idx].psk, psk, WIFI_PSK_MAX_LEN);
        storage.networks[free_idx].psk[WIFI_PSK_MAX_LEN] = '\0';
    } else {
        memset(storage.networks[free_idx].psk, 0, WIFI_PSK_MAX_LEN + 1);
    }
    storage.networks[free_idx].security_type = security_type;
    storage.networks[free_idx].valid = true;
    storage.networks[free_idx].priority = 0;
    if(!updated) {
        storage.count++;
    }
    //Persist to flash
    rc = settings_save_one(SETTINGS_KEY_NETWORKS, &storage.networks,
                           sizeof(storage.networks));
    if (rc) {
        LOG_ERR("Failed to save networks: %d", rc);
        k_mutex_unlock(&creds_mutex);
        return rc;
    }
    rc = settings_save_one(SETTINGS_KEY_COUNT, &storage.count,
                           sizeof(storage.count));
    if(rc) {
        LOG_ERR("Failed to save count: %d", rc);
    }
    k_mutex_unlock(&creds_mutex);
    LOG_INF("Stored credentials for SSID: %s (%s)",
            ssid, updated ? "updated" : "new");
    return 0;
}

int wifi_credentials_load(wifi_stored_network_t *creds, size_t max_count, size_t *loaded_count){

    if(!initialized) {
        return -ENODEV;
    }
    if(!creds || !loaded_count) {
        return -EINVAL;
    }
    k_mutex_lock(&creds_mutex, K_FOREVER);
    size_t count = 0;
    for(int i = 0; i < WIFI_MAX_STORED_NETWORKS && count < max_count; i++) {

        if(storage.networks[i].valid) {

            memcpy(&creds[count], &storage.networks[i],
                   sizeof(wifi_stored_network_t));
            count++;
        }
    }
    *loaded_count = count;
    k_mutex_unlock(&creds_mutex);
    return 0;
}

int wifi_credentials_delete(const char *ssid){

    int rc;
    if(!initialized) {
        return -ENODEV;
    }
    if(!ssid) {
        return -EINVAL;
    }
    k_mutex_lock(&creds_mutex, K_FOREVER);
    bool found = false;
    for(int i = 0; i < WIFI_MAX_STORED_NETWORKS; i++) {
        if(storage.networks[i].valid &&
            strcmp(storage.networks[i].ssid, ssid) == 0) {
            memset(&storage.networks[i], 0, sizeof(wifi_stored_network_t));
            storage.count--;
            found = true;
            break;
        }
    }
    if(!found) {
        k_mutex_unlock(&creds_mutex);
        return -ENOENT;
    }
    rc = settings_save_one(SETTINGS_KEY_NETWORKS, &storage.networks,
                           sizeof(storage.networks));
    if(rc) {
        LOG_ERR("Failed to save after delete: %d", rc);
    }
    rc = settings_save_one(SETTINGS_KEY_COUNT, &storage.count,
                           sizeof(storage.count));
    k_mutex_unlock(&creds_mutex);
    LOG_INF("Deleted credentials for SSID: %s", ssid);
    return 0;
}

int wifi_credentials_clear_all(void){

    int rc;
    if(!initialized) {
        return -ENODEV;
    }

    k_mutex_lock(&creds_mutex, K_FOREVER);
    memset(&storage, 0, sizeof(storage));
    rc = settings_save_one(SETTINGS_KEY_NETWORKS, &storage.networks,
                           sizeof(storage.networks));
    if(rc == 0) {
        rc = settings_save_one(SETTINGS_KEY_COUNT, &storage.count, sizeof(storage.count));
    }
    k_mutex_unlock(&creds_mutex);
    LOG_INF("Cleared all WiFi credentials");
    return rc;
}

int wifi_credentials_get(uint8_t index, wifi_stored_network_t *cred){

    if(!initialized) {
        return -ENODEV;
    }
    if(!cred || index >= WIFI_MAX_STORED_NETWORKS) {
        return -EINVAL;
    }
    k_mutex_lock(&creds_mutex, K_FOREVER);
    if(!storage.networks[index].valid) {
        k_mutex_unlock(&creds_mutex);
        return -ENOENT;
    }
    memcpy(cred, &storage.networks[index], sizeof(wifi_stored_network_t));
    k_mutex_unlock(&creds_mutex);
    return 0;
}
