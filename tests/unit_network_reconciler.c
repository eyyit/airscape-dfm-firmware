/* SPDX-FileCopyrightText: 2026 the DFM firmware contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include "../main/network.c"
#include <assert.h>
#include <setjmp.h>

esp_event_base_t WIFI_EVENT = "WIFI_EVENT";
esp_event_base_t IP_EVENT = "IP_EVENT";

static int64_t fake_now;
static uint32_t fake_rand_val;
static wifi_ps_type_t fake_ps_mode = WIFI_PS_NONE;
static esp_err_t fake_ap_err = ESP_OK;
static wifi_ap_record_t fake_ap;
static esp_err_t fake_connect_err = ESP_OK;
static int fake_connects;
static int fake_disconnects;
static int fake_scan_starts;
static int fake_scan_stops;
static uint16_t fake_scan_count;
static wifi_ap_record_t fake_scan_records[16];
static dfm_ota_status_t fake_ota;
static dfm_runtime_t published_network;
static char fake_ssid[33];
static char fake_password[65];
static void (*fake_ap_hook)(void);
static void (*fake_dequeue_hook)(QueueHandle_t);

static jmp_buf worker_jmp;
static int worker_steps_remaining;

const char *esp_err_to_name(esp_err_t code) {
    if (code == ESP_OK) return "ESP_OK";
    if (code == ESP_ERR_WIFI_NOT_CONNECT) return "ESP_ERR_WIFI_NOT_CONNECT";
    return "ESP_FAIL";
}
int64_t esp_timer_get_time(void) { return fake_now; }
uint32_t esp_random(void) { return fake_rand_val; }
esp_err_t gpio_config(const gpio_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t gpio_set_level(int pin, uint32_t level) { (void)pin; (void)level; return ESP_OK; }
esp_err_t nvs_open_from_partition(const char *part, const char *ns, nvs_open_mode_t mode, nvs_handle_t *out) {
    (void)part; (void)ns; (void)mode; *out = 1; return ESP_OK;
}
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) {
    (void)h;
    const char *src = strcmp(key, "wifi_ssid") == 0 ? fake_ssid : fake_password;
    size_t n = strlen(src) + 1;
    if (!src[0] || n > *len) return ESP_FAIL;
    memcpy(out, src, n); *len = n; return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t esp_netif_init(void) { return ESP_OK; }
static int fake_netif_obj;
esp_netif_t *esp_netif_create_default_wifi_sta(void) { return &fake_netif_obj; }
esp_err_t esp_netif_set_hostname(esp_netif_t *netif, const char *name) { (void)netif; (void)name; return ESP_OK; }
esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
    void (*handler)(void *, esp_event_base_t, int32_t, void *), void *arg) {
    (void)base; (void)id; (void)handler; (void)arg; return ESP_OK;
}
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t esp_wifi_set_storage(wifi_storage_t storage) { (void)storage; return ESP_OK; }
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) { (void)mode; return ESP_OK; }
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *cfg) { (void)iface; (void)cfg; return ESP_OK; }
esp_err_t esp_wifi_start(void) { return ESP_OK; }
esp_err_t esp_wifi_connect(void) { fake_connects++; return fake_connect_err; }
esp_err_t esp_wifi_disconnect(void) { fake_disconnects++; return ESP_OK; }
esp_err_t esp_wifi_set_ps(wifi_ps_type_t mode) { fake_ps_mode = mode; return ESP_OK; }
esp_err_t esp_wifi_get_ps(wifi_ps_type_t *mode) { *mode = fake_ps_mode; return ESP_OK; }
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) {
    if (fake_ap_hook) {
        void (*hook)(void) = fake_ap_hook;
        fake_ap_hook = NULL;
        hook();
    }
    if (fake_ap_err != ESP_OK) return fake_ap_err;
    *ap = fake_ap;
    return ESP_OK;
}
esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *cfg, bool block) {
    (void)cfg; (void)block; fake_scan_starts++; return ESP_OK;
}
esp_err_t esp_wifi_scan_stop(void) { fake_scan_stops++; return ESP_OK; }
esp_err_t esp_wifi_clear_ap_list(void) { return ESP_OK; }
esp_err_t esp_wifi_scan_get_ap_records(uint16_t *count, wifi_ap_record_t *records) {
    uint16_t n = fake_scan_count < *count ? fake_scan_count : *count;
    memcpy(records, fake_scan_records, n * sizeof(wifi_ap_record_t));
    *count = n;
    return ESP_OK;
}

static fake_queue_t fake_q;
static uint8_t fake_q_storage[64];
QueueHandle_t xQueueCreate(size_t len, size_t item_size) {
    assert(len * item_size <= sizeof(fake_q_storage));
    fake_q = (fake_queue_t){
        .capacity = len, .item_size = item_size, .storage = fake_q_storage
    };
    return &fake_q;
}
int xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks) {
    (void)ticks;
    if (!q || q->count >= q->capacity) return pdFALSE;
    memcpy(q->storage + q->tail * q->item_size, item, q->item_size);
    q->tail = (q->tail + 1) % q->capacity;
    q->count++;
    return pdTRUE;
}
int xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks) {
    if (ticks > 0) {
        if (worker_steps_remaining <= 0) longjmp(worker_jmp, 1);
        worker_steps_remaining--;
        if (q->count == 0) {
            fake_now += (int64_t)ticks * 1000LL;
            return pdFALSE;
        }
    }
    if (!q || q->count == 0) return pdFALSE;
    memcpy(item, q->storage + q->head * q->item_size, q->item_size);
    q->head = (q->head + 1) % q->capacity;
    q->count--;
    if (fake_dequeue_hook) fake_dequeue_hook(q);
    return pdTRUE;
}
int xTaskCreate(void (*fn)(void *), const char *name, uint32_t stack, void *arg,
    unsigned prio, TaskHandle_t *out) {
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)out;
    return pdPASS;
}

void runtime_log(const char *format, ...) { (void)format; }
void runtime_config_read(dfm_config_t *config) { memset(config, 0, sizeof(*config)); }
void runtime_update_network(const dfm_runtime_t *n) { published_network = *n; }
void dfm_ota_status(dfm_ota_status_t *status) { *status = fake_ota; }

static void run_worker_cycles(int cycles) {
    worker_steps_remaining = cycles;
    if (setjmp(worker_jmp) == 0) {
        network_worker(NULL);
    }
}

static void reset_env(void) {
    fake_now = 1000000LL;
    fake_rand_val = 0; /* deterministic zero jitter */
    fake_ps_mode = WIFI_PS_NONE;
    fake_ap_err = ESP_OK;
    fake_ap = (wifi_ap_record_t){
        .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
        .primary = 6,
        .rssi = -55,
        .authmode = WIFI_AUTH_WPA2_PSK
    };
    strcpy((char *)fake_ap.ssid, "unit-test");
    fake_connect_err = ESP_OK;
    fake_connects = 0;
    fake_disconnects = 0;
    fake_scan_starts = 0;
    fake_scan_stops = 0;
    fake_scan_count = 0;
    memset(&fake_ota, 0, sizeof(fake_ota));
    memset(&published_network, 0, sizeof(published_network));
    memset(&network, 0, sizeof(network));
    initialized = false;
    fake_ap_hook = NULL;
    fake_dequeue_hook = NULL;
    strcpy(fake_ssid, "unit-test");
    strcpy(fake_password, "test-only-passphrase");
    network_start();
    assert(initialized && network.provisioned);
}

static void bring_up_link(void) {
    ip_event_got_ip_t ip = {
        .ip_info = {.ip = {0x550200c0}, .gw = {0x010200c0}, .netmask = {0x00ffffff}}
    };
    fake_ap_err = ESP_OK;
    event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &ip);
    run_worker_cycles(1);
    assert(published_network.connected);
    assert(published_network.link_state == DFM_LINK_UP);
    assert(strcmp(published_network.ip, "192.0.2.85") == 0);
    assert(strcmp(published_network.bssid, "02:00:00:00:00:01") == 0);
}

static void race_disconnect_cb(void) {
    wifi_event_sta_disconnected_t disc = {.reason = 201};
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &disc);
}

static void refill_queue_cb(QueueHandle_t q) {
    uint8_t hint = 1;
    xQueueSend(q, &hint, 0);
}

int main(void) {
    /* 1. Core M-43 regression: queue filled with non-disconnect events, sole disconnect overflows queue. */
    reset_env();
    bring_up_link();
    int connects_before = fake_connects;
    for (int i = 0; i < NETWORK_QUEUE_DEPTH; i++) {
        event_handler(NULL, WIFI_EVENT, WIFI_EVENT_SCAN_DONE, NULL);
    }
    assert(events->count == NETWORK_QUEUE_DEPTH);
    wifi_event_sta_disconnected_t disc = {.reason = 200};
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &disc);
    assert(mailbox.queue_drops == 1);
    fake_ap_err = ESP_ERR_WIFI_NOT_CONNECT;

    /* Within a single 500ms reconciliation cycle, cached connectivity and IP/BSSID must clear. */
    run_worker_cycles(1);
    assert(!published_network.connected);
    assert(published_network.link_state == DFM_LINK_DISCONNECTED);
    assert(published_network.disconnect_reason == 200);
    assert(published_network.disconnect_epoch == 1);
    assert(published_network.event_queue_drops == 1);
    assert(published_network.ip[0] == 0 && published_network.gateway[0] == 0);
    assert(published_network.netmask[0] == 0 && published_network.bssid[0] == 0);
    assert(published_network.channel == 0 && published_network.rssi == -127);
    uint64_t scheduled_deadline = published_network.next_retry_us;
    assert(scheduled_deadline > (uint64_t)fake_now);

    /* Advance past backoff deadline (1s = two 500ms cycles); reconnect must fire deterministically. */
    run_worker_cycles(2);
    assert(fake_connects == connects_before + 1);
    assert(published_network.reconnects == (uint64_t)fake_connects);

    /* 2. Stale GOT_IP before newer disconnect must never mark link up. */
    reset_env();
    ip_event_got_ip_t ip = {
        .ip_info = {.ip = {0x550200c0}, .gw = {0x010200c0}, .netmask = {0x00ffffff}}
    };
    event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &ip);
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &disc);
    fake_ap_err = ESP_OK; /* even if driver AP info hasn't cleared yet */
    run_worker_cycles(1);
    assert(!published_network.connected);
    assert(published_network.ip[0] == 0);

    /* 3. Callback-during-reconciliation race: disconnect arrives mid-reconciliation before publishing "up". */
    reset_env();
    event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &ip);
    fake_ap_err = ESP_OK;
    fake_ap_hook = race_disconnect_cb;
    run_worker_cycles(1);
    assert(!published_network.connected);
    assert(published_network.link_state == DFM_LINK_DISCONNECTED);
    run_worker_cycles(1);
    assert(!published_network.connected);
    assert(published_network.disconnect_reason == 201);
    assert(published_network.next_retry_us > 0);

    /* 4. Dropped GOT_IP wake-up hint still transitions to connected on next 500ms tick. */
    reset_env();
    for (int i = 0; i < NETWORK_QUEUE_DEPTH; i++) {
        uint8_t h = 1;
        assert(xQueueSend(events, &h, 0) == pdTRUE);
    }
    event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &ip);
    assert(mailbox.queue_drops == 1);
    fake_ap_err = ESP_OK;
    run_worker_cycles(1);
    assert(published_network.connected);
    assert(strcmp(published_network.ip, "192.0.2.85") == 0);
    assert(published_network.event_queue_drops == 1);

    /* 5. Dropped SCAN_DONE wake-up hint still completes active roam scan. */
    reset_env();
    bring_up_link();
    fake_ap.rssi = -80;
    network.rssi = -80;
    fake_now = 262000000LL;
    weak_since = 200000000LL;
    next_scan = 0;
    roaming_tick(fake_now, false);
    assert(scanning && fake_scan_starts == 1);
    fake_scan_count = 1;
    fake_scan_records[0] = (wifi_ap_record_t){
        .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02},
        .rssi = -55,
        .authmode = WIFI_AUTH_WPA2_PSK
    };
    strcpy((char *)fake_scan_records[0].ssid, "unit-test");
    for (int i = 0; i < NETWORK_QUEUE_DEPTH; i++) {
        uint8_t h = 1;
        assert(xQueueSend(events, &h, 0) == pdTRUE);
    }
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_SCAN_DONE, NULL);
    assert(mailbox.queue_drops == 1);
    int disc_before = fake_disconnects;
    run_worker_cycles(1);
    assert(!scanning && fake_disconnects == disc_before + 1);

    /* 6. DHCP loss (IP_EVENT_STA_LOST_IP) while associated clears connected and schedules bounded retry. */
    reset_env();
    bring_up_link();
    event_handler(NULL, IP_EVENT, IP_EVENT_STA_LOST_IP, NULL);
    run_worker_cycles(1);
    assert(!published_network.connected);
    assert(published_network.link_state == DFM_LINK_ASSOCIATED);
    assert(published_network.ip[0] == 0);
    assert(published_network.next_retry_us > 0);

    /* 7. Association loss reported by driver (ESP_ERR_WIFI_NOT_CONNECT) without disconnect event. */
    reset_env();
    bring_up_link();
    fake_ap_err = ESP_ERR_WIFI_NOT_CONNECT;
    connects_before = fake_connects;
    run_worker_cycles(1);
    assert(!published_network.connected);
    assert(published_network.link_state == DFM_LINK_DISCONNECTED);
    assert(published_network.ip[0] == 0 && published_network.bssid[0] == 0);
    run_worker_cycles(3);
    assert(fake_connects == connects_before + 1);

    /* 8. Unexpected driver error (ESP_FAIL) -> degraded state + bounded retry + clean recovery. */
    reset_env();
    bring_up_link();
    fake_ap_err = ESP_FAIL;
    run_worker_cycles(1);
    assert(!published_network.connected);
    assert(published_network.link_state == DFM_LINK_DEGRADED);
    assert(published_network.next_retry_us > 0);
    fake_ap_err = ESP_OK;
    run_worker_cycles(1);
    assert(published_network.connected);
    assert(published_network.link_state == DFM_LINK_UP);

    /* 9. Duplicate disconnects & repeated reconciliations must not postpone retry_at; 15s attempt timeout holds. */
    reset_env();
    bring_up_link();
    fake_ap_err = ESP_ERR_WIFI_NOT_CONNECT;
    for (int i = 0; i < 5; i++) {
        event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &disc);
    }
    run_worker_cycles(1);
    uint64_t deadline = published_network.next_retry_us;
    /* One 500ms tick later (still before 1s backoff): deadline must NOT shift forward. */
    run_worker_cycles(1);
    assert(published_network.next_retry_us == deadline);
    connects_before = fake_connects;
    run_worker_cycles(1);
    assert(fake_connects == connects_before + 1);
    /* After attempt, 15s connection-attempt timeout is set. */
    assert(published_network.next_retry_us == (uint64_t)(fake_now + NETWORK_CONNECT_TIMEOUT_US));

    /* 10. Continuous queue pressure cannot starve reconciliation (bounded drain budget). */
    reset_env();
    bring_up_link();
    fake_ap_err = ESP_ERR_WIFI_NOT_CONNECT;
    uint8_t hint = 1;
    assert(xQueueSend(events, &hint, 0) == pdTRUE);
    fake_dequeue_hook = refill_queue_cb;
    uint64_t recon_before = published_network.reconciliations;
    run_worker_cycles(1);
    fake_dequeue_hook = NULL;
    assert(published_network.reconciliations == recon_before + 1);
    assert(!published_network.connected);

    /* 11. OTA interlocks block/abort elective roaming (busy, selected, pending_verify) but allow necessary reconnect. */
    reset_env();
    bring_up_link();
    fake_ap.rssi = -80;
    network.rssi = -80;
    fake_now = 262000000LL;
    weak_since = 200000000LL;
    next_scan = 0;
    fake_ota.pending_verify = true;
    roaming_tick(fake_now, false);
    assert(!scanning && fake_scan_starts == 0);
    fake_ota.pending_verify = false;
    roaming_tick(fake_now, false);
    assert(scanning && fake_scan_starts == 1);
    fake_ota.pending_verify = true;
    roaming_tick(fake_now + 1000, false);
    assert(!scanning && fake_scan_stops == 1);

    /* Necessary reconnect still proceeds while OTA is busy/selected/pending_verify. */
    fake_ota.busy = true;
    fake_ota.selected = true;
    fake_ota.pending_verify = true;
    fake_ap_err = ESP_ERR_WIFI_NOT_CONNECT;
    connects_before = fake_connects;
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &disc);
    run_worker_cycles(4);
    assert(fake_connects == connects_before + 1);

    puts("PASS network_reconciler: overflow disconnect, stale GOT_IP, race, dropped hints, DHCP loss, driver error, backoff, queue starvation, OTA interlocks");
    return 0;
}
