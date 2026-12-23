#include "device.h"
#include "device_config.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_sntp.h"
#include "esp_partition.h"
#include "nvs_flash.h"
#include "nvs.h"
#ifdef AGENT_LUA
#include "scripts.h"
#endif

static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0

static nvs_handle_t s_nvs;

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        printf("[wifi] disconnected, reconnecting...\n");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            printf("[wifi] signal=%d dBm channel=%u\n", (int)ap.rssi, (unsigned)ap.primary);
        }
        printf("[wifi] got ip " IPSTR "\n", IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void) {
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(s_wifi_events ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    snprintf((char *)wc.sta.ssid, sizeof(wc.sta.ssid), "%s", WIFI_SSID);
    snprintf((char *)wc.sta.password, sizeof(wc.sta.password), "%s", WIFI_PASSWORD);
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    /* Voice needs little throughput. Use one 20 MHz channel to avoid
     * overlapping the adjacent channel on crowded 2.4 GHz networks. */
    ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20));
    ESP_ERROR_CHECK(esp_wifi_start());
    puts("[wifi] connecting...");
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(30000));
}

/* Reconnect after access point failure, including during a voice turn. */
static void wifi_watchdog_task(void *arg) {
    (void)arg;
    int offline_ticks = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        if (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) {
            offline_ticks = 0;
            continue;
        }
        offline_ticks++;
        if (offline_ticks == 1 || offline_ticks % 3 == 0) {
            printf("[wifi] offline for %d s, reconnect attempt...\n", offline_ticks * 10);
        }
        esp_wifi_connect();
#ifndef AGENT_LUA
        if (offline_ticks >= 6) {
            printf("[wifi] still offline after 60 s, restarting ESP32\n");
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_restart();
        }
#endif
    }
}

static void sync_time(void) {
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "ntp.tencent.com");
    esp_sntp_init();
    for (int i = 0; i < 150; ++i) {
        time_t now = time(NULL);
        if (now > 1700000000) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    printf("[time] epoch=%ld (%04d-%02d-%02d %02d:%02d:%02d)\n", (long)now,
           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}


void device_start(const agent_chat_t *chat, char id[AGENT_ID_SIZE])
{
    esp_err_t err = nvs_flash_init();
#ifndef AGENT_LUA
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
#endif
    ESP_ERROR_CHECK(err);
    snprintf(id, AGENT_ID_SIZE, "%s", chat->default_id ? chat->default_id : "");
    if (chat->persistent) {
        ESP_ERROR_CHECK(nvs_open(chat->name, NVS_READWRITE, &s_nvs));
        size_t len = AGENT_ID_SIZE;
        char saved[AGENT_ID_SIZE];
        if (nvs_get_str(s_nvs, "conv_id", saved, &len) == ESP_OK && agent_valid_id(saved)) {
            strcpy(id, saved);
        }
    }
#ifdef AGENT_LUA
    scripts_start();
#endif
    wifi_init_sta();
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_ERROR_CHECK(xTaskCreate(wifi_watchdog_task, "wifi_wd", 2048, NULL, 3, NULL)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    sync_time();
}

void device_save_id(const char *id)
{
    if (s_nvs && (nvs_set_str(s_nvs, "conv_id", id) != ESP_OK || nvs_commit(s_nvs) != ESP_OK)) {
        printf("[device] failed to persist conversation ID\n");
    }
}

#define SPOOL_SECTOR_SIZE 4096
static const esp_partition_t *s_spool;
static size_t s_spool_len, s_spool_erased;

static bool spool_begin(void)
{
    s_spool = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "tts_spool");
    s_spool_len = 0;
    s_spool_erased = 0;
    return s_spool != NULL;
}

static bool spool_append(const char *data, size_t len)
{
    if (!s_spool || len == 0) return s_spool != NULL;
    if (len > s_spool->size - s_spool_len) return false;
    size_t need = s_spool_len + len;
    while (s_spool_erased < need) {
        if (esp_partition_erase_range(s_spool, s_spool_erased, SPOOL_SECTOR_SIZE) != ESP_OK) return false;
        s_spool_erased += SPOOL_SECTOR_SIZE;
    }
    if (esp_partition_write(s_spool, s_spool_len, data, len) != ESP_OK) return false;
    s_spool_len += len;
    return true;
}


static bool spool_read(size_t offset, char *data, size_t len)
{
    /* The core publishes committed offsets atomically. Only the writer
     * touches s_spool_len, so a concurrent read never races that counter. */
    return offset <= s_spool->size && len <= s_spool->size - offset &&
           esp_partition_read(s_spool, offset, data, len) == ESP_OK;
}

const agent_spool_t device_spool = {
    .begin = spool_begin, .append = spool_append, .read = spool_read,
};
