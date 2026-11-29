/* SPDX-FileCopyrightText: 2026 the DFM firmware contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include "runtime.h"
#include "device_identity.h"
#include "ota.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/queue.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>

#ifndef ESP_ERR_WIFI_NOT_CONNECT
#define ESP_ERR_WIFI_NOT_CONNECT (0x3007)
#endif

#define NETWORK_QUEUE_DEPTH 8
#define NETWORK_DRAIN_BUDGET 8
#define NETWORK_RECONCILE_PERIOD_MS 500
#define NETWORK_CONNECT_TIMEOUT_US (15LL*1000000)

typedef struct {
    uint64_t generation;
    uint64_t disconnect_epoch;
    int disconnect_reason;
    dfm_link_state_t link_state;
    uint64_t ip_epoch;
    bool ip_valid;
    esp_netif_ip_info_t ip_info;
    uint64_t scan_completion_generation;
    uint64_t queue_drops;
} network_mailbox_t;

typedef struct {
    uint64_t processed_disconnect_epoch;
    uint64_t processed_scan_generation;
    unsigned failures;
    unsigned degraded_errors;
    int64_t retry_at;
} network_reconciler_t;

static portMUX_TYPE mailbox_mux=portMUX_INITIALIZER_UNLOCKED;
static network_mailbox_t mailbox;
static network_reconciler_t reconciler;
static QueueHandle_t events;
static dfm_runtime_t network;
static bool initialized;
/* Fixed bounded policy: no constant scans and no hard BSSID pin/failover trap. */
#define ROAM_WEAK_DBM (-75)
#define ROAM_MIN_DBM (-78)
#define ROAM_GAIN_DB 12
#define ROAM_WEAK_US (60LL*1000000)
#define ROAM_COOLDOWN_US (300LL*1000000)
static int64_t weak_since, scan_started, next_scan;
static bool scanning;
static uint8_t station_ssid[33];
static wifi_ap_record_t roam_records[16];

static void clear_link_state(void) {
    network.connected=false;
    network.connected_us=0;
    network.rssi=-127;
    network.channel=0;
    network.ip[0]=0;
    network.gateway[0]=0;
    network.netmask[0]=0;
    network.bssid[0]=0;
}

static void schedule_reconnect(int64_t now,int reason,const char *cause) {
    unsigned backoff=1u<<(reconciler.failures<5?reconciler.failures:5);
    reconciler.failures++;
    reconciler.retry_at=now+(int64_t)backoff*1000000LL+(int64_t)(esp_random()%250000);
    network.next_retry_us=(uint64_t)reconciler.retry_at;
    runtime_log("Wi-Fi %s reason=%d; reconnect in %u seconds",cause,reason,backoff);
}

static void roaming_tick(int64_t now,bool scan_done) {
    dfm_ota_status_t ota;dfm_ota_status(&ota);
    if(scanning && (!network.connected || ota.busy || ota.selected || ota.pending_verify || now-scan_started>5000000)) {
        esp_wifi_scan_stop();esp_wifi_clear_ap_list();scanning=false;
        network.roam_scan_errors++;return;
    }
    if(scanning && scan_done) {
        wifi_ap_record_t *records=roam_records;uint16_t count=16;scanning=false;
        if(esp_wifi_scan_get_ap_records(&count,records)!=ESP_OK) {
            esp_wifi_clear_ap_list();network.roam_scan_errors++;return;
        }
        wifi_ap_record_t current;
        if(esp_wifi_sta_get_ap_info(&current)!=ESP_OK) return;
        int best=-1;
        for(unsigned i=0;i<count;i++) {
            wifi_ap_record_t *ap=&records[i];
            if(memcmp(ap->bssid,current.bssid,6)==0 || strcmp((char *)ap->ssid,(char *)station_ssid)!=0 ||
               ap->authmode<WIFI_AUTH_WPA2_PSK || ap->authmode>=WIFI_AUTH_UNKNOWN ||
               ap->rssi<ROAM_MIN_DBM ||
               ap->rssi-current.rssi<ROAM_GAIN_DB) continue;
            if(best<0 || ap->rssi>records[best].rssi) best=(int)i;
        }
        if(best>=0 && current.rssi<=ROAM_WEAK_DBM) {
            wifi_ap_record_t *ap=&records[best];
            runtime_log("Roam candidate %02x:%02x:%02x:%02x:%02x:%02x (%d dBm), current %s (%d dBm)",
                ap->bssid[0],ap->bssid[1],ap->bssid[2],ap->bssid[3],ap->bssid[4],ap->bssid[5],ap->rssi,network.bssid,current.rssi);
            if(esp_wifi_disconnect()==ESP_OK) {network.roam_attempts++;weak_since=0;}
            else network.roam_scan_errors++;
            /* Existing all-channel/signal-sorted connect chooses best available;
               never pin a candidate that may have disappeared since the scan. */
        }
    }
    if(!network.connected || network.rssi>ROAM_WEAK_DBM) {weak_since=0;return;}
    if(!weak_since) weak_since=now;
    if(scanning || ota.busy || ota.selected || ota.pending_verify || now<next_scan ||
       now-weak_since<ROAM_WEAK_US || now-(int64_t)network.connected_us<120000000) return;
    wifi_scan_config_t config={0};
    config.ssid=station_ssid;config.scan_type=WIFI_SCAN_TYPE_ACTIVE;
    config.scan_time.active.min=20;config.scan_time.active.max=40;
    next_scan=now+ROAM_COOLDOWN_US;
    if(esp_wifi_scan_start(&config,false)==ESP_OK) {
        scanning=true;scan_started=now;network.roam_scans++;
    } else network.roam_scan_errors++;
}

/* Events are wake-up hints; authoritative observations live in mailbox. */
static void event_handler(void *arg,esp_event_base_t base,int32_t id,void *data) {
    (void)arg;
    if(base==WIFI_EVENT && id==WIFI_EVENT_STA_DISCONNECTED) {
        int reason=data?((wifi_event_sta_disconnected_t *)data)->reason:0;
        portENTER_CRITICAL(&mailbox_mux);
        mailbox.generation++;
        mailbox.disconnect_epoch++;
        mailbox.disconnect_reason=reason;
        mailbox.link_state=DFM_LINK_DISCONNECTED;
        mailbox.ip_valid=false;
        memset(&mailbox.ip_info,0,sizeof(mailbox.ip_info));
        portEXIT_CRITICAL(&mailbox_mux);
    } else if(base==IP_EVENT && id==IP_EVENT_STA_GOT_IP) {
        esp_netif_ip_info_t info={0};
        if(data) info=((ip_event_got_ip_t *)data)->ip_info;
        portENTER_CRITICAL(&mailbox_mux);
        mailbox.generation++;
        mailbox.ip_epoch=mailbox.disconnect_epoch;
        mailbox.ip_info=info;
        mailbox.ip_valid=true;
        mailbox.link_state=DFM_LINK_UP;
        portEXIT_CRITICAL(&mailbox_mux);
    } else if(base==IP_EVENT && id==IP_EVENT_STA_LOST_IP) {
        portENTER_CRITICAL(&mailbox_mux);
        mailbox.generation++;
        mailbox.ip_valid=false;
        memset(&mailbox.ip_info,0,sizeof(mailbox.ip_info));
        if(mailbox.link_state==DFM_LINK_UP) mailbox.link_state=DFM_LINK_ASSOCIATED;
        portEXIT_CRITICAL(&mailbox_mux);
    } else if(base==WIFI_EVENT && id==WIFI_EVENT_SCAN_DONE) {
        portENTER_CRITICAL(&mailbox_mux);
        mailbox.generation++;
        mailbox.scan_completion_generation++;
        portEXIT_CRITICAL(&mailbox_mux);
    } else return;
    uint8_t hint=1;
    if(!events || xQueueSend(events,&hint,0)!=pdTRUE) {
        portENTER_CRITICAL(&mailbox_mux);
        mailbox.queue_drops++;
        portEXIT_CRITICAL(&mailbox_mux);
        runtime_log("network event dropped: queue full");
    }
}

esp_err_t network_power_save(bool enabled) {
    if(!initialized) return ESP_ERR_INVALID_STATE;
    wifi_ps_type_t actual;
    esp_err_t err=esp_wifi_set_ps(enabled?WIFI_PS_MIN_MODEM:WIFI_PS_NONE);
    if(err==ESP_OK) err=esp_wifi_get_ps(&actual);
    if(err==ESP_OK && actual!=(enabled?WIFI_PS_MIN_MODEM:WIFI_PS_NONE)) err=ESP_FAIL;
    return err;
}

void network_reconnect(void) {
    if(initialized) esp_wifi_disconnect();
}

static void network_reconcile_once(int64_t now) {
    network_mailbox_t snap;
    portENTER_CRITICAL(&mailbox_mux);
    snap=mailbox;
    portEXIT_CRITICAL(&mailbox_mux);

    network.reconciliations++;
    network.event_queue_drops=snap.queue_drops;
    network.disconnect_epoch=snap.disconnect_epoch;

    bool scan_done=snap.scan_completion_generation!=reconciler.processed_scan_generation;
    if(scan_done) reconciler.processed_scan_generation=snap.scan_completion_generation;

    if(snap.disconnect_epoch!=reconciler.processed_disconnect_epoch) {
        reconciler.processed_disconnect_epoch=snap.disconnect_epoch;
        reconciler.degraded_errors=0;
        clear_link_state();
        network.disconnect_reason=snap.disconnect_reason;
        network.link_state=DFM_LINK_DISCONNECTED;
        schedule_reconnect(now,snap.disconnect_reason,"disconnected");
    }

    wifi_ap_record_t ap;
    esp_err_t ap_err=esp_wifi_sta_get_ap_info(&ap);
    if(ap_err==ESP_ERR_WIFI_NOT_CONNECT) {
        reconciler.degraded_errors=0;
        if(network.connected || network.link_state!=DFM_LINK_DISCONNECTED) {
            clear_link_state();
            network.link_state=DFM_LINK_DISCONNECTED;
        }
        if(!reconciler.retry_at) schedule_reconnect(now,network.disconnect_reason,"association lost");
    } else if(ap_err==ESP_OK) {
        reconciler.degraded_errors=0;
        bool ip_ready=snap.ip_valid && snap.ip_epoch==snap.disconnect_epoch;
        if(ip_ready) {
            network_mailbox_t verify;
            portENTER_CRITICAL(&mailbox_mux);
            verify=mailbox;
            portEXIT_CRITICAL(&mailbox_mux);
            if(verify.generation!=snap.generation) {
                if(verify.disconnect_epoch!=reconciler.processed_disconnect_epoch ||
                   !verify.ip_valid || verify.ip_epoch!=verify.disconnect_epoch) {
                    clear_link_state();
                    network.link_state=(int)verify.link_state;
                }
            } else {
                bool newly_up=!network.connected;
                network.connected=true;
                network.link_state=DFM_LINK_UP;
                reconciler.failures=0;
                reconciler.retry_at=0;
                network.next_retry_us=0;
                snprintf(network.ip,sizeof(network.ip),IPSTR,IP2STR(&snap.ip_info.ip));
                snprintf(network.gateway,sizeof(network.gateway),IPSTR,IP2STR(&snap.ip_info.gw));
                snprintf(network.netmask,sizeof(network.netmask),IPSTR,IP2STR(&snap.ip_info.netmask));
                network.rssi=ap.rssi;
                network.channel=ap.primary;
                char bssid[18];
                snprintf(bssid,sizeof(bssid),"%02x:%02x:%02x:%02x:%02x:%02x",
                    ap.bssid[0],ap.bssid[1],ap.bssid[2],ap.bssid[3],ap.bssid[4],ap.bssid[5]);
                if(network.bssid[0] && strcmp(network.bssid,bssid)!=0) {
                    runtime_log("Wi-Fi AP %s -> %s channel=%d RSSI=%d",network.bssid,bssid,ap.primary,ap.rssi);
                }
                memcpy(network.bssid,bssid,sizeof(network.bssid));
                if(newly_up) {
                    network.connected_us=(uint64_t)now;
                    dfm_config_t config;runtime_config_read(&config);
                    runtime_log("Wi-Fi connected; applying requested sleep=%d result=%s",config.power_save,
                        esp_err_to_name(network_power_save(config.power_save)));
                }
                wifi_ps_type_t ps;
                if(esp_wifi_get_ps(&ps)==ESP_OK) network.power_save_applied=ps!=WIFI_PS_NONE;
            }
        } else {
            if(network.connected) clear_link_state();
            if(snap.link_state==DFM_LINK_ASSOCIATED) network.link_state=DFM_LINK_ASSOCIATED;
            else network.link_state=DFM_LINK_DISCONNECTED;
            if(!reconciler.retry_at) schedule_reconnect(now,network.disconnect_reason,"no IP");
        }
    } else {
        reconciler.degraded_errors++;
        if(network.connected) clear_link_state();
        network.link_state=DFM_LINK_DEGRADED;
        if(!reconciler.retry_at) schedule_reconnect(now,(int)ap_err,"driver error");
    }

    if(!network.connected && reconciler.retry_at && now>=reconciler.retry_at) {
        network.reconnects++;
        reconciler.retry_at=now+NETWORK_CONNECT_TIMEOUT_US;
        network.next_retry_us=(uint64_t)reconciler.retry_at;
        esp_err_t result=esp_wifi_connect();
        if(result!=ESP_OK) runtime_log("Wi-Fi connect: %s",esp_err_to_name(result));
    }

    roaming_tick(now,scan_done);
    network.next_retry_us=(uint64_t)reconciler.retry_at;
    runtime_update_network(&network);
}

static void network_worker(void *arg) {
    (void)arg;
    for(;;) {
        uint8_t hint=0;
        if(xQueueReceive(events,&hint,pdMS_TO_TICKS(NETWORK_RECONCILE_PERIOD_MS))==pdTRUE) {
            for(unsigned drained=0;drained<NETWORK_DRAIN_BUDGET;drained++) {
                if(xQueueReceive(events,&hint,0)!=pdTRUE) break;
            }
        }
        network_reconcile_once(esp_timer_get_time());
    }
}

void network_start(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    gpio_config_t antenna={.pin_bit_mask=(1ULL<<3)|(1ULL<<14),.mode=GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_config(&antenna));
    gpio_set_level(3,1);gpio_set_level(14,0);gpio_set_level(3,0);
    /* Board mapping established; status LED remains off for this build. */
    gpio_config_t led={.pin_bit_mask=1ULL<<15,.mode=GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_config(&led));gpio_set_level(15,1);
    char ssid[33]={0},password[65]={0};
    nvs_handle_t nvs;size_t len=sizeof(ssid);
    if(nvs_open_from_partition("dfm_data","dfm_provision",NVS_READONLY,&nvs)==ESP_OK) {
        esp_err_t result=nvs_get_str(nvs,"wifi_ssid",ssid,&len);
        len=sizeof(password);nvs_get_str(nvs,"wifi_password",password,&len);
        if(result!=ESP_OK) ssid[0]=0;
        nvs_close(nvs);
    }
    memcpy(station_ssid,ssid,sizeof(station_ssid));
    portENTER_CRITICAL(&mailbox_mux);
    memset(&mailbox,0,sizeof(mailbox));
    portEXIT_CRITICAL(&mailbox_mux);
    memset(&reconciler,0,sizeof(reconciler));
    weak_since=0;scan_started=0;next_scan=0;scanning=false;
    clear_link_state();
    network.link_state=DFM_LINK_DISCONNECTED;
    if(!ssid[0]) {runtime_log("unprovisioned: Wi-Fi disabled; stock credentials never imported");runtime_update_network(&network);return;}
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif=esp_netif_create_default_wifi_sta();configASSERT(netif);
    ESP_ERROR_CHECK(esp_netif_set_hostname(netif,DFM_DEVICE_SHORTNAME));
    events=xQueueCreate(NETWORK_QUEUE_DEPTH,sizeof(uint8_t));configASSERT(events);
    wifi_init_config_t config=WIFI_INIT_CONFIG_DEFAULT();
    config.nvs_enable=false; /* Keep SDK Wi-Fi storage out of stock NVS too. */
    ESP_ERROR_CHECK(esp_wifi_init(&config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,event_handler,NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT,IP_EVENT_STA_GOT_IP,event_handler,NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT,IP_EVENT_STA_LOST_IP,event_handler,NULL));
    wifi_config_t station={0};
    memcpy(station.sta.ssid,ssid,strlen(ssid));memcpy(station.sta.password,password,strlen(password));
    station.sta.threshold.authmode=WIFI_AUTH_WPA2_PSK;
    /* A fast scan can settle on the first weak AP. Scan once at connection
       startup and select the strongest matching AP; no diagnostic scans. */
    station.sta.scan_method=WIFI_ALL_CHANNEL_SCAN;
    station.sta.sort_method=WIFI_CONNECT_AP_BY_SIGNAL;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA,&station));
    memset(password,0,sizeof(password));memset(&station,0,sizeof(station));
    ESP_ERROR_CHECK(esp_wifi_start());initialized=true;
    dfm_config_t settings;runtime_config_read(&settings);
    ESP_ERROR_CHECK(network_power_save(settings.power_save));
    reconciler.retry_at=esp_timer_get_time();
    network.next_retry_us=(uint64_t)reconciler.retry_at;
    network.provisioned=true;runtime_update_network(&network);
    configASSERT(xTaskCreate(network_worker,"dfm_network",4096,NULL,4,NULL)==pdPASS);
}
