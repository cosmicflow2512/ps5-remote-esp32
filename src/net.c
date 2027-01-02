/* Wi-Fi (station, or setup access point when no network is configured), ping, console presence. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "ping/ping_sock.h"
#include "lwip/sockets.h"
#include <fcntl.h>
#include <errno.h>
#include <stdatomic.h>
#include "lwip/ip_addr.h"

#include "app.h"

#if __has_include("wifi_secrets.h")
#include "wifi_secrets.h"   /* optional build-time default, see wifi_secrets.example.h */
#endif

static const char *TAG = "net";

#define BIT_GOT_IP      BIT0
#define BOOT_BUTTON     GPIO_NUM_0
#define PRESENCE_MS     15000

static EventGroupHandle_t s_ev;
static SemaphoreHandle_t s_ping_lock;
static char s_ip[16];
static bool s_ap_mode;
static bool s_started_services;
static volatile int s_state = CONSOLE_UNKNOWN;
static volatile int s_jb = -1;
static esp_netif_t *s_sta;

bool net_connected(void) { return s_ev && (xEventGroupGetBits(s_ev) & BIT_GOT_IP); }
bool net_ap_mode(void) { return s_ap_mode; }
const char *net_ip(void) { return s_ip; }
int console_state(void) { return g_cfg.ps5_ip[0] ? s_state : CONSOLE_UNKNOWN; }
int console_jailbroken(void) { return (g_cfg.ps5_ip[0] && g_cfg.jb_port) ? s_jb : -1; }
int ps5_online(void)
{
    int st = console_state();
    return st == CONSOLE_UNKNOWN ? -1 : (st == CONSOLE_ON ? 1 : 0);
}
const char *console_state_str(int st)
{
    switch (st) {
    case CONSOLE_ON: return "on";
    case CONSOLE_STANDBY: return "standby";
    case CONSOLE_OFF: return "off";
    default: return "unknown";
    }
}

void net_wait_connected(void)
{
    xEventGroupWaitBits(s_ev, BIT_GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);
}

bool net_wait_connected_ms(uint32_t ms)
{
    return xEventGroupWaitBits(s_ev, BIT_GOT_IP, pdFALSE, pdTRUE, pdMS_TO_TICKS(ms)) & BIT_GOT_IP;
}

void net_ssid(char *out, size_t len)
{
    if (!len) return;
    out[0] = 0;
    wifi_config_t wc = {0};
    if (esp_wifi_get_config(s_ap_mode ? WIFI_IF_AP : WIFI_IF_STA, &wc) != ESP_OK) return;
    const uint8_t *ssid = s_ap_mode ? wc.ap.ssid : wc.sta.ssid;
    size_t n = strnlen((const char *)ssid, 32);   /* 32 bytes without terminator are valid */
    if (n >= len) n = len - 1;
    memcpy(out, ssid, n);
    out[n] = 0;
}

int net_rssi(void)
{
    wifi_ap_record_t ap;
    if (!net_connected() || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
    return ap.rssi;
}

static void services_task(void *arg)
{
    web_start();
    if (!update_running()) ha_mqtt_start();
    vTaskDelete(NULL);
}

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_ev, BIT_GOT_IP);
        s_ip[0] = 0;
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        ESP_LOGI(TAG, "IP address %s  ->  http://%s/", s_ip, s_ip);
        xEventGroupSetBits(s_ev, BIT_GOT_IP);
        if (!s_started_services) {
            /* not in this event handler: the system event task has a small stack */
            s_started_services = true;
            xTaskCreate(services_task, "services", 6144, NULL, 5, NULL);
        }
    }
}

/* ------------------------------------------------------------------ ping */

typedef struct {
    SemaphoreHandle_t done;
    uint32_t          replies;
    atomic_int        state;        /* whoever comes second (see below) frees the context */
} ping_ctx_t;
enum { PING_RUNNING, PING_ENDED, PING_ABANDONED };

static void ping_free(ping_ctx_t *ctx)
{
    vSemaphoreDelete(ctx->done);
    free(ctx);
}

static void ping_ok(esp_ping_handle_t h, void *arg) { ((ping_ctx_t *)arg)->replies++; }
static void ping_end(esp_ping_handle_t h, void *arg)
{
    ping_ctx_t *ctx = arg;
    if (atomic_exchange(&ctx->state, PING_ENDED) == PING_ABANDONED) ping_free(ctx);
    else xSemaphoreGive(ctx->done);
}

bool net_ping(const char *ip, int count, int timeout_ms)
{
    if (!ip || !ip[0] || !net_connected()) return false;
    ip_addr_t target;
    if (!ipaddr_aton(ip, &target)) return false;
    xSemaphoreTake(s_ping_lock, portMAX_DELAY);
    /* on the heap: the ping task calls on_ping_end asynchronously, so the context
       must outlive this function if that callback is late */
    ping_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx || !(ctx->done = xSemaphoreCreateBinary())) { free(ctx); xSemaphoreGive(s_ping_lock); return false; }
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr = target;
    cfg.count = count;
    cfg.timeout_ms = timeout_ms;
    cfg.interval_ms = 300;
    cfg.task_stack_size = 3072;
    esp_ping_callbacks_t cbs = {.cb_args = ctx, .on_ping_success = ping_ok, .on_ping_timeout = NULL, .on_ping_end = ping_end};
    esp_ping_handle_t h = NULL;
    bool ok = false, ended = true;
    if (esp_ping_new_session(&cfg, &cbs, &h) == ESP_OK) {
        esp_ping_start(h);
        ended = xSemaphoreTake(ctx->done, pdMS_TO_TICKS(count * (timeout_ms + 400) + 2000)) == pdTRUE;
        esp_ping_stop(h);
        if (!ended) ended = xSemaphoreTake(ctx->done, pdMS_TO_TICKS(timeout_ms + 1000)) == pdTRUE;
        esp_ping_delete_session(h);
        ok = ctx->replies > 0;
    }
    if (!ended && atomic_exchange(&ctx->state, PING_ABANDONED) == PING_ENDED) {
        xSemaphoreTake(ctx->done, portMAX_DELAY);       /* it ended just now and is about to give this */
        ended = true;
    }
    if (ended) ping_free(ctx);
    else ESP_LOGW(TAG, "ping session still running, it frees its context when it ends");
    xSemaphoreGive(s_ping_lock);
    return ok;
}

/* -------------------------------------------------------- console state */

/* PlayStation device discovery protocol (as used by Remote Play clients):
   a UDP "SRCH" to port 9302 is answered with "HTTP/1.1 200 Ok" when the console
   is on and "HTTP/1.1 620 Server Standby" in rest mode. No answer: off, or the
   port is blocked. */
#define DDP_PORT 9302
static const char DDP_SRCH[] = "SRCH * HTTP/1.1\ndevice-discovery-protocol-version:00030010\n";

static int ddp_query(const char *ip)
{
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(DDP_PORT)};
    if (inet_pton(AF_INET, ip, &to.sin_addr) != 1) return CONSOLE_UNKNOWN;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return CONSOLE_UNKNOWN;
    struct timeval tv = {.tv_sec = 0, .tv_usec = 600000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int result = CONSOLE_UNKNOWN;
    char buf[256];
    for (int attempt = 0; attempt < 4 && result == CONSOLE_UNKNOWN; attempt++) {
        sendto(fd, DDP_SRCH, sizeof(DDP_SRCH) - 1, 0, (struct sockaddr *)&to, sizeof(to));
        int n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) continue;
        buf[n] = 0;
        if (strstr(buf, " 200")) result = CONSOLE_ON;
        else if (strstr(buf, " 620")) result = CONSOLE_STANDBY;
    }
    close(fd);
    return result;
}

static bool s_ddp_seen;   /* the console has answered discovery since boot */

int net_console_query(void)
{
    if (!g_cfg.ps5_ip[0] || !net_connected()) return CONSOLE_UNKNOWN;
    int st = ddp_query(g_cfg.ps5_ip);
    if (st != CONSOLE_UNKNOWN) { s_ddp_seen = true; return st; }
    if (!net_ping(g_cfg.ps5_ip, 2, 800)) return CONSOLE_OFF;
    /* Answers ping but not discovery. If discovery worked before, the console is
       in rest mode (it can stop answering discovery there but keep answering ping).
       If discovery never worked, UDP 9302 is probably blocked: treat ping as on. */
    return s_ddp_seen ? CONSOLE_STANDBY : CONSOLE_ON;
}

bool net_tcp_open(const char *ip, uint16_t port, int timeout_ms)
{
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (!port || inet_pton(AF_INET, ip, &to.sin_addr) != 1) return false;
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return false;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    bool open = false;
    int r = connect(fd, (struct sockaddr *)&to, sizeof(to));
    if (r == 0) {
        open = true;
    } else if (errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
        if (select(fd + 1, NULL, &wfds, NULL, &tv) > 0) {
            int so_err = 0;
            socklen_t l = sizeof(so_err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &l);
            open = (so_err == 0);
        }
    }
    close(fd);
    return open;
}

int jailbreak_check(void)
{
    if (!g_cfg.ps5_ip[0] || !g_cfg.jb_port || !net_connected()) return -1;
    return net_tcp_open(g_cfg.ps5_ip, g_cfg.jb_port, 1500) ? 1 : 0;
}

static void presence_task(void *arg)
{
    for (;;) {
        int st = CONSOLE_UNKNOWN, jb = -1;
        if (g_cfg.ps5_ip[0] && net_connected()) {
            st = net_console_query();
            if (st == CONSOLE_ON) jb = jailbreak_check();
            else if (st == CONSOLE_OFF) jb = g_cfg.jb_port ? 0 : -1;
            else jb = s_jb;     /* rest mode: keep the last known value */
        }
        if (st != s_state || jb != s_jb) {
            if (st != s_state) ESP_LOGI(TAG, "console %s", console_state_str(st));
            if (jb != s_jb && jb >= 0) ESP_LOGI(TAG, "jailbreak port %u %s", g_cfg.jb_port, jb ? "open" : "closed");
            s_state = st;
            s_jb = jb;
            app_notify();
        }
        payload_auto_refresh(st == CONSOLE_ON);
        update_tick();
        vTaskDelay(pdMS_TO_TICKS(PRESENCE_MS));
    }
}

/* ----------------------------------------------------------- boot button */

static void button_task(void *arg)
{
    gpio_reset_pin(BOOT_BUTTON);
    gpio_set_direction(BOOT_BUTTON, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BOOT_BUTTON, GPIO_PULLUP_ONLY);
    int held = 0;
    for (;;) {
        if (gpio_get_level(BOOT_BUTTON) == 0) {
            held += 100;
            if (held == 5000) {
                ESP_LOGW(TAG, "BOOT held 5 s: forgetting Wi-Fi and IP address, restarting into setup mode");
                esp_wifi_restore();
                char err[8];
                settings_set_address("", "", "", "", err, sizeof(err));   /* back to DHCP */
                settings_save_address();
                restart_later(500);
            }
        } else {
            held = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* ----------------------------------------------------------------- setup */

const char *net_set_wifi(const char *ssid, const char *pass)
{
    size_t sl = ssid ? strlen(ssid) : 0, pl = pass ? strlen(pass) : 0;
    if (sl == 0) return "SSID is empty";
    if (sl > 32) return "SSID longer than 32 bytes";
    if (pl > 64 || (pl > 0 && pl < 8)) return "password must be 8-63 characters (or 64 hex digits), or empty for an open network";
    wifi_config_t wc = {0};
    memcpy(wc.sta.ssid, ssid, sl);              /* 32 bytes without terminator are valid */
    if (pl) memcpy(wc.sta.password, pass, pl);
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    /* the station interface must be enabled to store its config (setup AP mode) */
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_AP) {
        esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (e != ESP_OK) { ESP_LOGE(TAG, "set APSTA: %s", esp_err_to_name(e)); return "could not enable the station interface"; }
    }
    esp_err_t e = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (e != ESP_OK) { ESP_LOGE(TAG, "set config: %s", esp_err_to_name(e)); return "could not store the Wi-Fi settings"; }
    return NULL;
}

/* Fixed address instead of DHCP. Set before the start: ESP-IDF applies it on every connect and reports GOT_IP. */
static void set_static_ip(void)
{
    if (!g_cfg.sta_ip[0]) return;
    esp_netif_ip_info_t info = {0};
    info.ip.addr = ipaddr_addr(g_cfg.sta_ip);
    info.netmask.addr = ipaddr_addr(g_cfg.sta_mask);
    if (g_cfg.sta_gw[0]) info.gw.addr = ipaddr_addr(g_cfg.sta_gw);
    esp_err_t e = esp_netif_dhcpc_stop(s_sta);
    if (e == ESP_OK) e = esp_netif_set_ip_info(s_sta, &info);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "fixed IP address not set (%s), using DHCP", esp_err_to_name(e));
        esp_netif_dhcpc_start(s_sta);
        return;
    }
    const char *dns = g_cfg.sta_dns[0] ? g_cfg.sta_dns : g_cfg.sta_gw;
    if (dns[0]) {
        esp_netif_dns_info_t di = {0};
        di.ip.type = ESP_IPADDR_TYPE_V4;
        di.ip.u_addr.ip4.addr = ipaddr_addr(dns);
        esp_netif_set_dns_info(s_sta, ESP_NETIF_DNS_MAIN, &di);
    }
    ESP_LOGI(TAG, "fixed IP address %s, mask %s, gateway %s", g_cfg.sta_ip, g_cfg.sta_mask, g_cfg.sta_gw[0] ? g_cfg.sta_gw : "-");
}

static void start_ap(void)
{
    s_ap_mode = true;
    esp_netif_create_default_wifi_ap();
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap = {0};
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "PS5-Remote-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = strlen((char *)ap.ap.ssid);
    ap.ap.channel = 6;
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    strlcpy(s_ip, "192.168.4.1", sizeof(s_ip));
    ESP_LOGW(TAG, "no Wi-Fi configured: join \"%s\" and open http://192.168.4.1/", (char *)ap.ap.ssid);
    web_start();
}

void net_init(void)
{
    s_ev = xEventGroupCreate();
    s_ping_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL));
    xTaskCreate(button_task, "button", 3072, NULL, 3, NULL);

    wifi_config_t wc = {0};
    esp_wifi_get_config(WIFI_IF_STA, &wc);       /* persisted by the Wi-Fi driver */
#ifdef WIFI_SSID
    if (wc.sta.ssid[0] == 0) {
        strlcpy((char *)wc.sta.ssid, WIFI_SSID, sizeof(wc.sta.ssid));
        strlcpy((char *)wc.sta.password, WIFI_PASSWORD, sizeof(wc.sta.password));
    }
#endif
    if (wc.sta.ssid[0] == 0) {
        start_ap();
        return;
    }
    s_sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(s_sta, g_cfg.hostname);
    set_static_ip();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (!update_running()) xTaskCreate(presence_task, "presence", 6144, NULL, 3, NULL);
}
