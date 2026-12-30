/*
 * Bluetooth Classic HID keyboard, key sequences, macros and recording.
 *
 * The keyboard part is based on the ESP-IDF example bt_hid_mouse_device
 * (Unlicense OR CC0-1.0) via maxgerhardt/esp32-btc-hid-example.
 *
 * Idle: not discoverable, not connectable. On a command the ESP32 connects to the
 * paired console itself, sends the keys and disconnects after the idle time.
 */
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_hidd_api.h"
#include "driver/gpio.h"

#include "HIDTypes.h"
#include "app.h"

static const char *TAG = "kb";

#define LED_GPIO            GPIO_NUM_2
#define CONNECT_TIMEOUT_MS  8000
#define PAIRING_WINDOW_MS   120000
#define CMD_QUEUE_LEN       4
#define MACRO_NS            "macros"
#define MACRO_PREV_NS       "macro_prev"   /* last version of each macro before a save or delete */
#define MACRO_DEPTH_MAX     3
#define BIT_CONNECTED       BIT0
#define BIT_CONN_FAIL       BIT1

static struct {
    esp_hidd_app_param_t app_param;
    esp_hidd_qos_param_t qos;
    SemaphoreHandle_t    lock;
    uint8_t              protocol_mode;
    uint8_t              buffer[8];
    volatile bool        connected;
    volatile bool        busy;
    volatile bool        pairing;
    bool                 have_host;
    esp_bd_addr_t        host;
    EventGroupHandle_t   events;
    QueueHandle_t        queue;
    esp_timer_handle_t   idle_timer;
    esp_timer_handle_t   pairing_timer;
    uint32_t             sequences_done;
    volatile bool        recording;
    char                 rec[SEQ_MAX_LEN];
    int64_t              rec_ready_us;
} s;

/* Keyboard HID report descriptor (report ID 1, 8-byte boot-compatible report) */
static uint8_t hid_keyboard_descriptor[] = {
    USAGE_PAGE(1),      0x01,
    USAGE(1),           0x06,
    COLLECTION(1),      0x01,
    REPORT_ID(1),       0x01,
    USAGE_PAGE(1),      0x07,
    USAGE_MINIMUM(1),   0xE0,
    USAGE_MAXIMUM(1),   0xE7,
    LOGICAL_MINIMUM(1), 0x00,
    LOGICAL_MAXIMUM(1), 0x01,
    REPORT_COUNT(1),    0x08,
    REPORT_SIZE(1),     0x01,
    HIDINPUT(1),        0x02,
    REPORT_COUNT(1),    0x01,
    REPORT_SIZE(1),     0x08,
    HIDINPUT(1),        0x01,
    REPORT_COUNT(1),    0x06,
    REPORT_SIZE(1),     0x08,
    LOGICAL_MINIMUM(1), 0x00,
    LOGICAL_MAXIMUM(1), 0x65,
    USAGE_MINIMUM(1),   0x00,
    USAGE_MAXIMUM(1),   0x65,
    HIDINPUT(1),        0x00,
    REPORT_COUNT(1),    0x05,
    REPORT_SIZE(1),     0x01,
    USAGE_PAGE(1),      0x08,
    USAGE_MINIMUM(1),   0x01,
    USAGE_MAXIMUM(1),   0x05,
    LOGICAL_MINIMUM(1), 0x00,
    LOGICAL_MAXIMUM(1), 0x01,
    HIDOUTPUT(1),       0x02,
    REPORT_COUNT(1),    0x01,
    REPORT_SIZE(1),     0x03,
    HIDOUTPUT(1),       0x01,
    END_COLLECTION(0)
};

/* ------------------------------------------------------------------ helpers */

static void led(bool on) { gpio_set_level(LED_GPIO, on ? 1 : 0); }

static void host_save(const uint8_t *addr)
{
    memcpy(s.host, addr, ESP_BD_ADDR_LEN);
    s.have_host = true;
    nvs_handle_t h;
    if (nvs_open("ps5kb", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "host", addr, ESP_BD_ADDR_LEN);
        nvs_commit(h);
        nvs_close(h);
    }
    char str[18];
    bda_to_str(addr, str, sizeof(str));
    ESP_LOGI(TAG, "host saved: %s", str);
}

static void host_load(void)
{
    nvs_handle_t h;
    size_t len = ESP_BD_ADDR_LEN;
    if (nvs_open("ps5kb", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "host", s.host, &len) == ESP_OK && len == ESP_BD_ADDR_LEN) s.have_host = true;
        nvs_close(h);
    }
}

static void host_clear(void)
{
    s.have_host = false;
    memset(s.host, 0, sizeof(s.host));
    nvs_handle_t h;
    if (nvs_open("ps5kb", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "host");
        nvs_commit(h);
        nvs_close(h);
    }
}

static void apply_scan_mode(void)
{
    if (s.pairing && !s.connected) {
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
    } else {
        esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
    }
}

/* ------------------------------------------------------------------ macros */

char *macro_load(const char *name)
{
    nvs_handle_t h;
    if (!macro_name_valid(name) || nvs_open(MACRO_NS, NVS_READONLY, &h) != ESP_OK) return NULL;
    size_t len = 0;
    char *out = NULL;
    if (nvs_get_str(h, name, NULL, &len) == ESP_OK && len > 0 && len <= SEQ_MAX_LEN) {
        out = malloc(len);
        if (out && nvs_get_str(h, name, out, &len) != ESP_OK) {
            free(out);
            out = NULL;
        }
    }
    nvs_close(h);
    return out;
}

static void macro_keep_previous(const char *name)
{
    char *old = macro_load(name);
    if (!old) return;
    nvs_handle_t h;
    if (nvs_open(MACRO_PREV_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_str(h, name, old) == ESP_OK) nvs_commit(h);
        nvs_close(h);
    }
    free(old);
}

char *macro_load_previous(const char *name)
{
    nvs_handle_t h;
    if (!macro_name_valid(name) || nvs_open(MACRO_PREV_NS, NVS_READONLY, &h) != ESP_OK) return NULL;
    size_t len = 0;
    char *out = NULL;
    if (nvs_get_str(h, name, NULL, &len) == ESP_OK && len > 0 && len <= SEQ_MAX_LEN) {
        out = malloc(len);
        if (out && nvs_get_str(h, name, out, &len) != ESP_OK) { free(out); out = NULL; }
    }
    nvs_close(h);
    return out;
}

static int list_ns(const char *ns, char *buf, size_t len)
{
    size_t o = 0;
    int n = 0;
    buf[0] = 0;
    nvs_iterator_t it = NULL;
    if (nvs_entry_find(NVS_DEFAULT_PART_NAME, ns, NVS_TYPE_STR, &it) == ESP_OK) {
        do {
            nvs_entry_info_t info;
            nvs_entry_info(it, &info);
            int w = snprintf(buf + o, len - o, "%s%s", n ? "," : "", info.key);
            if (w < 0 || (size_t)w >= len - o) break;
            o += w;
            n++;
        } while (nvs_entry_next(&it) == ESP_OK);
    }
    nvs_release_iterator(it);
    return n;
}

int macro_list_previous(char *buf, size_t len) { return list_ns(MACRO_PREV_NS, buf, len); }

bool macro_save(const char *name, const char *seq)
{
    nvs_handle_t h;
    if (!macro_name_valid(name) || strlen(seq) >= SEQ_MAX_LEN) return false;
    char *cur = macro_load(name);
    bool same = cur && strcmp(cur, seq) == 0;
    free(cur);
    if (same) return true;
    macro_keep_previous(name);
    if (nvs_open(MACRO_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, name, seq) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (ok) app_notify();
    return ok;
}

bool macro_delete(const char *name)
{
    nvs_handle_t h;
    if (!macro_name_valid(name)) return false;
    macro_keep_previous(name);
    if (nvs_open(MACRO_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_erase_key(h, name) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (ok) app_notify();
    return ok;
}

int macro_list(char *buf, size_t len) { return list_ns(MACRO_NS, buf, len); }

int macro_count(void)
{
    char tmp[512];
    return macro_list(tmp, sizeof(tmp));
}

/* ------------------------------------------------------- key table / parser */

typedef struct {
    const char *name;
    uint8_t     code;
} key_t_;

static const key_t_ KEYS[] = {
    {"up", 0x52}, {"down", 0x51}, {"left", 0x50}, {"right", 0x4F},
    {"enter", 0x28}, {"ok", 0x28}, {"return", 0x28},
    {"esc", 0x29}, {"escape", 0x29}, {"back", 0x29},
    {"backspace", 0x2A}, {"tab", 0x2B}, {"space", 0x2C},
    {"pause", 0x48}, {"break", 0x48},
    {"home", 0x4A}, {"end", 0x4D}, {"pageup", 0x4B}, {"pagedown", 0x4E},
    {"insert", 0x49}, {"delete", 0x4C}, {"del", 0x4C},
    {"printscreen", 0x46}, {"scrolllock", 0x47}, {"capslock", 0x39},
    {"menu", 0x65}, {"application", 0x65},
    {"f1", 0x3A}, {"f2", 0x3B}, {"f3", 0x3C}, {"f4", 0x3D}, {"f5", 0x3E}, {"f6", 0x3F},
    {"f7", 0x40}, {"f8", 0x41}, {"f9", 0x42}, {"f10", 0x43}, {"f11", 0x44}, {"f12", 0x45},
};

static bool lookup_key(const char *name, uint8_t *code)
{
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++) {
        if (strcmp(name, KEYS[i].name) == 0) { *code = KEYS[i].code; return true; }
    }
    if (strlen(name) == 1) {
        char c = name[0];
        if (c >= 'a' && c <= 'z') { *code = 0x04 + (c - 'a'); return true; }
        if (c >= '1' && c <= '9') { *code = 0x1E + (c - '1'); return true; }
        if (c == '0') { *code = 0x27; return true; }
    }
    return false;
}

static bool lookup_modifier(const char *name, uint8_t *mod)
{
    if (!strcmp(name, "ctrl") || !strcmp(name, "control")) { *mod = 0x01; return true; }
    if (!strcmp(name, "shift"))                             { *mod = 0x02; return true; }
    if (!strcmp(name, "alt"))                               { *mod = 0x04; return true; }
    if (!strcmp(name, "gui") || !strcmp(name, "win") || !strcmp(name, "meta")) { *mod = 0x08; return true; }
    return false;
}

static bool parse_combo(const char *tok, uint8_t *mod, uint8_t *code)
{
    char buf[48];
    strlcpy(buf, tok, sizeof(buf));
    *mod = 0;
    *code = 0;
    char *save = NULL;
    for (char *part = strtok_r(buf, "+", &save); part; part = strtok_r(NULL, "+", &save)) {
        uint8_t m;
        if (lookup_modifier(part, &m)) *mod |= m;
        else if (*code == 0 && lookup_key(part, code)) { /* ok */ }
        else return false;
    }
    return *mod || *code;
}

static bool char_to_hid(char c, uint8_t *mod, uint8_t *code)
{
    *mod = 0;
    if (c >= 'a' && c <= 'z') { *code = 0x04 + (c - 'a'); return true; }
    if (c >= 'A' && c <= 'Z') { *mod = 0x02; *code = 0x04 + (c - 'A'); return true; }
    if (c >= '1' && c <= '9') { *code = 0x1E + (c - '1'); return true; }
    if (c == '0') { *code = 0x27; return true; }
    if (c == ' ') { *code = 0x2C; return true; }
    if (c == '-') { *code = 0x2D; return true; }
    if (c == '.') { *code = 0x37; return true; }
    return false;
}

static void str_lower_trim(char *t)
{
    char *start = t;
    while (*start && isspace((unsigned char)*start)) start++;
    memmove(t, start, strlen(start) + 1);
    size_t n = strlen(t);
    while (n && isspace((unsigned char)t[n - 1])) t[--n] = 0;
    for (char *p = t; *p; p++) *p = tolower((unsigned char)*p);
}

static bool hid_send(uint8_t mod, uint8_t code)
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
    memset(s.buffer, 0, sizeof(s.buffer));
    s.buffer[0] = mod;
    s.buffer[2] = code;
    uint8_t report_id = (s.protocol_mode == ESP_HIDD_REPORT_MODE) ? 1 : ESP_HIDD_BOOT_REPORT_ID_KEYBOARD;
    esp_err_t e = esp_bt_hid_device_send_report(ESP_HIDD_REPORT_TYPE_INTRDATA, report_id, 8, s.buffer);
    xSemaphoreGive(s.lock);
    if (e != ESP_OK) ESP_LOGW(TAG, "send report failed: %s", esp_err_to_name(e));
    return e == ESP_OK;
}

static bool tap(uint8_t mod, uint8_t code, const kb_cmd_t *cmd)
{
    if (!s.connected) return false;
    bool ok = hid_send(mod, code);
    vTaskDelay(pdMS_TO_TICKS(cmd->press_ms));
    ok = hid_send(0, 0) && ok;      /* always try to release the key */
    vTaskDelay(pdMS_TO_TICKS(cmd->gap_ms));
    return ok && s.connected;
}

/* strict unsigned number: digits only, optional suffix (e.g. "ms"), nothing else */
static bool parse_num(const char *p, const char *suffix, uint32_t *out)
{
    if (!isdigit((unsigned char)*p)) return false;
    char *end;
    unsigned long v = strtoul(p, &end, 10);
    if (suffix && strcmp(end, suffix) != 0) return false;
    if (!suffix && *end) return false;
    if (v > 0xFFFFFFFFul) return false;
    *out = (uint32_t)v;
    return true;
}

static uint32_t scaled(uint32_t ms)
{
    return (uint32_t)((uint64_t)ms * g_cfg.timing_scale / 100);
}

/*
 * Grammar, tokens separated by ',' ';' or newlines:
 *   up | down | enter | esc | pause | a | 5 | ctrl+alt+delete | gui
 *   right*3            press three times
 *   hold:pause:1500    hold a key for 1500 ms
 *   wait:500 | 500ms   pause (scaled by timing_scale)
 *   text:hello         type text (a-z A-Z 0-9 space - .)
 *   macro:login        run a stored macro
 *   waitjb:15000       wait until the jailbreak check port is open (max 15 s), else fail
 *   payload:<id>       start a payload through the Payload Manager on the console
 *   wake, skipjb,      leading options: turn the console on first / skip the macro
 *   ifjb:<macro>       or run another macro instead if already jailbroken
 *                      (handled by macro_begin())
 *   jailbroken:        the steps after it replace the macro's steps when the console
 *                      is already jailbroken; an empty list means "do nothing"
 * With execute=false the sequence is only validated.
 */
static bool run_seq(const char *seq, const kb_cmd_t *cmd, bool execute, char *err, size_t errlen, int depth)
{
    char *copy = strdup(seq);
    if (!copy) { snprintf(err, errlen, "out of memory"); return false; }
    bool ok = true;
    int steps = 0;
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",;\n\r", &save); tok; tok = strtok_r(NULL, ",;\n\r", &save)) {
        while (*tok && isspace((unsigned char)*tok)) tok++;
        if (strncasecmp(tok, "text:", 5) == 0) {
            steps++;
            char *t = tok + 5;
            size_t tl = strlen(t);
            while (tl && isspace((unsigned char)t[tl - 1])) t[--tl] = 0;
            if (!tl) { snprintf(err, errlen, "empty text"); ok = false; break; }
            for (char *c = t; *c; c++) {
                uint8_t m, k;
                if (!char_to_hid(*c, &m, &k)) { snprintf(err, errlen, "unsupported character in text: %c", *c); ok = false; break; }
                if (execute && !tap(m, k, cmd)) { snprintf(err, errlen, "sending failed (connection lost?)"); ok = false; break; }
            }
            if (!ok) break;
            continue;
        }

        str_lower_trim(tok);
        if (!tok[0]) continue;
        if (strcmp(tok, "wake") == 0 || strcmp(tok, "skipjb") == 0 || strncmp(tok, "ifjb:", 5) == 0) continue;   /* options, handled before the macro runs */
        if (strcmp(tok, "jailbroken:") == 0) {      /* steps after it run only on a jailbroken console */
            if (execute) break;
            continue;                                /* validate them too */
        }
        steps++;

        if (strncmp(tok, "macro:", 6) == 0) {
            if (depth >= MACRO_DEPTH_MAX) { snprintf(err, errlen, "macros nested too deep"); ok = false; break; }
            char *m = macro_load(tok + 6);
            if (!m) { snprintf(err, errlen, "unknown macro: %s", tok + 6); ok = false; break; }
            bool mok = run_seq(m, cmd, execute, err, errlen, depth + 1);
            free(m);
            if (!mok) { ok = false; break; }
            continue;
        }

        if (strncmp(tok, "waitjb:", 7) == 0) {
            uint32_t max_ms = 0;
            if (!parse_num(tok + 7, NULL, &max_ms) || max_ms == 0 || max_ms > 120000) {
                snprintf(err, errlen, "waitjb needs 1..120000 ms: %s", tok); ok = false; break;
            }
            if (execute) {
                if (!g_cfg.ps5_ip[0] || !g_cfg.jb_port) {
                    snprintf(err, errlen, "waitjb: set console IP and jailbreak check port"); ok = false; break;
                }
                ESP_LOGI(TAG, "waiting up to %u ms for the jailbreak (port %u)", (unsigned)max_ms, g_cfg.jb_port);
                app_set_activity("Waiting for the jailbreak (max %u s)", (unsigned)(max_ms / 1000));
                int64_t t0 = esp_timer_get_time(), end = t0 + (int64_t)max_ms * 1000;
                bool open = false;
                while (!open && esp_timer_get_time() < end) {
                    open = jailbreak_check() == 1;
                    if (!open) vTaskDelay(pdMS_TO_TICKS(500));
                }
                if (!open) { snprintf(err, errlen, "jailbreak not detected within %u s", (unsigned)(max_ms / 1000)); ok = false; break; }
                ESP_LOGI(TAG, "jailbreak detected after %.1f s", (esp_timer_get_time() - t0) / 1e6);
                app_set_activity("Jailbreak detected after %.1f s - continuing", (esp_timer_get_time() - t0) / 1e6);
            }
            continue;
        }

        if (strncmp(tok, "payload:", 8) == 0) {
            if (!payload_ref_valid(tok + 8)) { snprintf(err, errlen, "bad payload id: %.60s", tok + 8); ok = false; break; }
            if (execute && !payload_run(tok + 8, cmd->payload_wait_ms, err, errlen)) { ok = false; break; }
            continue;
        }

        uint32_t wait_ms = 0;
        size_t tl = strlen(tok);
        bool is_wait = false;
        if (strncmp(tok, "wait:", 5) == 0 || strncmp(tok, "delay:", 6) == 0) {
            const char *num = strchr(tok, ':') + 1;
            if (!parse_num(num, NULL, &wait_ms)) { snprintf(err, errlen, "bad wait (use wait:<ms>): %s", tok); ok = false; break; }
            is_wait = true;
        } else if (tl > 2 && strcmp(tok + tl - 2, "ms") == 0 && isdigit((unsigned char)tok[0])) {
            if (!parse_num(tok, "ms", &wait_ms)) { snprintf(err, errlen, "bad wait: %s", tok); ok = false; break; }
            is_wait = true;
        }
        if (is_wait) {
            if (wait_ms > 120000) { snprintf(err, errlen, "wait > 120000 ms: %s", tok); ok = false; break; }
            if (execute) vTaskDelay(pdMS_TO_TICKS(scaled(wait_ms)));
            continue;
        }

        uint8_t mod, code;
        if (strncmp(tok, "hold:", 5) == 0) {
            char name[48];
            char *last = strrchr(tok, ':');
            if (!last || last == tok + 4) { snprintf(err, errlen, "hold needs hold:<key>:<ms>"); ok = false; break; }
            size_t nl = (size_t)(last - (tok + 5));
            if (nl == 0 || nl >= sizeof(name)) { snprintf(err, errlen, "bad hold: %s", tok); ok = false; break; }
            memcpy(name, tok + 5, nl);
            name[nl] = 0;
            uint32_t hold_ms = 0;
            if (!parse_num(last + 1, NULL, &hold_ms) || !parse_combo(name, &mod, &code) || hold_ms == 0 || hold_ms > 10000) {
                snprintf(err, errlen, "bad hold: %s", tok); ok = false; break;
            }
            if (execute) {
                if (!s.connected) { snprintf(err, errlen, "connection lost"); ok = false; break; }
                bool sent = hid_send(mod, code);
                vTaskDelay(pdMS_TO_TICKS(hold_ms));
                sent = hid_send(0, 0) && sent;
                vTaskDelay(pdMS_TO_TICKS(cmd->gap_ms));
                if (!sent || !s.connected) { snprintf(err, errlen, "sending failed (connection lost?)"); ok = false; break; }
            }
            continue;
        }

        int repeat = 1;
        char *star = strchr(tok, '*');
        if (star) {
            *star = 0;
            uint32_t r = 0;
            if (!parse_num(star + 1, NULL, &r)) { snprintf(err, errlen, "repeat needs a number: %s", tok); ok = false; break; }
            repeat = (int)(r > 1000 ? 1000 : r);
            if (repeat < 1 || repeat > 50) { snprintf(err, errlen, "repeat 1..50: %s", tok); ok = false; break; }
        }
        if (!parse_combo(tok, &mod, &code)) { snprintf(err, errlen, "unknown key: %s", tok); ok = false; break; }
        if (execute) {
            for (int i = 0; i < repeat; i++) {
                if (!tap(mod, code, cmd)) { snprintf(err, errlen, "sending failed (connection lost?)"); ok = false; break; }
            }
            if (!ok) break;
        }
    }
    free(copy);
    if (ok && steps == 0) { snprintf(err, errlen, "empty sequence"); ok = false; }
    return ok;
}

bool kb_validate(const char *seq, char *err, size_t errlen)
{
    kb_cmd_t tmp = {.press_ms = 1, .gap_ms = 0};
    return run_seq(seq, &tmp, false, err, errlen, 0);
}

/* false if the steps only wait or start payloads: those need no Bluetooth connection */
static bool needs_keyboard(const char *seq, int depth)
{
    bool need = false;
    char *copy = strdup(seq), *save = NULL;
    if (!copy) return true;
    for (char *tok = strtok_r(copy, ",;\n\r", &save); tok && !need; tok = strtok_r(NULL, ",;\n\r", &save)) {
        str_lower_trim(tok);
        size_t n = strlen(tok);
        if (strcmp(tok, "jailbroken:") == 0) break;
        if (!n || !strcmp(tok, "wake") || !strcmp(tok, "skipjb") || !strncmp(tok, "ifjb:", 5) || !strncmp(tok, "payload:", 8) ||
            !strncmp(tok, "wait:", 5) || !strncmp(tok, "delay:", 6) || !strncmp(tok, "waitjb:", 7) ||
            (isdigit((unsigned char)tok[0]) && n > 2 && !strcmp(tok + n - 2, "ms"))) continue;
        need = true;
        if (strncmp(tok, "macro:", 6) == 0 && depth < MACRO_DEPTH_MAX) {
            char *m = macro_load(tok + 6);
            if (m) need = needs_keyboard(m, depth + 1);
            free(m);
        }
    }
    free(copy);
    return need;
}

static bool starts_payload(const char *seq, const char *ref, int depth)
{
    bool found = false;
    char *copy = strdup(seq), *save = NULL;
    for (char *tok = copy ? strtok_r(copy, ",;\n\r", &save) : NULL; tok && !found; tok = strtok_r(NULL, ",;\n\r", &save)) {
        str_lower_trim(tok);
        if (strcmp(tok, "jailbroken:") == 0) break;
        if (strncmp(tok, "payload:", 8) == 0) found = strcmp(tok + 8, ref) == 0;
        if (strncmp(tok, "macro:", 6) == 0 && depth < MACRO_DEPTH_MAX) {
            char *m = macro_load(tok + 6);
            if (m) found = starts_payload(m, ref, depth + 1);
            free(m);
        }
    }
    free(copy);
    return found;
}

bool seq_starts_payload(const char *seq, const char *ref) { return starts_payload(seq, ref, 0); }

/* ----------------------------------------------------------------- HID device */

static void pairing_stop(void)
{
    if (s.pairing) {
        s.pairing = false;
        esp_timer_stop(s.pairing_timer);
        ESP_LOGI(TAG, "pairing mode off");
        app_notify();
    }
    apply_scan_mode();
}

static void pairing_timer_cb(void *arg) { pairing_stop(); }

static void idle_timer_cb(void *arg)
{
    if (s.connected && !s.busy && !s.recording) {
        ESP_LOGI(TAG, "idle timeout, disconnecting");
        esp_bt_hid_device_disconnect();
    }
}

static void start_idle_timer(int32_t idle_ms)
{
    esp_timer_stop(s.idle_timer);
    if (idle_ms > 0) esp_timer_start_once(s.idle_timer, (uint64_t)idle_ms * 1000);
}

static void on_disconnected(void)
{
    s.connected = false;
    xEventGroupClearBits(s.events, BIT_CONNECTED);
    xEventGroupSetBits(s.events, BIT_CONN_FAIL);
    s.protocol_mode = ESP_HIDD_REPORT_MODE;
    led(false);
    apply_scan_mode();
    app_notify();
}

static void bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) ESP_LOGI(TAG, "auth ok: %s", param->auth_cmpl.device_name);
        else ESP_LOGE(TAG, "auth failed, status %d", param->auth_cmpl.stat);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {0};
        if (param->pin_req.min_16_digit) {
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 16, pin);
        } else {
            pin[0] = '1'; pin[1] = '2'; pin[2] = '3'; pin[3] = '4';
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
        }
        break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    default:
        break;
    }
}

static void bt_hidd_cb(esp_hidd_cb_event_t event, esp_hidd_cb_param_t *param)
{
    char addr[18];
    switch (event) {
    case ESP_HIDD_INIT_EVT:
        if (param->init.status == ESP_HIDD_SUCCESS) esp_bt_hid_device_register_app(&s.app_param, &s.qos, &s.qos);
        else ESP_LOGE(TAG, "hidd init failed");
        break;
    case ESP_HIDD_REGISTER_APP_EVT:
        if (param->register_app.status == ESP_HIDD_SUCCESS) {
            if (param->register_app.in_use && !s.have_host) host_save(param->register_app.bd_addr);
            apply_scan_mode();
            ESP_LOGI(TAG, "hid app registered, host %s", s.have_host ? "known" : "none (start pairing mode)");
            app_notify();
        } else {
            ESP_LOGE(TAG, "hid register app failed");
        }
        break;
    case ESP_HIDD_OPEN_EVT:
        if (param->open.status != ESP_HIDD_SUCCESS) {
            on_disconnected();
            break;
        }
        if (param->open.conn_status == ESP_HIDD_CONN_STATE_CONNECTED) {
            bda_to_str(param->open.bd_addr, addr, sizeof(addr));
            ESP_LOGI(TAG, "connected to %s", addr);
            if (s.pairing || !s.have_host || memcmp(s.host, param->open.bd_addr, ESP_BD_ADDR_LEN) != 0) {
                host_save(param->open.bd_addr);
            }
            s.connected = true;
            led(true);
            xEventGroupClearBits(s.events, BIT_CONN_FAIL);
            xEventGroupSetBits(s.events, BIT_CONNECTED);
            pairing_stop();
            if (!s.busy && !s.recording) start_idle_timer((int32_t)g_cfg.idle_ms);
            app_notify();
        }
        break;
    case ESP_HIDD_CLOSE_EVT:
        ESP_LOGI(TAG, "disconnected");
        on_disconnected();
        break;
    case ESP_HIDD_VC_UNPLUG_EVT:
        ESP_LOGI(TAG, "virtual cable unplugged by host, forgetting it");
        host_clear();
        on_disconnected();
        break;
    case ESP_HIDD_SET_PROTOCOL_EVT:
        xSemaphoreTake(s.lock, portMAX_DELAY);
        s.protocol_mode = param->set_protocol.protocol_mode;
        xSemaphoreGive(s.lock);
        break;
    case ESP_HIDD_GET_REPORT_EVT: {
        uint8_t id = param->get_report.report_id;
        if (param->get_report.report_type == ESP_HIDD_REPORT_TYPE_INPUT && (id == 0 || id == 1)) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            esp_bt_hid_device_send_report(param->get_report.report_type, id, 8, s.buffer);
            xSemaphoreGive(s.lock);
        } else {
            esp_bt_hid_device_report_error(ESP_HID_PAR_HANDSHAKE_RSP_ERR_INVALID_REP_ID);
        }
        break;
    }
    default:
        break;
    }
}

static bool ensure_connected(int attempts)
{
    if (s.connected) return true;
    if (!s.have_host) {
        app_set_error("keyboard not paired: start pairing mode and add it on the console");
        return false;
    }
    if (attempts < 1) attempts = g_cfg.connect_attempts;
    char addr[18];
    bda_to_str(s.host, addr, sizeof(addr));
    app_set_status("connecting");
    for (int attempt = 1; attempt <= attempts; attempt++) {
        ESP_LOGI(TAG, "connecting to %s (attempt %d/%d)", addr, attempt, attempts);
        app_set_activity("Connecting the keyboard (attempt %d/%d)", attempt, attempts);
        xEventGroupClearBits(s.events, BIT_CONNECTED | BIT_CONN_FAIL);
        if (esp_bt_hid_device_connect(s.host) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        EventBits_t bits = xEventGroupWaitBits(s.events, BIT_CONNECTED | BIT_CONN_FAIL, pdFALSE, pdFALSE,
                                               pdMS_TO_TICKS(CONNECT_TIMEOUT_MS));
        if (bits & BIT_CONNECTED) {
            /* let the host set the protocol and react to the new keyboard
               (e.g. leave the "Press the PS button" screen) */
            ESP_LOGI(TAG, "connected, waiting %u ms before the first key", g_cfg.conn_delay_ms);
            app_set_activity("Keyboard connected, waiting %.1f s", g_cfg.conn_delay_ms / 1000.0);
            vTaskDelay(pdMS_TO_TICKS(g_cfg.conn_delay_ms));
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    app_set_error("could not connect to the console (off, out of range or pairing removed)");
    app_set_activity("Failed: keyboard could not connect");
    return false;
}

static void worker_task(void *arg)
{
    static kb_cmd_t cmd;
    char err[96];
    for (;;) {
        if (xQueueReceive(s.queue, &cmd, portMAX_DELAY) != pdTRUE) continue;
        s.busy = true;
        app_notify();
        esp_timer_stop(s.idle_timer);
        char label[64];
        if (cmd.label[0]) strlcpy(label, cmd.label, sizeof(label));
        else if (strncmp(cmd.seq, "macro:", 6) == 0) strlcpy(label, cmd.seq + 6, sizeof(label));
        else if (strstr(cmd.seq, "text:") || strlen(cmd.seq) > 30) strlcpy(label, "key sequence", sizeof(label));
        else strlcpy(label, cmd.seq, sizeof(label));
        if ((!cmd.connect_only && !needs_keyboard(cmd.seq, 0)) || ensure_connected(cmd.attempts)) {
            err[0] = 0;
            if (cmd.connect_only) {
                app_set_error("");
            } else {
                app_set_status("running");
                ESP_LOGI(TAG, "run: %s", strstr(cmd.seq, "text:") ? "(sequence with text, not logged)" : cmd.seq);
                app_set_activity("Running: %s", label);
                int64_t t0 = esp_timer_get_time();
                if (run_seq(cmd.seq, &cmd, true, err, sizeof(err), 0)) {
                    app_set_error("");
                    s.sequences_done++;
                    double secs = (esp_timer_get_time() - t0) / 1e6;
                    ESP_LOGI(TAG, "done in %.1f s", secs);
                    app_set_activity("Done: %s (%.1f s)", label, secs);
                } else {
                    app_set_error(err);
                    app_set_activity("Failed: %s - %s", label, err);
                }
            }
        }
        s.busy = false;
        if (s.connected && !s.recording && uxQueueMessagesWaiting(s.queue) == 0) {
            int32_t idle = cmd.idle_ms < 0 ? (int32_t)g_cfg.idle_ms : cmd.idle_ms;
            start_idle_timer(idle);
        }
        app_set_status("idle");
        app_notify();
    }
}

void kb_cmd_defaults(kb_cmd_t *cmd)
{
    memset(cmd, 0, sizeof(*cmd));
    cmd->press_ms = g_cfg.press_ms;
    cmd->gap_ms = g_cfg.gap_ms;
    cmd->idle_ms = -1;
    cmd->attempts = 0;
    cmd->payload_wait_ms = PAYLOAD_WAIT_MACRO_MS;
}

bool kb_enqueue(const kb_cmd_t *cmd, char *err, size_t errlen)
{
    if (!cmd->connect_only && !kb_validate(cmd->seq, err, errlen)) return false;
    if (xQueueSend(s.queue, cmd, 0) != pdTRUE) {
        snprintf(err, errlen, "queue full");
        return false;
    }
    return true;
}

void kb_pair_start(void)
{
    if (s.connected) esp_bt_hid_device_disconnect();
    s.pairing = true;
    esp_timer_stop(s.pairing_timer);
    esp_timer_start_once(s.pairing_timer, (uint64_t)PAIRING_WINDOW_MS * 1000);
    apply_scan_mode();
    ESP_LOGI(TAG, "pairing mode on for %d s", PAIRING_WINDOW_MS / 1000);
    app_notify();
}

void kb_unpair(void)
{
    if (s.have_host) {
        if (s.connected) esp_bt_hid_device_virtual_cable_unplug();
        esp_bt_gap_remove_bond_device(s.host);
    }
    host_clear();
    app_notify();
}

void kb_forget_all(void)
{
    if (s.connected) esp_bt_hid_device_virtual_cable_unplug();
    int n = esp_bt_gap_get_bond_device_num();
    if (n > 0) {
        esp_bd_addr_t *list = calloc(n, sizeof(esp_bd_addr_t));
        if (list && esp_bt_gap_get_bond_device_list(&n, list) == ESP_OK) {
            for (int i = 0; i < n; i++) esp_bt_gap_remove_bond_device(list[i]);
        }
        free(list);
    }
    host_clear();
    ESP_LOGI(TAG, "all Bluetooth pairings removed");
    app_notify();
}

void factory_reset(bool keep_wifi)
{
    ESP_LOGW(TAG, "factory reset%s", keep_wifi ? " (keeping Wi-Fi)" : "");
    kb_forget_all();
    static const char *const ns[] = {"cfg", MACRO_NS, MACRO_PREV_NS, "ps5kb", "payloads"};
    for (size_t i = 0; i < sizeof(ns) / sizeof(ns[0]); i++) {
        nvs_handle_t h;
        if (nvs_open(ns[i], NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_all(h);
            nvs_commit(h);
            nvs_close(h);
        }
    }
    if (keep_wifi) settings_save_address();      /* belongs to the Wi-Fi settings */
    else esp_wifi_restore();
    restart_later(800);
}

void kb_disconnect(void)
{
    esp_timer_stop(s.idle_timer);
    if (s.connected) esp_bt_hid_device_disconnect();
}

bool kb_connected(void) { return s.connected; }
bool kb_busy(void) { return s.busy; }
bool kb_pairing(void) { return s.pairing; }
int kb_queue_len(void) { return s.queue ? (int)uxQueueMessagesWaiting(s.queue) : 0; }
uint32_t kb_sequences_done(void) { return s.sequences_done; }
const char *kb_protocol(void) { return s.protocol_mode == ESP_HIDD_BOOT_MODE ? "boot" : "report"; }

bool kb_paired(const uint8_t **host)
{
    if (host) *host = s.host;
    return s.have_host;
}

/* ---------------------------------------------------------------- recording */

void kb_record_start(void)
{
    s.rec[0] = 0;
    s.rec_ready_us = 0;
    s.recording = true;
    esp_timer_stop(s.idle_timer);
    ESP_LOGI(TAG, "recording started");
    app_notify();
}

const char *kb_record_stop(void)
{
    s.recording = false;
    if (s.connected && !s.busy) start_idle_timer((int32_t)g_cfg.idle_ms);
    ESP_LOGI(TAG, "recording stopped (%u characters)", (unsigned)strlen(s.rec));
    app_notify();
    return s.rec;
}

bool kb_recording(void) { return s.recording; }

void kb_record_key(const char *token)
{
    if (!s.recording) return;
    int64_t now = esp_timer_get_time();
    char part[96];
    if (s.rec[0] == 0) {
        snprintf(part, sizeof(part), "%s", token);
    } else {
        int64_t ms = (now - s.rec_ready_us) / 1000;
        if (ms < 0) ms = 0;
        ms = (ms + 50) / 100 * 100;
        if (ms > 600000) ms = 600000;          /* cap at 10 minutes */
        int o = 0;
        while (ms > 0 && o < (int)sizeof(part) - 24) {   /* one wait step is at most 120 s */
            int64_t w = ms > 120000 ? 120000 : ms;
            o += snprintf(part + o, sizeof(part) - o, ", wait:%" PRId64, w);
            ms -= w;
        }
        snprintf(part + o, sizeof(part) - o, ", %s", token);
    }
    if (strlen(s.rec) + strlen(part) < sizeof(s.rec) - 1) strlcat(s.rec, part, sizeof(s.rec));
    else ESP_LOGW(TAG, "recording full");
    /* A recorded hold already includes the time before release. Only record
       extra idle time, including when another key is queued during the hold. */
    uint32_t press_ms = g_cfg.press_ms;
    if (strncasecmp(token, "hold:", 5) == 0) {
        const char *last = strrchr(token, ':');
        uint32_t hold_ms;
        if (last > token + 4 && parse_num(last + 1, NULL, &hold_ms) && hold_ms > 0 && hold_ms <= 10000)
            press_ms = hold_ms;
    }
    int64_t start = now > s.rec_ready_us ? now : s.rec_ready_us;
    s.rec_ready_us = start + (int64_t)(press_ms + g_cfg.gap_ms) * 1000;
}

/* -------------------------------------------------------------------- init */

void kb_init(void)
{
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);
    led(false);

    s.lock = xSemaphoreCreateMutex();
    s.events = xEventGroupCreate();
    s.queue = xQueueCreate(CMD_QUEUE_LEN, sizeof(kb_cmd_t));
    const esp_timer_create_args_t idle_args = {.callback = idle_timer_cb, .name = "idle"};
    const esp_timer_create_args_t pair_args = {.callback = pairing_timer_cb, .name = "pairing"};
    ESP_ERROR_CHECK(esp_timer_create(&idle_args, &s.idle_timer));
    ESP_ERROR_CHECK(esp_timer_create(&pair_args, &s.pairing_timer));
    host_load();

    esp_err_t ret;
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    if ((ret = esp_bt_controller_init(&bt_cfg)) != ESP_OK ||
        (ret = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT)) != ESP_OK) {
        ESP_LOGE(TAG, "bt controller: %s", esp_err_to_name(ret));
        app_set_error("bluetooth controller init failed");
        return;
    }
    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    if ((ret = esp_bluedroid_init_with_cfg(&bd_cfg)) != ESP_OK || (ret = esp_bluedroid_enable()) != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid: %s", esp_err_to_name(ret));
        app_set_error("bluetooth stack init failed");
        return;
    }
    esp_bt_gap_register_callback(bt_gap_cb);
    esp_bt_gap_set_device_name(g_cfg.bt_name);
    esp_bt_cod_t cod = {0};
    cod.major = ESP_BT_COD_MAJOR_DEV_PERIPHERAL;
    cod.minor = ESP_BT_COD_MINOR_PERIPHERAL_KEYBOARD;
    esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_MAJOR_MINOR);
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(uint8_t));
    esp_bt_pin_code_t pin = {0};
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, pin);

    s.app_param.name = "Keyboard";
    s.app_param.description = "Keyboard";
    s.app_param.provider = "ESP32";
    s.app_param.subclass = ESP_HID_CLASS_KBD;
    s.app_param.desc_list = hid_keyboard_descriptor;
    s.app_param.desc_list_len = sizeof(hid_keyboard_descriptor);
    memset(&s.qos, 0, sizeof(s.qos));
    s.protocol_mode = ESP_HIDD_REPORT_MODE;
    esp_bt_hid_device_register_callback(bt_hidd_cb);
    esp_bt_hid_device_init();

    char addr[18];
    bda_to_str(esp_bt_dev_get_address(), addr, sizeof(addr));
    ESP_LOGI(TAG, "keyboard bluetooth address %s", addr);

    xTaskCreate(worker_task, "kb_worker", 7168, NULL, 5, NULL);
}

/* leading option steps: "wake", "skipjb", "ifjb:<macro>" (any order, before the first key) */
unsigned seq_options(const char *seq, char *ifjb, size_t ifjblen)
{
    unsigned o = 0;
    if (ifjb && ifjblen) ifjb[0] = 0;
    if (!seq) return 0;
    const char *p = seq;
    for (;;) {
        while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';')) p++;
        size_t n = strcspn(p, ",;\n\r");
        size_t m = n;
        while (m && isspace((unsigned char)p[m - 1])) m--;
        if (m == 4 && strncasecmp(p, "wake", 4) == 0) o |= OPT_WAKE;
        else if (m == 6 && strncasecmp(p, "skipjb", 6) == 0) o |= OPT_SKIPJB;
        else if (m > 5 && m - 5 <= MACRO_NAME_MAX && strncasecmp(p, "ifjb:", 5) == 0) {
            o |= OPT_IFJB;
            if (ifjb && ifjblen) {
                size_t l = m - 5 < ifjblen - 1 ? m - 5 : ifjblen - 1;
                for (size_t k = 0; k < l; k++) ifjb[k] = (char)tolower((unsigned char)p[5 + k]);
                ifjb[l] = 0;
            }
        }
        else break;
        p += n;
    }
    return o;
}

bool seq_jb_branch(const char *seq, char *out, size_t outlen)
{
    if (out && outlen) out[0] = 0;
    if (!seq) return false;
    const char *p = seq;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';' || *p == '\n' || *p == '\r')) p++;
        size_t n = strcspn(p, ",;\n\r");
        size_t m = n;
        while (m && isspace((unsigned char)p[m - 1])) m--;
        if (m == 11 && strncasecmp(p, "jailbroken:", 11) == 0) {
            const char *rest = p + n;
            while (*rest && (isspace((unsigned char)*rest) || *rest == ',' || *rest == ';')) rest++;
            if (out && outlen) strlcpy(out, rest, outlen);
            return true;
        }
        p += n;
    }
    return false;
}
