/* Firmware updates from the project's GitHub releases.
 *
 * Checking only reads two redirects (no JSON, no API rate limit):
 *   <repo>/releases/latest                          -> <repo>/releases/tag/vX.Y.Z
 *   <repo>/releases/download/vX.Y.Z/firmware.bin    -> storage, or 404 while the build is still running
 *
 * Installing needs more memory than is free next to Bluetooth. Like the wake, the
 * request is stored in RTC memory and the chip restarts: that boot leaves Bluetooth and MQTT off,
 * downloads the firmware into the other OTA slot and restarts again, updated or not. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app.h"

#ifndef UPDATE_REPO_URL
#define UPDATE_REPO_URL "https://github.com/cosmicflow2512/ps5-remote-esp32"
#endif

#define FIRST_CHECK_S    60
#define CHECK_EVERY_S    (24 * 3600)
#define RETRY_S          3600
#define CHECK_STACK      7168
#define INSTALL_STACK    9216
#define CHECK_MIN_HEAP   (38 * 1024)     /* stack and TLS take up to about 30 KB for a moment, Bluetooth needs the rest */
#define CHECK_MIN_BLOCK  (12 * 1024)
#define VER_LEN          16

static const char *TAG = "update";

#define RTC_MAGIC 0x55504431u
typedef struct {
    uint32_t magic;
    uint32_t pending;             /* install on the next boot */
    uint32_t report;              /* tell the result on the next boot */
    char     target[VER_LEN];     /* version to install, empty = latest */
    char     failed[VER_LEN];     /* not installed automatically again */
    char     error[80];
} rtc_t;
static RTC_NOINIT_ATTR rtc_t s_rtc;

static bool s_installing;
static volatile bool s_checking;
static volatile int s_progress;
static char s_latest[VER_LEN];                 /* written once per check, always terminated */
static char s_error[80];
static int64_t s_checked_us;                   /* last successful check, 0 = none */
static int64_t s_next_us = (int64_t)FIRST_CHECK_S * 1000000;

/* ---------------------------------------------------------------- versions */

static bool parse_version(const char *s, unsigned v[3])
{
    char tail;
    return sscanf(s, "%3u.%3u.%3u%c", &v[0], &v[1], &v[2], &tail) == 3;
}

static bool newer(const char *ver)
{
    unsigned a[3], b[3];
    if (!parse_version(ver, a) || !parse_version(FW_VERSION, b)) return false;
    for (int i = 0; i < 3; i++) if (a[i] != b[i]) return a[i] > b[i];
    return false;
}

/* -------------------------------------------------------------- the check */

typedef struct { char location[160]; } hdr_t;

static esp_err_t on_http(esp_http_client_event_t *ev)
{
    hdr_t *h = ev->user_data;
    if (ev->event_id == HTTP_EVENT_ON_HEADER && h && strcasecmp(ev->header_key, "Location") == 0) {
        strlcpy(h->location, ev->header_value, sizeof(h->location));
    }
    return ESP_OK;
}

/* version of the latest release that has a firmware.bin */
static bool fetch_latest(char ver[VER_LEN], char *err, size_t errlen)
{
    hdr_t h = {0};
    esp_http_client_config_t cfg = {
        .url = UPDATE_REPO_URL "/releases/latest",
        .method = HTTP_METHOD_HEAD,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .disable_auto_redirect = true,
        .event_handler = on_http,
        .user_data = &h,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { snprintf(err, errlen, "not enough memory"); return false; }
    bool ok = false;
    esp_err_t e = esp_http_client_perform(c);
    int status = esp_http_client_get_status_code(c);
    const char *tag = strstr(h.location, "/releases/tag/v");
    unsigned v[3];
    if (e != ESP_OK) {
        snprintf(err, errlen, "GitHub not reachable (%s)", esp_err_to_name(e));
    } else if (status != 302 || !tag || !parse_version(tag + 15, v)) {
        snprintf(err, errlen, "no release found (HTTP %d)", status);
    } else {
        snprintf(ver, VER_LEN, "%u.%u.%u", v[0], v[1], v[2]);
        ok = true;
        if (newer(ver)) {
            char url[160];
            snprintf(url, sizeof(url), UPDATE_REPO_URL "/releases/download/v%s/firmware.bin", ver);
            esp_http_client_set_url(c, url);
            e = esp_http_client_perform(c);
            status = esp_http_client_get_status_code(c);
            if (e != ESP_OK || (status != 302 && status != 200)) {
                if (e != ESP_OK) snprintf(err, errlen, "GitHub not reachable (%s)", esp_err_to_name(e));
                else snprintf(err, errlen, "version %s has no firmware file yet (HTTP %d)", ver, status);
                ok = false;
            }
        }
    }
    esp_http_client_cleanup(c);
    return ok;
}

static void check_task(void *arg)
{
    char ver[VER_LEN] = "", err[sizeof(s_error)] = "";
    bool ok = fetch_latest(ver, err, sizeof(err));
    int64_t now = esp_timer_get_time();
    if (ok) {
        if (newer(ver)) ESP_LOGI(TAG, "version %s is available", ver);
        else ESP_LOGI(TAG, "up to date (latest release: %s)", ver);
        strlcpy(s_latest, ver, sizeof(s_latest));
        s_checked_us = now;
    } else {
        ESP_LOGW(TAG, "check failed: %s", err);
    }
    strlcpy(s_error, err, sizeof(s_error));
    s_next_us = now + (int64_t)(ok ? CHECK_EVERY_S : RETRY_S) * 1000000;
    s_checking = false;
    vTaskDelete(NULL);
}

bool update_check(char *err, size_t errlen)
{
    if (s_installing || s_checking) return true;
    if (net_ap_mode() || !net_connected()) { snprintf(err, errlen, "no Wi-Fi connection"); return false; }
    size_t heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_checking = true;
    if (heap < CHECK_MIN_HEAP || block < CHECK_MIN_BLOCK ||
        xTaskCreate(check_task, "update_check", CHECK_STACK, NULL, 3, NULL) != pdPASS) {
        s_checking = false;
        s_next_us = esp_timer_get_time() + (int64_t)RETRY_S * 1000000;
        snprintf(s_error, sizeof(s_error), "not enough free memory to check (%u KB)", (unsigned)(heap / 1024));
        ESP_LOGW(TAG, "%s, largest block %u KB", s_error, (unsigned)(block / 1024));
        snprintf(err, errlen, "%s", s_error);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------ the install */

static bool device_idle(void)
{
    return strcmp(app_status(), "idle") == 0 && !kb_busy() && kb_queue_len() == 0 && !kb_pairing() && !kb_recording();
}

bool update_install(char *err, size_t errlen)
{
    if (s_installing) { snprintf(err, errlen, "update is already running"); return false; }
    if (net_ap_mode() || !net_connected()) { snprintf(err, errlen, "no Wi-Fi connection"); return false; }
    if (!device_idle()) { snprintf(err, errlen, "device is busy, try again when it is idle"); return false; }
    if (s_checked_us && !newer(s_latest)) { snprintf(err, errlen, "already up to date"); return false; }
    s_rtc.pending = 1;
    s_rtc.report = 0;
    /* without a check of its own the device looks up the latest version after the restart */
    strlcpy(s_rtc.target, s_checked_us ? s_latest : "", sizeof(s_rtc.target));
    s_rtc.magic = RTC_MAGIC;
    app_set_activity("Updating the firmware - the device restarts");
    app_set_status("updating");
    restart_later(500);
    return true;
}

/* called by the presence task */
void update_tick(void)
{
    if (s_installing || s_checking || g_cfg.update_mode == UPDATE_OFF || !net_connected()) return;
    char err[96];
    if (g_cfg.update_mode == UPDATE_AUTO && s_checked_us && newer(s_latest) && strcmp(s_latest, s_rtc.failed) != 0 &&
        device_idle() && !kb_connected() && console_state() != CONSOLE_ON) {
        ESP_LOGI(TAG, "installing %s automatically", s_latest);
        update_install(err, sizeof(err));
        return;
    }
    if (esp_timer_get_time() >= s_next_us && device_idle()) update_check(err, sizeof(err));
}

static bool download(const char *ver, char *err, size_t errlen)
{
    char url[160];
    snprintf(url, sizeof(url), UPDATE_REPO_URL "/releases/download/v%s/firmware.bin", ver);
    esp_http_client_config_t http = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,          /* GitHub redirects to a signed URL of 500 to 1000 characters */
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t cfg = {.http_config = &http};
    esp_https_ota_handle_t ota = NULL;
    esp_err_t e = esp_https_ota_begin(&cfg, &ota);
    if (e != ESP_OK) { snprintf(err, errlen, "download did not start (%s)", esp_err_to_name(e)); return false; }
    esp_app_desc_t d;
    e = esp_https_ota_get_img_desc(ota, &d);
    if (e != ESP_OK || strncmp(d.project_name, esp_app_get_description()->project_name, sizeof(d.project_name)) != 0) {
        esp_https_ota_abort(ota);
        snprintf(err, errlen, "the file is not a firmware for this device");
        return false;
    }
    int size = esp_https_ota_get_image_size(ota), shown = -10;
    while ((e = esp_https_ota_perform(ota)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        if (size > 0) s_progress = (int)((int64_t)esp_https_ota_get_image_len_read(ota) * 100 / size);
        if (s_progress >= shown + 10) {
            shown = s_progress / 10 * 10;
            app_set_activity("Updating to %s: %d %%", ver, shown);
        }
    }
    if (e != ESP_OK || !esp_https_ota_is_complete_data_received(ota)) {
        esp_https_ota_abort(ota);
        snprintf(err, errlen, "download interrupted (%s)", esp_err_to_name(e));
        return false;
    }
    e = esp_https_ota_finish(ota);       /* checks the image and selects it for the next boot */
    if (e != ESP_OK) { snprintf(err, errlen, "firmware not valid (%s)", esp_err_to_name(e)); return false; }
    return true;
}

static void install_task(void *arg)
{
    char err[sizeof(s_rtc.error)] = "", ver[VER_LEN];
    bool ok = false;
    strlcpy(ver, s_rtc.target, sizeof(ver));
    app_set_status("updating");
    app_set_activity("Updating the firmware: connecting");
    if (!net_wait_connected_ms(60000)) {
        snprintf(err, sizeof(err), "no Wi-Fi connection");
    } else if (ver[0] || fetch_latest(ver, err, sizeof(err))) {
        strlcpy(s_latest, ver, sizeof(s_latest));
        strlcpy(s_rtc.target, ver, sizeof(s_rtc.target));
        strlcpy(s_rtc.failed, ver, sizeof(s_rtc.failed));       /* also if this boot crashes */
        if (!newer(ver)) snprintf(err, sizeof(err), "already up to date");
        else ok = download(ver, err, sizeof(err));
    }
    strlcpy(s_rtc.error, err, sizeof(s_rtc.error));
    if (ok) {
        app_set_activity("Updated to %s - the device restarts", ver);
        s_progress = 100;
    } else {
        app_set_activity("Failed: update - %s", err);
    }
    vTaskDelay(pdMS_TO_TICKS(2500));        /* let the web UI show it */
    esp_restart();
}

bool update_running(void) { return s_installing; }

/* early in app_main: is this the boot that installs an update? */
bool update_boot_handler(void)
{
    if (s_rtc.magic != RTC_MAGIC) {
        memset(&s_rtc, 0, sizeof(s_rtc));
        s_rtc.magic = RTC_MAGIC;
        return false;
    }
    s_rtc.target[VER_LEN - 1] = s_rtc.failed[VER_LEN - 1] = s_rtc.error[sizeof(s_rtc.error) - 1] = 0;
    if (s_rtc.pending && esp_reset_reason() == ESP_RST_SW) {
        s_rtc.pending = 0;                  /* never run twice */
        s_rtc.report = 1;
        strlcpy(s_rtc.error, "interrupted", sizeof(s_rtc.error));
        s_installing = true;
        return true;
    }
    s_rtc.pending = 0;
    return false;
}

void update_start(void)
{
    if (s_installing) {
        if (xTaskCreate(install_task, "update", INSTALL_STACK, NULL, 5, NULL) != pdPASS) esp_restart();
        return;
    }
    if (!s_rtc.report) return;
    s_rtc.report = 0;
    if (strcmp(s_rtc.target, FW_VERSION) == 0) {
        s_rtc.failed[0] = 0;
        app_set_activity("Done: updated to %s", FW_VERSION);
        return;
    }
    char msg[96];
    snprintf(msg, sizeof(msg), "update: %s", s_rtc.error[0] ? s_rtc.error : "the new firmware did not start");
    app_set_activity("Failed: %s", msg);
    app_set_error(msg);
}

int update_json(char *buf, size_t len)
{
    char err[sizeof(s_error) + 16];
    json_escape(s_error, err, sizeof(err));
    long age = s_checked_us ? (long)((esp_timer_get_time() - s_checked_us) / 1000000) : -1;
    return snprintf(buf, len, "{\"latest\":\"%s\",\"available\":%s,\"checking\":%s,\"installing\":%s,\"progress\":%d,"
                    "\"checked_age_s\":%ld,\"error\":\"%s\"}",
                    s_latest, newer(s_latest) ? "true" : "false", s_checking ? "true" : "false",
                    s_installing ? "true" : "false", s_progress, age, err);
}
