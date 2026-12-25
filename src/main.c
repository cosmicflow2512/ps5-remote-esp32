/*
 * PS5 Remote
 *
 * Wakes a PlayStation 5 from fully off over Bluetooth and drives its menus as a
 * Bluetooth Classic keyboard, from one original ESP32. Controlled over HTTP and
 * Home Assistant (MQTT discovery).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <stdarg.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "esp_ota_ops.h"
#include "esp_bt.h"
#include "nvs_flash.h"

#include "app.h"

static const char *TAG = "app";

static SemaphoreHandle_t s_lock;
static char s_status[24] = "starting";
static char s_error[96];
static char s_info[96];
static char s_activity[96];
static int64_t s_activity_us;
static RTC_NOINIT_ATTR char s_activity_rtc[96];   /* carried over the wake restarts */
static RTC_NOINIT_ATTR uint32_t s_activity_magic;
static char s_selected[MACRO_NAME_MAX + 1];
static esp_timer_handle_t s_notify_timer;

/* ------------------------------------------------------------------ helpers */

void json_escape(const char *src, char *dst, size_t n)
{
    size_t o = 0;
    for (const char *p = src; *p && o + 7 < n; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = c; }
        else if (c == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
        else if (c < 0x20) { o += snprintf(dst + o, n - o, "\\u%04x", c); }
        else dst[o++] = c;
    }
    dst[o] = 0;
}

void bda_to_str(const uint8_t *b, char *out, size_t n)
{
    snprintf(out, n, "%02X:%02X:%02X:%02X:%02X:%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS((uint32_t)(uintptr_t)arg));
    esp_restart();
}

void restart_later(uint32_t ms)
{
    xTaskCreate(restart_task, "restart", 2048, (void *)(uintptr_t)ms, 10, NULL);
}

/* ------------------------------------------------------------------ status */

/* coalesce bursts of state changes into one MQTT update */
static void notify_cb(void *arg) { ha_mqtt_publish_state(); }

void app_notify(void)
{
    if (!s_notify_timer) return;
    esp_timer_stop(s_notify_timer);
    esp_timer_start_once(s_notify_timer, 150 * 1000);
}

void app_set_status(const char *status)
{
    if (strcmp(status, s_status) != 0) ESP_LOGI(TAG, "status: %s", status);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_status, status, sizeof(s_status));
    xSemaphoreGive(s_lock);
    app_notify();
}

void app_set_error(const char *err)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_error, err, sizeof(s_error));
    xSemaphoreGive(s_lock);
    if (err[0]) ESP_LOGW(TAG, "%s", err);
    app_notify();
}

void app_set_info(const char *msg)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_info, msg, sizeof(s_info));
    xSemaphoreGive(s_lock);
    if (msg[0]) ESP_LOGI(TAG, "%s", msg);
    app_notify();
}

void app_set_activity(const char *fmt, ...)
{
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_activity, buf, sizeof(s_activity));
    s_activity_us = esp_timer_get_time();
    strlcpy(s_activity_rtc, buf, sizeof(s_activity_rtc));
    s_activity_magic = 0x41435431u;
    if (s_lock) xSemaphoreGive(s_lock);
    if (buf[0]) ESP_LOGI(TAG, "> %s", buf);
    app_notify();
}

const char *app_status(void) { return s_status; }
const char *app_last_error(void) { return s_error; }

void app_set_selected_macro(const char *name)
{
    strlcpy(s_selected, name, sizeof(s_selected));
    app_notify();
}

const char *app_selected_macro(void) { return s_selected; }

int app_status_json(char *buf, size_t len)
{
    char host[18] = "", err[200], wake[64], macros[400], sel[40], ssid_raw[33], ssid[72];
    const uint8_t *h = NULL;
    bool paired = kb_paired(&h);
    if (paired) bda_to_str(h, host, sizeof(host));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    json_escape(s_error, err, sizeof(err));
    char info[200], act[200];
    json_escape(s_info, info, sizeof(info));
    json_escape(s_activity, act, sizeof(act));
    uint32_t act_age = (uint32_t)((esp_timer_get_time() - s_activity_us) / 1000000);
    char status[24];
    strlcpy(status, s_status, sizeof(status));
    xSemaphoreGive(s_lock);
    json_escape(app_last_wake(), wake, sizeof(wake));
    json_escape(s_selected, sel, sizeof(sel));
    macro_list(macros, sizeof(macros));
    net_ssid(ssid_raw, sizeof(ssid_raw));
    json_escape(ssid_raw, ssid, sizeof(ssid));
    int on = ps5_online();
    return snprintf(buf, len,
        "{\"name\":\"" FW_NAME "\",\"version\":\"" FW_VERSION "\",\"status\":\"%s\",\"last_error\":\"%s\","
        "\"info\":\"%s\",\"activity\":\"%s\",\"activity_age_s\":%" PRIu32 ",\"last_wake\":\"%s\",\"ps5_online\":%s,\"console\":\"%s\",\"jailbroken\":%s,"
        "\"keyboard\":{\"paired\":%s,\"host\":\"%s\",\"connected\":%s,\"busy\":%s,\"pairing\":%s,"
        "\"recording\":%s,\"queue\":%d,\"protocol\":\"%s\",\"sequences\":%" PRIu32 "},"
        "\"macros\":\"%s\",\"selected_macro\":\"%s\","
        "\"wifi\":{\"ip\":\"%s\",\"ssid\":\"%s\",\"rssi\":%d,\"setup_mode\":%s},\"mqtt\":%s,"
        "\"uptime_s\":%" PRIu32 ",\"free_heap\":%" PRIu32 "}",
        status, err, info, act, act_age, wake, on < 0 ? "null" : (on ? "true" : "false"), console_state_str(console_state()),
        console_jailbroken() < 0 ? "null" : (console_jailbroken() ? "true" : "false"),
        paired ? "true" : "false", host, kb_connected() ? "true" : "false", kb_busy() ? "true" : "false",
        kb_pairing() ? "true" : "false", kb_recording() ? "true" : "false", kb_queue_len(), kb_protocol(),
        kb_sequences_done(), macros, sel, net_ip(), ssid, net_rssi(), net_ap_mode() ? "true" : "false",
        ha_mqtt_connected() ? "true" : "false",
        (uint32_t)(esp_timer_get_time() / 1000000), (uint32_t)esp_get_free_heap_size());
}

/* ------------------------------------------------------------ remote start */

static bool console_is_on(void)
{
    return net_console_query() == CONSOLE_ON;
}

bool wake_now(bool force, char *err, size_t errlen)
{
    if (!force && console_is_on()) {
        snprintf(err, errlen, "console is already on");
        return false;
    }
    return wake_request(WAKE_ONLY, NULL, err, errlen);
}

bool remote_start(const char *macro, bool force, char *err, size_t errlen)
{
    const char *m = (macro && macro[0]) ? macro : g_cfg.start_macro;
    if (!m[0]) { snprintf(err, errlen, "no start macro set (Settings)"); return false; }
    char *seq = macro_load(m);
    if (!seq) { snprintf(err, errlen, "unknown macro: %s", m); return false; }
    free(seq);
    if (!force && console_is_on()) {
        snprintf(err, errlen, "console is already on");
        return false;
    }
    return wake_request(WAKE_THEN_MACRO, m, err, errlen);
}

/* Console is on: decide what to run. Returns 0 (run = sequence to enqueue) or 2 (skip). */
static int jb_choice(const char *name, unsigned opt, const char *ifjb, char *run, size_t runlen)
{
    snprintf(run, runlen, "macro:%s", name);
    char *seq = macro_load(name);
    char *branch = malloc(SEQ_MAX_LEN);
    bool has_branch = seq && branch && seq_jb_branch(seq, branch, SEQ_MAX_LEN);
    free(seq);
    int result = 0;
    if (has_branch || (opt & (OPT_SKIPJB | OPT_IFJB))) {
        int jb = jailbreak_check();
        ESP_LOGI(TAG, "jailbreak check: %s", jb == 1 ? "jailbroken" : jb == 0 ? "not jailbroken" : "unknown");
        if (jb == 1) {
            if (has_branch) {
                if (branch[0]) {
                    strlcpy(run, branch, runlen);
                    app_set_info("console already jailbroken - running the jailbroken steps");
                } else {
                    app_set_info("console already jailbroken - nothing to do");
                    result = 2;
                }
            } else if ((opt & OPT_IFJB) && ifjb[0] && (seq = macro_load(ifjb)) != NULL) {
                free(seq);
                snprintf(run, runlen, "macro:%s", ifjb);
                char msg[64];
                snprintf(msg, sizeof(msg), "console already jailbroken - running %s", ifjb);
                app_set_info(msg);
            } else {
                app_set_info("console already jailbroken - macro skipped");
                result = 2;
            }
        }
    }
    free(branch);
    return result;
}

int macro_begin(const char *name, char *run, size_t runlen, char *err, size_t errlen)
{
    char *seq = macro_load(name);
    if (!seq) { snprintf(err, errlen, "unknown macro: %s", name); return -1; }
    char ifjb[MACRO_NAME_MAX + 1];
    unsigned opt = seq_options(seq, ifjb, sizeof(ifjb));
    free(seq);
    app_set_info("");
    snprintf(run, runlen, "macro:%s", name);
    int cst = net_console_query();
    bool on = cst == CONSOLE_ON;
    ESP_LOGI(TAG, "macro %s: console %s%s%s%s%s", name, console_state_str(cst),
             (opt & OPT_WAKE) ? ", turn on first" : "", (opt & OPT_SKIPJB) ? ", skip if jailbroken" : "",
             (opt & OPT_IFJB) ? ", if jailbroken run " : "", (opt & OPT_IFJB) ? ifjb : "");
    if (on) {
        int r = jb_choice(name, opt, ifjb, run, runlen);
        if (r == 2) app_set_activity("Done: %s - console already jailbroken, nothing to do", name);
        return r;
    }
    if (!(opt & OPT_WAKE)) return 0;
    app_set_activity("Turning the console on (%s) - the device restarts", name);
    return wake_request(WAKE_THEN_MACRO, name, err, errlen) ? 1 : -1;
}

/* Marks a macro that waits for the console as a quick start (payloads follow), kept over the
   restarts that turning the console on needs. */
#define QUICK_MAGIC 0x51534731u
static RTC_NOINIT_ATTR uint32_t s_quick;

static void count_payload(const char *ref, const char *name, void *arg) { (*(int *)arg)++; }

int quick_start(char *err, size_t errlen)
{
    const char *macro = g_cfg.quick_macro;
    int payloads = 0;
    payload_each(PAYLOAD_QUICK, count_payload, &payloads);
    if (!macro[0]) return quick_enqueue("", "", err, errlen) ? 0 : -1;
    char *run = malloc(SEQ_MAX_LEN), *seq = macro_load(macro);
    int r = -1;
    if (!run) {
        snprintf(err, errlen, "out of memory");
    } else if (!seq) {
        snprintf(err, errlen, "quick start: macro %s does not exist", macro);
    } else {
        /* A macro without steps of its own for a jailbroken console would jailbreak it again. */
        char ifjb[MACRO_NAME_MAX + 1];
        bool own = (seq_options(seq, ifjb, sizeof(ifjb)) & (OPT_SKIPJB | OPT_IFJB)) || seq_jb_branch(seq, run, SEQ_MAX_LEN);
        if (payloads && !own && payload_running_manager()) {
            app_set_info("Payload Manager already running - macro skipped");
            r = 2;
        } else {
            s_quick = QUICK_MAGIC;
            r = macro_begin(macro, run, SEQ_MAX_LEN, err, errlen);
        }
        if (r != 1) s_quick = 0;                /* no restart: queue it now */
        if (r == 2) run[0] = 0;                 /* already jailbroken, the macro has nothing to do */
        if (r == 2 && !payloads) r = 0;
        else if (r == 0 || r == 2) r = quick_enqueue(run, macro, err, errlen) ? 0 : -1;
    }
    free(seq);
    free(run);
    return r;
}

static char s_pending_macro[MACRO_NAME_MAX + 1];

/* A macro waiting for the console to boot survives a crash: after a watchdog or
   panic reset the routine is resumed (the console has already been woken). */
#define RESUME_MAGIC 0x52534D31u
typedef struct { uint32_t magic; uint32_t tries; char macro[MACRO_NAME_MAX + 1]; } resume_t;
static RTC_NOINIT_ATTR resume_t s_resume;

static void resume_set(const char *macro)
{
    if (s_resume.magic != RESUME_MAGIC || strcmp(s_resume.macro, macro) != 0) s_resume.tries = 0;
    strlcpy(s_resume.macro, macro, sizeof(s_resume.macro));
    s_resume.magic = RESUME_MAGIC;
}

static void resume_clear(void) { s_resume.magic = 0; }

static bool resume_check(char *macro, size_t len)
{
    esp_reset_reason_t r = esp_reset_reason();
    bool crash = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
    if (!crash || s_resume.magic != RESUME_MAGIC) { resume_clear(); return false; }
    s_resume.macro[sizeof(s_resume.macro) - 1] = 0;
    if (++s_resume.tries > 2) {
        ESP_LOGW(TAG, "macro %s crashed twice while waiting, giving up", s_resume.macro);
        resume_clear();
        return false;
    }
    strlcpy(macro, s_resume.macro, len);
    ESP_LOGW(TAG, "restarted while macro %s was waiting for the console - resuming", macro);
    return true;
}

/* after a wake: wait until the console has booted, then run the start macro */
static void routine_task(void *arg)
{
    char err[96];
    bool ready = false;
    resume_set(s_pending_macro);
    app_set_status("booting");
    ESP_LOGI(TAG, "macro %s: waiting for the console", s_pending_macro);
    if (g_cfg.ps5_ip[0]) {
        int64_t deadline = esp_timer_get_time() + (int64_t)g_cfg.boot_timeout_s * 1000000;
        net_wait_connected_ms((uint32_t)g_cfg.boot_timeout_s * 1000);   /* counts against the boot timeout */
        int last = 99;
        while (esp_timer_get_time() < deadline) {
            int st = net_console_query();
            if (st != last) {
                ESP_LOGI(TAG, "waiting: console %s", console_state_str(st));
                if (st != CONSOLE_ON) app_set_activity("%s: waiting for the console to start (%s)", s_pending_macro, console_state_str(st));
                last = st;
            }
            if (st == CONSOLE_ON) { ready = true; break; }
            vTaskDelay(pdMS_TO_TICKS(1500));
        }
        if (!ready) {
            resume_clear();
            s_quick = 0;
            app_set_activity("Failed: %s - console did not come online", s_pending_macro);
            app_set_error("console did not come online (timeout)");
            app_set_status("idle");
            vTaskDelete(NULL);
            return;
        }
        ESP_LOGI(TAG, "console online, waiting %u s", g_cfg.online_delay_s);
        app_set_activity("%s: console is on, waiting %u s", s_pending_macro, g_cfg.online_delay_s);
        vTaskDelay(pdMS_TO_TICKS((uint32_t)g_cfg.online_delay_s * 1000));
    } else {
        ESP_LOGI(TAG, "waiting %u s for the console to boot", g_cfg.boot_delay_s);
        vTaskDelay(pdMS_TO_TICKS((uint32_t)g_cfg.boot_delay_s * 1000));
    }
    char *seq = macro_load(s_pending_macro);
    char ifjb[MACRO_NAME_MAX + 1];
    unsigned opt = seq ? seq_options(seq, ifjb, sizeof(ifjb)) : 0;
    free(seq);
    ESP_LOGI(TAG, "console ready (macro %s)", s_pending_macro);
    static char run[SEQ_MAX_LEN];
    int payloads = 0;
    if (s_quick == QUICK_MAGIC && strcmp(s_pending_macro, g_cfg.quick_macro) == 0) payload_each(PAYLOAD_QUICK, count_payload, &payloads);
    resume_clear();
    s_quick = 0;
    int choice = jb_choice(s_pending_macro, opt, ifjb, run, sizeof(run));
    if (payloads) {
        if (choice == 2) run[0] = 0;
        if (!quick_enqueue(run, s_pending_macro, err, sizeof(err))) {
            app_set_error(err);
            app_set_status("idle");
        }
        vTaskDelete(NULL);
        return;
    }
    if (choice == 2) {
        app_set_activity("Done: %s - console already jailbroken, nothing to do", s_pending_macro);
        app_set_status("idle");
        vTaskDelete(NULL);
        return;
    }
    static kb_cmd_t cmd;
    kb_cmd_defaults(&cmd);
    strlcpy(cmd.seq, run, sizeof(cmd.seq));
    if (strncmp(run, "macro:", 6) != 0) snprintf(cmd.label, sizeof(cmd.label), "%.15s (jailbroken steps)", s_pending_macro);
    if (!kb_enqueue(&cmd, err, sizeof(err))) {
        app_set_error(err);
        app_set_status("idle");
    }
    vTaskDelete(NULL);
}

/* -------------------------------------------------------------------- main */

void app_main(void)
{
    log_init();
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    esp_ota_mark_app_valid_cancel_rollback();

    s_lock = xSemaphoreCreateMutex();
    const esp_timer_create_args_t nt = {.callback = notify_cb, .name = "notify"};
    esp_timer_create(&nt, &s_notify_timer);

    settings_load();
    ESP_LOGI(TAG, FW_NAME " " FW_VERSION);

    /* Classic Bluetooth only; must happen before the controller is used */
    esp_bt_controller_mem_release(ESP_BT_MODE_BLE);

    bool then_macro = false;
    wake_boot_handler(s_pending_macro, sizeof(s_pending_macro), &then_macro);
    if (!then_macro && resume_check(s_pending_macro, sizeof(s_pending_macro))) then_macro = true;
    if (then_macro && s_activity_magic == 0x41435431u) {
        s_activity_rtc[sizeof(s_activity_rtc) - 1] = 0;
        strlcpy(s_activity, s_activity_rtc, sizeof(s_activity));
    }

    payload_init();
    kb_init();
    net_init();
    app_set_status("idle");

    if (!then_macro) s_quick = 0;
    if (then_macro) xTaskCreate(routine_task, "routine", 8192, NULL, 4, NULL);
}
