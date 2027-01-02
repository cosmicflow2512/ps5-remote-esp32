/* Settings stored in NVS, editable from the web UI, HTTP API and Home Assistant. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stddef.h>

#include "esp_log.h"
#include "nvs.h"
#include "lwip/ip4_addr.h"

#include "app.h"

static const char *TAG = "settings";
#define NS "cfg"

settings_t g_cfg;

typedef enum { F_STR, F_U8, F_U16, F_U32 } ftype_t;
typedef enum { V_NONE, V_MAC, V_IP, V_MACRO, V_HOST, V_URI, V_ADDR } fval_t;

/* NVS keys are limited to 15 characters */
static const char *nvs_key(const char *k)
{
    return strcmp(k, "connect_attempts") == 0 ? "conn_attempts" : k;
}

typedef struct {
    const char *key;
    ftype_t     type;
    size_t      off;
    size_t      size;      /* string buffer size */
    uint32_t    min, max;
    fval_t      val;
    bool        secret;
} field_t;

#define S(k, v, sec)   {#k, F_STR, offsetof(settings_t, k), sizeof(((settings_t *)0)->k), 0, 0, v, sec}
#define N(k, t, lo, hi) {#k, t, offsetof(settings_t, k), 0, lo, hi, V_NONE, false}

static const field_t FIELDS[] = {
    S(controller_mac, V_MAC, false),
    S(console_mac, V_MAC, false),
    S(ps5_ip, V_IP, false),
    S(start_macro, V_MACRO, false),
    N(boot_delay_s, F_U16, 5, 600),
    N(online_delay_s, F_U16, 0, 300),
    N(jb_port, F_U16, 0, 65535),
    N(boot_timeout_s, F_U16, 30, 900),
    N(press_ms, F_U16, 20, 2000),
    N(gap_ms, F_U16, 0, 10000),
    N(conn_delay_ms, F_U16, 300, 30000),
    N(idle_ms, F_U32, 0, 3600000),
    N(timing_scale, F_U16, 25, 400),
    N(connect_attempts, F_U8, 1, 30),
    S(hostname, V_HOST, false),
    S(bt_name, V_NONE, false),
    S(sta_ip, V_ADDR, false),
    S(sta_mask, V_ADDR, false),
    S(sta_gw, V_ADDR, false),
    S(sta_dns, V_ADDR, false),
    S(mqtt_uri, V_URI, false),
    S(mqtt_user, V_NONE, false),
    S(mqtt_pass, V_NONE, true),
    S(mqtt_prefix, V_NONE, false),
    S(ui_pass, V_NONE, true),
    N(update_mode, F_U8, UPDATE_OFF, UPDATE_AUTO),
};
#define NFIELDS (sizeof(FIELDS) / sizeof(FIELDS[0]))

static void set_defaults(void)
{
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.boot_delay_s = 40;
    g_cfg.online_delay_s = 10;
    g_cfg.jb_port = 9021;
    g_cfg.boot_timeout_s = 180;
    g_cfg.press_ms = 80;
    g_cfg.gap_ms = 250;
    g_cfg.conn_delay_ms = 2000;
    g_cfg.idle_ms = 8000;
    g_cfg.timing_scale = 100;
    g_cfg.connect_attempts = 10;
    g_cfg.update_mode = UPDATE_NOTIFY;
    strlcpy(g_cfg.hostname, "ps5-remote", sizeof(g_cfg.hostname));
    strlcpy(g_cfg.bt_name, "PS5 Remote Keyboard", sizeof(g_cfg.bt_name));
    strlcpy(g_cfg.mqtt_prefix, "homeassistant", sizeof(g_cfg.mqtt_prefix));
}

bool parse_mac(const char *s, uint8_t out[6])
{
    unsigned v[6];
    char tail;
    if (!s || strlen(s) != 17) return false;
    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%c", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &tail) != 6) return false;
    for (int i = 0; i < 6; i++) out[i] = (uint8_t)v[i];
    return true;
}

bool macro_name_valid(const char *n)
{
    size_t l = strlen(n);
    if (l == 0 || l > MACRO_NAME_MAX) return false;
    for (const char *p = n; *p; p++) {
        if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '_' || *p == '-')) return false;
    }
    return true;
}

static const field_t *find(const char *key)
{
    for (size_t i = 0; i < NFIELDS; i++) {
        if (strcmp(FIELDS[i].key, key) == 0) return &FIELDS[i];
    }
    return NULL;
}

static bool validate(const field_t *f, const char *v, char *err, size_t errlen)
{
    if (v[0] == 0) {
        if (f->val == V_HOST) { snprintf(err, errlen, "%s must not be empty", f->key); return false; }
        return true;   /* empty = not set */
    }
    uint8_t mac[6];
    ip4_addr_t ip;
    switch (f->val) {
    case V_MAC:
        if (!parse_mac(v, mac)) { snprintf(err, errlen, "%s: expected AA:BB:CC:DD:EE:FF", f->key); return false; }
        break;
    case V_IP:
        if (!ip4addr_aton(v, &ip)) { snprintf(err, errlen, "%s: invalid IPv4 address", f->key); return false; }
        break;
    case V_MACRO:
        if (!macro_name_valid(v)) { snprintf(err, errlen, "%s: a-z 0-9 _ - , max 15 characters", f->key); return false; }
        break;
    case V_HOST:
        for (const char *p = v; *p; p++) {
            if (!(isalnum((unsigned char)*p) || *p == '-')) { snprintf(err, errlen, "hostname: a-z 0-9 -"); return false; }
        }
        break;
    case V_URI:
        if (strncmp(v, "mqtt://", 7) && strncmp(v, "mqtts://", 8) && strncmp(v, "ws://", 5) && strncmp(v, "wss://", 6)) {
            snprintf(err, errlen, "mqtt_uri: e.g. mqtt://192.168.1.10:1883");
            return false;
        }
        break;
    default:
        break;
    }
    return true;
}

bool settings_set(const char *key, const char *value, char *err, size_t errlen)
{
    const field_t *f = find(key);
    if (!f) { snprintf(err, errlen, "unknown setting: %s", key); return false; }
    /* one wrong value would make the device unreachable */
    if (f->val == V_ADDR) { snprintf(err, errlen, "%s: set the IP address with /api/wifi", key); return false; }
    uint8_t *base = (uint8_t *)&g_cfg + f->off;
    if (f->type == F_STR) {
        char v[128];
        strlcpy(v, value, sizeof(v));
        /* trim */
        char *s = v;
        while (*s && isspace((unsigned char)*s)) s++;
        size_t l = strlen(s);
        while (l && isspace((unsigned char)s[l - 1])) s[--l] = 0;
        if (f->val == V_MAC) for (char *p = s; *p; p++) *p = toupper((unsigned char)*p);
        if (f->val == V_MACRO || f->val == V_HOST) for (char *p = s; *p; p++) *p = tolower((unsigned char)*p);
        if (l >= f->size) { snprintf(err, errlen, "%s: too long (max %u)", key, (unsigned)(f->size - 1)); return false; }
        if (!validate(f, s, err, errlen)) return false;
        strlcpy((char *)base, s, f->size);
        return true;
    }
    char *end = NULL;
    long n = strtol(value, &end, 10);
    if (end != value && end[0] == '.' && end[1] == '0') end += 1 + strspn(end + 1, "0");     /* 20.0 is fine, 20.5 is not */
    while (end != value && isspace((unsigned char)*end)) end++;
    if (end == value || *end) { snprintf(err, errlen, "%s: whole number expected", key); return false; }
    if (n < (long)f->min || n > (long)f->max) {
        snprintf(err, errlen, "%s: %lu..%lu", key, (unsigned long)f->min, (unsigned long)f->max);
        return false;
    }
    switch (f->type) {
    case F_U8:  *(uint8_t *)base = (uint8_t)n; break;
    case F_U16: *(uint16_t *)base = (uint16_t)n; break;
    case F_U32: *(uint32_t *)base = (uint32_t)n; break;
    default: break;
    }
    return true;
}

/* a.b.c.d with decimal numbers only (ip4addr_aton also accepts "10.1" and octal) */
static bool parse_ip4(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned n = 0;
        int digits = 0;
        while (isdigit((unsigned char)*s) && digits < 3) { n = n * 10 + (unsigned)(*s++ - '0'); digits++; }
        if (!digits || n > 255 || *s != (i < 3 ? '.' : 0)) return false;
        if (i < 3) s++;
        v = (v << 8) | n;
    }
    *out = v;
    return true;
}

static void format_ip4(uint32_t v, char out[IP_STR_LEN])
{
    snprintf(out, IP_STR_LEN, "%u.%u.%u.%u", (unsigned)(v >> 24), (unsigned)((v >> 16) & 255),
             (unsigned)((v >> 8) & 255), (unsigned)(v & 255));
}

/* an address a device can have: not 0.x, 127.x, multicast or reserved */
static bool unicast(uint32_t v)
{
    uint32_t a = v >> 24;
    return a != 0 && a != 127 && a < 224;
}

bool settings_set_address(const char *ip, const char *mask, const char *gw, const char *dns, char *err, size_t errlen)
{
    uint32_t i, m = 0xFFFFFF00, g = 0, d = 0;
    if (!ip[0]) {
        g_cfg.sta_ip[0] = g_cfg.sta_mask[0] = g_cfg.sta_gw[0] = g_cfg.sta_dns[0] = 0;
        return true;
    }
    if (!parse_ip4(ip, &i) || !unicast(i)) { snprintf(err, errlen, "IP address: expected e.g. 192.168.1.50"); return false; }
    /* ones, then zeros; at least two usable addresses */
    if (mask[0] && (!parse_ip4(mask, &m) || (~m & (~m + 1)) || m < 0xFF000000 || m > 0xFFFFFFFC)) {
        snprintf(err, errlen, "subnet mask: expected e.g. 255.255.255.0");
        return false;
    }
    if ((i & ~m) == 0 || (i & ~m) == ~m) {
        snprintf(err, errlen, "IP address: this is the network's own or its broadcast address");
        return false;
    }
    if (gw[0]) {
        if (!parse_ip4(gw, &g) || !unicast(g)) { snprintf(err, errlen, "gateway: expected e.g. 192.168.1.1"); return false; }
        if (g == i) { snprintf(err, errlen, "gateway: must not be the device's own address"); return false; }
        if ((g & m) != (i & m) || (g & ~m) == 0 || (g & ~m) == ~m) {
            snprintf(err, errlen, "gateway: not in the same network as the IP address");
            return false;
        }
    }
    if (dns[0] && (!parse_ip4(dns, &d) || !unicast(d))) { snprintf(err, errlen, "DNS server: expected e.g. 192.168.1.1"); return false; }
    format_ip4(i, g_cfg.sta_ip);
    format_ip4(m, g_cfg.sta_mask);
    if (g) format_ip4(g, g_cfg.sta_gw); else g_cfg.sta_gw[0] = 0;
    if (d) format_ip4(d, g_cfg.sta_dns); else g_cfg.sta_dns[0] = 0;
    return true;
}

bool settings_save_address(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, "sta_ip", g_cfg.sta_ip) == ESP_OK && nvs_set_str(h, "sta_mask", g_cfg.sta_mask) == ESP_OK &&
              nvs_set_str(h, "sta_gw", g_cfg.sta_gw) == ESP_OK && nvs_set_str(h, "sta_dns", g_cfg.sta_dns) == ESP_OK &&
              nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (!ok) ESP_LOGE(TAG, "could not save the IP address");
    return ok;
}

bool settings_get_str(const char *key, char *out, size_t len)
{
    const field_t *f = find(key);
    if (!f) return false;
    const uint8_t *base = (const uint8_t *)&g_cfg + f->off;
    switch (f->type) {
    case F_STR: strlcpy(out, (const char *)base, len); break;
    case F_U8:  snprintf(out, len, "%u", *(const uint8_t *)base); break;
    case F_U16: snprintf(out, len, "%u", *(const uint16_t *)base); break;
    case F_U32: snprintf(out, len, "%lu", (unsigned long)*(const uint32_t *)base); break;
    }
    return true;
}

void settings_load(void)
{
    set_defaults();
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "no stored settings, using defaults");
        return;
    }
    for (size_t i = 0; i < NFIELDS; i++) {
        const field_t *f = &FIELDS[i];
        uint8_t *base = (uint8_t *)&g_cfg + f->off;
        switch (f->type) {
        case F_STR: {
            size_t len = f->size;
            char tmp[128];
            if (len > sizeof(tmp)) len = sizeof(tmp);
            if (nvs_get_str(h, nvs_key(f->key), tmp, &len) == ESP_OK) strlcpy((char *)base, tmp, f->size);
            break;
        }
        case F_U8:  nvs_get_u8(h, nvs_key(f->key), (uint8_t *)base); break;
        case F_U16: nvs_get_u16(h, nvs_key(f->key), (uint16_t *)base); break;
        case F_U32: nvs_get_u32(h, nvs_key(f->key), (uint32_t *)base); break;
        }
    }
    nvs_close(h);
}

bool settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = true;
    for (size_t i = 0; i < NFIELDS; i++) {
        const field_t *f = &FIELDS[i];
        const uint8_t *base = (const uint8_t *)&g_cfg + f->off;
        esp_err_t e = ESP_OK;
        switch (f->type) {
        case F_STR: e = nvs_set_str(h, nvs_key(f->key), (const char *)base); break;
        case F_U8:  e = nvs_set_u8(h, nvs_key(f->key), *(const uint8_t *)base); break;
        case F_U16: e = nvs_set_u16(h, nvs_key(f->key), *(const uint16_t *)base); break;
        case F_U32: e = nvs_set_u32(h, nvs_key(f->key), *(const uint32_t *)base); break;
        }
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "save %s failed: %s", f->key, esp_err_to_name(e));
            ok = false;
        }
    }
    if (nvs_commit(h) != ESP_OK) ok = false;
    nvs_close(h);
    return ok;
}

int settings_json(char *buf, size_t len)
{
    size_t o = 0;
    o += snprintf(buf + o, len - o, "{");
    for (size_t i = 0; i < NFIELDS && o < len; i++) {
        const field_t *f = &FIELDS[i];
        const uint8_t *base = (const uint8_t *)&g_cfg + f->off;
        const char *sep = i ? "," : "";
        if (f->secret) {
            o += snprintf(buf + o, len - o, "%s\"has_%s\":%s", sep, f->key, ((const char *)base)[0] ? "true" : "false");
            continue;
        }
        switch (f->type) {
        case F_STR: {
            char esc[200];
            json_escape((const char *)base, esc, sizeof(esc));
            o += snprintf(buf + o, len - o, "%s\"%s\":\"%s\"", sep, f->key, esc);
            break;
        }
        case F_U8:  o += snprintf(buf + o, len - o, "%s\"%s\":%u", sep, f->key, *(const uint8_t *)base); break;
        case F_U16: o += snprintf(buf + o, len - o, "%s\"%s\":%u", sep, f->key, *(const uint16_t *)base); break;
        case F_U32: o += snprintf(buf + o, len - o, "%s\"%s\":%lu", sep, f->key, (unsigned long)*(const uint32_t *)base); break;
        }
    }
    if (o < len) o += snprintf(buf + o, len - o, "}");
    return (int)o;
}
