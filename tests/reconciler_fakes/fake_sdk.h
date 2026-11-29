/* SPDX-FileCopyrightText: 2026 the DFM firmware contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef DFM_RECONCILER_FAKE_SDK_H
#define DFM_RECONCILER_FAKE_SDK_H

#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_WIFI_NOT_CONNECT 0x3007

#define ESP_ERROR_CHECK(x) do { assert((x) == ESP_OK); } while (0)
#define configASSERT(x) assert(x)

typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) do { (void)(m); } while (0)
#define portEXIT_CRITICAL(m) do { (void)(m); } while (0)

typedef void *TaskHandle_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

typedef struct fake_queue {
    size_t capacity;
    size_t item_size;
    size_t count;
    size_t head;
    size_t tail;
    uint8_t *storage;
} fake_queue_t;
typedef fake_queue_t *QueueHandle_t;

typedef const char *esp_event_base_t;
#define ESP_EVENT_ANY_ID (-1)

typedef struct { uint32_t addr; } esp_ip4_addr_t;
typedef struct {
    esp_ip4_addr_t ip;
    esp_ip4_addr_t netmask;
    esp_ip4_addr_t gw;
} esp_netif_ip_info_t;

#define IPSTR "%u.%u.%u.%u"
#define IP2STR(ipaddr) \
    (unsigned)((ipaddr)->addr & 0xffu), \
    (unsigned)(((ipaddr)->addr >> 8) & 0xffu), \
    (unsigned)(((ipaddr)->addr >> 16) & 0xffu), \
    (unsigned)(((ipaddr)->addr >> 24) & 0xffu)

typedef void esp_netif_t;

typedef enum {
    WIFI_MODE_STA = 1
} wifi_mode_t;

typedef enum {
    WIFI_IF_STA = 0
} wifi_interface_t;

typedef enum {
    WIFI_STORAGE_RAM = 1
} wifi_storage_t;

typedef enum {
    WIFI_PS_NONE = 0,
    WIFI_PS_MIN_MODEM = 1
} wifi_ps_type_t;

typedef enum {
    WIFI_AUTH_OPEN = 0,
    WIFI_AUTH_WPA2_PSK = 3,
    WIFI_AUTH_UNKNOWN = 10,
    WIFI_AUTH_MAX = 11
} wifi_auth_mode_t;

typedef enum {
    WIFI_ALL_CHANNEL_SCAN = 1
} wifi_scan_method_t;

typedef enum {
    WIFI_CONNECT_AP_BY_SIGNAL = 0
} wifi_sort_method_t;

typedef enum {
    WIFI_SCAN_TYPE_ACTIVE = 0
} wifi_scan_type_t;

typedef struct {
    bool nvs_enable;
} wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() { .nvs_enable = true }

typedef struct {
    struct {
        uint8_t ssid[32];
        uint8_t password[64];
        struct { wifi_auth_mode_t authmode; } threshold;
        wifi_scan_method_t scan_method;
        wifi_sort_method_t sort_method;
    } sta;
} wifi_config_t;

typedef struct {
    uint8_t bssid[6];
    uint8_t ssid[33];
    uint8_t primary;
    int8_t rssi;
    wifi_auth_mode_t authmode;
} wifi_ap_record_t;

typedef struct {
    uint8_t *ssid;
    wifi_scan_type_t scan_type;
    struct {
        struct { uint32_t min, max; } active;
    } scan_time;
} wifi_scan_config_t;

typedef struct {
    int reason;
} wifi_event_sta_disconnected_t;

typedef struct {
    esp_netif_ip_info_t ip_info;
} ip_event_got_ip_t;

enum {
    WIFI_EVENT_STA_DISCONNECTED = 5,
    WIFI_EVENT_SCAN_DONE = 1
};
enum {
    IP_EVENT_STA_GOT_IP = 1,
    IP_EVENT_STA_LOST_IP = 2
};

typedef enum {
    GPIO_MODE_OUTPUT = 2
} gpio_mode_t;

typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
} gpio_config_t;

typedef int nvs_handle_t;
typedef enum { NVS_READONLY = 0 } nvs_open_mode_t;

typedef struct { int unused; } httpd_req_t;

extern esp_event_base_t WIFI_EVENT;
extern esp_event_base_t IP_EVENT;

const char *esp_err_to_name(esp_err_t code);
int64_t esp_timer_get_time(void);
uint32_t esp_random(void);
esp_err_t gpio_config(const gpio_config_t *cfg);
esp_err_t gpio_set_level(int pin, uint32_t level);
esp_err_t nvs_open_from_partition(const char *part, const char *ns, nvs_open_mode_t mode, nvs_handle_t *out);
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
void nvs_close(nvs_handle_t h);
esp_err_t esp_netif_init(void);
esp_netif_t *esp_netif_create_default_wifi_sta(void);
esp_err_t esp_netif_set_hostname(esp_netif_t *netif, const char *name);
esp_err_t esp_event_loop_create_default(void);
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
    void (*handler)(void *, esp_event_base_t, int32_t, void *), void *arg);
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg);
esp_err_t esp_wifi_set_storage(wifi_storage_t storage);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *cfg);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);
esp_err_t esp_wifi_set_ps(wifi_ps_type_t mode);
esp_err_t esp_wifi_get_ps(wifi_ps_type_t *mode);
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap);
esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *cfg, bool block);
esp_err_t esp_wifi_scan_stop(void);
esp_err_t esp_wifi_clear_ap_list(void);
esp_err_t esp_wifi_scan_get_ap_records(uint16_t *count, wifi_ap_record_t *records);
QueueHandle_t xQueueCreate(size_t len, size_t item_size);
int xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks);
int xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks);
int xTaskCreate(void (*fn)(void *), const char *name, uint32_t stack, void *arg,
    unsigned prio, TaskHandle_t *out);

#endif
