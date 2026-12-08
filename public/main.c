#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_event.h"
#include "esp_err.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "lwip/inet.h"
#include "lwip/ip4_addr.h"

/*
 * SUPERJP ESP32 NAT Wi-Fi extender
 *
 * This is an AP+STA IPv4 NAT extender, not a transparent Layer-2 bridge.
 * ESP32-WROOM-32 supports 2.4 GHz Wi-Fi only. AP and STA share one radio
 * and therefore operate on the upstream router's channel once connected.
 *
 * Replace both credentials locally. Do not commit real credentials to Git.
 */

#define ROUTER_SSID       "REPLACE_WITH_ROUTER_2G_SSID"
#define ROUTER_PASSWORD   "REPLACE_WITH_ROUTER_PASSWORD"

#define AP_SSID           "SuperJP_WIFI"
#define AP_PASSWORD       "REPLACE_WITH_A_LONG_UNIQUE_PASSWORD"

#define AP_MAX_CLIENTS    4
#define AP_CHANNEL        1

#define AP_IP_ADDRESS     "192.168.50.1"
#define AP_NETMASK        "255.255.255.0"

#define RECONNECT_INITIAL_MS  3000U
#define RECONNECT_MAX_MS      30000U
#define MAX_SCAN_RECORDS      32U

static const char *TAG = "SUPERJP_NAT";

static esp_netif_t *ap_netif;
static esp_netif_t *sta_netif;
static esp_timer_handle_t reconnect_timer;

static bool sta_connected;
static bool nat_enabled;
static uint32_t reconnect_delay_ms = RECONNECT_INITIAL_MS;

static const char *disconnect_reason_name(uint8_t reason)
{
    switch (reason) {
        case WIFI_REASON_UNSPECIFIED: return "UNSPECIFIED";
        case WIFI_REASON_AUTH_EXPIRE: return "AUTH_EXPIRE";
        case WIFI_REASON_AUTH_LEAVE: return "AUTH_LEAVE";
        case WIFI_REASON_ASSOC_EXPIRE: return "ASSOC_EXPIRE";
        case WIFI_REASON_ASSOC_TOOMANY: return "ASSOC_TOOMANY";
        case WIFI_REASON_NOT_AUTHED: return "NOT_AUTHED";
        case WIFI_REASON_NOT_ASSOCED: return "NOT_ASSOCED";
        case WIFI_REASON_ASSOC_LEAVE: return "ASSOC_LEAVE";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4WAY_HANDSHAKE_TIMEOUT";
        case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT: return "GROUP_KEY_UPDATE_TIMEOUT";
        case WIFI_REASON_IE_IN_4WAY_DIFFERS: return "IE_IN_4WAY_DIFFERS";
        case WIFI_REASON_MIC_FAILURE: return "MIC_FAILURE";
        case WIFI_REASON_INVALID_RSN_IE_CAP: return "INVALID_RSN_IE_CAP";
        case WIFI_REASON_CIPHER_SUITE_REJECTED: return "CIPHER_SUITE_REJECTED";
        case WIFI_REASON_NO_AP_FOUND: return "NO_AP_FOUND";
        case WIFI_REASON_AUTH_FAIL: return "AUTH_FAIL";
        case WIFI_REASON_ASSOC_FAIL: return "ASSOC_FAIL";
        case WIFI_REASON_HANDSHAKE_TIMEOUT: return "HANDSHAKE_TIMEOUT";
        case WIFI_REASON_CONNECTION_FAIL: return "CONNECTION_FAIL";
        default: return "OTHER_OR_VENDOR_SPECIFIC";
    }
}

static bool validate_configuration(void)
{
    const size_t router_ssid_len = strlen(ROUTER_SSID);
    const size_t router_password_len = strlen(ROUTER_PASSWORD);
    const size_t ap_ssid_len = strlen(AP_SSID);
    const size_t ap_password_len = strlen(AP_PASSWORD);

    if (router_ssid_len == 0 || router_ssid_len > 32) {
        ESP_LOGE(TAG, "ROUTER_SSID must contain 1..32 bytes");
        return false;
    }

    if (router_password_len < 8 || router_password_len > 64) {
        ESP_LOGE(TAG, "ROUTER_PASSWORD must contain 8..64 characters for WPA/WPA2");
        return false;
    }

    if (ap_ssid_len == 0 || ap_ssid_len > 32) {
        ESP_LOGE(TAG, "AP_SSID must contain 1..32 bytes");
        return false;
    }

    if (ap_password_len < 8 || ap_password_len > 63) {
        ESP_LOGE(TAG, "AP_PASSWORD must contain 8..63 characters");
        return false;
    }

    if (strcmp(ROUTER_SSID, "REPLACE_WITH_ROUTER_2G_SSID") == 0 ||
        strcmp(ROUTER_PASSWORD, "REPLACE_WITH_ROUTER_PASSWORD") == 0 ||
        strcmp(AP_PASSWORD, "REPLACE_WITH_A_LONG_UNIQUE_PASSWORD") == 0) {
        ESP_LOGE(TAG, "Set your Wi-Fi credentials in main/main.c before building");
        return false;
    }

    return true;
}

static void scan_upstream_networks(void)
{
    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };

    ESP_LOGI(TAG, "Scanning nearby 2.4 GHz Wi-Fi networks for diagnostics...");

    esp_err_t err = esp_wifi_scan_start(&scan_config, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan failed: %s; continuing with normal connection",
                 esp_err_to_name(err));
        return;
    }

    uint16_t ap_count = 0;
    err = esp_wifi_scan_get_ap_num(&ap_count);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not read scan count: %s", esp_err_to_name(err));
        return;
    }

    if (ap_count == 0) {
        ESP_LOGW(TAG, "Scan found no visible Wi-Fi networks");
        return;
    }

    uint16_t record_count = ap_count;
    if (record_count > MAX_SCAN_RECORDS) {
        record_count = MAX_SCAN_RECORDS;
    }

    wifi_ap_record_t *records = calloc(record_count, sizeof(*records));
    if (records == NULL) {
        ESP_LOGE(TAG, "Not enough memory for Wi-Fi scan results");
        return;
    }

    err = esp_wifi_scan_get_ap_records(&record_count, records);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not read scan records: %s", esp_err_to_name(err));
        free(records);
        return;
    }

    bool router_seen = false;
    for (uint16_t i = 0; i < record_count; i++) {
        ESP_LOGI(TAG,
                 "Wi-Fi: SSID='%s' RSSI=%d dBm channel=%u authmode=%d BSSID=%02X:%02X:%02X:%02X:%02X:%02X",
                 (char *)records[i].ssid,
                 records[i].rssi,
                 records[i].primary,
                 records[i].authmode,
                 records[i].bssid[0], records[i].bssid[1],
                 records[i].bssid[2], records[i].bssid[3],
                 records[i].bssid[4], records[i].bssid[5]);

        if (strncmp((const char *)records[i].ssid, ROUTER_SSID, 32) == 0) {
            router_seen = true;
            ESP_LOGI(TAG,
                     "TARGET SSID FOUND: channel=%u RSSI=%d dBm authmode=%d",
                     records[i].primary, records[i].rssi, records[i].authmode);
        }
    }

    if (!router_seen) {
        ESP_LOGW(TAG,
                 "Configured router SSID was not found in scan. Check exact SSID, 2.4 GHz radio, hidden SSID and signal.");
    }

    free(records);
}

static void schedule_reconnect(void);

static void reconnect_timer_callback(void *arg)
{
    (void)arg;

    if (sta_connected) {
        return;
    }

    ESP_LOGI(TAG, "Attempting upstream Wi-Fi reconnection");

    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect returned: %s", esp_err_to_name(err));
        schedule_reconnect();
    }
}

static void schedule_reconnect(void)
{
    if (reconnect_timer == NULL || sta_connected) {
        return;
    }

    (void)esp_timer_stop(reconnect_timer);

    const uint32_t delay = reconnect_delay_ms;
    ESP_LOGI(TAG, "Next reconnect attempt in %lu ms", (unsigned long)delay);

    esp_err_t err = esp_timer_start_once(reconnect_timer, (uint64_t)delay * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not start reconnect timer: %s", esp_err_to_name(err));
        return;
    }

    if (reconnect_delay_ms < RECONNECT_MAX_MS) {
        reconnect_delay_ms *= 2U;
        if (reconnect_delay_ms > RECONNECT_MAX_MS) {
            reconnect_delay_ms = RECONNECT_MAX_MS;
        }
    }
}

static void configure_ap_network(void)
{
    esp_netif_ip_info_t ip_info = {0};

    IP4_ADDR(&ip_info.ip, 192, 168, 50, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 50, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);

    ESP_ERROR_CHECK(esp_netif_set_ip_info(ap_netif, &ip_info));
    ESP_LOGI(TAG, "ESP32 AP address configured: %s/24", AP_IP_ADDRESS);
}

static void configure_ap_dns(void)
{
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    IP4_ADDR(&dns.ip.u_addr.ip4, 1, 1, 1, 1);

    esp_err_t err = esp_netif_dhcps_stop(ap_netif);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DHCP server stop returned: %s", esp_err_to_name(err));
    }

    err = esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not set AP DNS: %s", esp_err_to_name(err));
    }

    err = esp_netif_dhcps_start(ap_netif);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not restart AP DHCP server: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "AP DHCP DNS configured: 1.1.1.1");
    }
}

static void enable_nat(void)
{
    if (nat_enabled) {
        return;
    }

    esp_err_t err = esp_netif_napt_enable(ap_netif);
    if (err == ESP_OK) {
        nat_enabled = true;
        ESP_LOGI(TAG, "IPv4 NAPT enabled on AP interface");
    } else {
        ESP_LOGE(TAG, "IPv4 NAPT enable failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "Verify CONFIG_LWIP_IP_FORWARD and CONFIG_LWIP_IPV4_NAPT");
    }
}

static void scan_then_connect_task(void *arg);

static void wifi_event_handler(void *arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT) {
        switch (event_id) {
            case WIFI_EVENT_STA_START:
                ESP_LOGI(TAG, "STA started; launching router scan");
                if (xTaskCreate(scan_then_connect_task, "wifi_scan", 4096, NULL, 5, NULL) != pdPASS) {
                    ESP_LOGE(TAG, "Could not create scan task; trying direct connection");
                    (void)esp_wifi_connect();
                }
                break;

            case WIFI_EVENT_STA_DISCONNECTED: {
                wifi_event_sta_disconnected_t *event =
                    (wifi_event_sta_disconnected_t *)event_data;

                sta_connected = false;
                ESP_LOGW(TAG, "Upstream disconnected: reason=%u (%s)",
                         (unsigned int)event->reason,
                         disconnect_reason_name(event->reason));

                if (event->reason == WIFI_REASON_AUTH_EXPIRE ||
                    event->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                    event->reason == WIFI_REASON_AUTH_FAIL) {
                    ESP_LOGW(TAG,
                             "Authentication did not complete. Check router access control, WPA mode, PMF, password and router logs.");
                }

                schedule_reconnect();
                break;
            }

            case WIFI_EVENT_AP_START:
                ESP_LOGI(TAG, "ESP32 access point started: %s", AP_SSID);
                ESP_LOGI(TAG, "Connect client devices to AP IP %s", AP_IP_ADDRESS);
                break;

            case WIFI_EVENT_AP_STACONNECTED: {
                wifi_event_ap_staconnected_t *event =
                    (wifi_event_ap_staconnected_t *)event_data;
                ESP_LOGI(TAG, "Client joined extender (AID=%d)", event->aid);
                break;
            }

            case WIFI_EVENT_AP_STADISCONNECTED: {
                wifi_event_ap_stadisconnected_t *event =
                    (wifi_event_ap_stadisconnected_t *)event_data;
                ESP_LOGI(TAG, "Client left extender (AID=%d)", event->aid);
                break;
            }

            default:
                break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

        sta_connected = true;
        reconnect_delay_ms = RECONNECT_INITIAL_MS;
        if (reconnect_timer != NULL) {
            (void)esp_timer_stop(reconnect_timer);
        }

        ESP_LOGI(TAG, "========================================");
        ESP_LOGI(TAG, "UPSTREAM ROUTER CONNECTED");
        ESP_LOGI(TAG, "STA IP: " IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Gateway: " IPSTR, IP2STR(&event->ip_info.gw));
        ESP_LOGI(TAG, "========================================");

        configure_ap_dns();
        enable_nat();

        ESP_LOGI(TAG, "Extender internet-sharing setup completed");
    }
}

static void scan_then_connect_task(void *arg)
{
    (void)arg;

    scan_upstream_networks();

    ESP_LOGI(TAG, "Starting connection to configured upstream SSID");
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Initial esp_wifi_connect failed: %s", esp_err_to_name(err));
        schedule_reconnect();
    }

    vTaskDelete(NULL);
}

static void wifi_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    sta_netif = esp_netif_create_default_wifi_sta();
    ap_netif = esp_netif_create_default_wifi_ap();

    if (sta_netif == NULL || ap_netif == NULL) {
        ESP_LOGE(TAG, "Failed to create Wi-Fi network interfaces");
        abort();
    }

    configure_ap_network();

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));

    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t ap_config = {0};
    const size_t ap_ssid_len = strlen(AP_SSID);
    const size_t ap_password_len = strlen(AP_PASSWORD);
    memcpy(ap_config.ap.ssid, AP_SSID, ap_ssid_len);
    memcpy(ap_config.ap.password, AP_PASSWORD, ap_password_len);
    ap_config.ap.ssid_len = (uint8_t)ap_ssid_len;
    ap_config.ap.channel = AP_CHANNEL;
    ap_config.ap.max_connection = AP_MAX_CLIENTS;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_config.ap.pmf_cfg.required = false;

    wifi_config_t sta_config = {0};
    const size_t router_ssid_len = strlen(ROUTER_SSID);
    const size_t router_password_len = strlen(ROUTER_PASSWORD);
    memcpy(sta_config.sta.ssid, ROUTER_SSID, router_ssid_len);
    memcpy(sta_config.sta.password, ROUTER_PASSWORD, router_password_len);

    /*
     * WIFI_AUTH_WPA2_PSK is a minimum authentication threshold.
     * It does not force the router to use WPA2; it rejects networks below
     * that security level. Keep it for this WPA2-Personal test setup.
     */
    sta_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    sta_config.sta.pmf_cfg.capable = true;
    sta_config.sta.pmf_cfg.required = false;
    sta_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_callback,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_reconnect"
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &reconnect_timer));

    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "SUPERJP ESP32 NAT EXTENDER");
    ESP_LOGI(TAG, "Mode: AP + STA");
    ESP_LOGI(TAG, "Upstream SSID: %s", ROUTER_SSID);
    ESP_LOGI(TAG, "Extender SSID: %s", AP_SSID);
    ESP_LOGI(TAG, "Extender IP: %s", AP_IP_ADDRESS);
    ESP_LOGI(TAG, "Maximum clients: %d", AP_MAX_CLIENTS);
    ESP_LOGI(TAG, "NAPT: waiting for upstream IP");
    ESP_LOGI(TAG, "========================================");
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    if (!validate_configuration()) {
        ESP_LOGE(TAG, "Configuration validation failed; Wi-Fi will not start");
        return;
    }

    wifi_init();
}
