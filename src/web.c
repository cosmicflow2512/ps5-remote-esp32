/* HTTP API and web UI. */
#include <string.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "nvs.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "app.h"

static const char *TAG = "web";
static httpd_handle_t s_srv;

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

/* ------------------------------------------------------------------ helpers */

static void url_decode(char *str)
{
    char *o = str;
    for (char *p = str; *p; p++) {
        if (*p == '+') {
            *o++ = ' ';
        } else if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = {p[1], p[2], 0};
            *o++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

static bool query_param(httpd_req_t *req, const char *key, char *out, size_t outlen)
{
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0) return false;
    char *q = malloc(qlen + 1);
    if (!q) return false;
    bool found = false;
    if (httpd_req_get_url_query_str(req, q, qlen + 1) == ESP_OK && httpd_query_key_value(q, key, out, outlen) == ESP_OK) {
        url_decode(out);
        found = true;
    }
    free(q);
    return found;
}

/* Macro name from the query, lower case. False if it is given but too long or invalid:
   a bad name must never be mistaken for "no name given". out is empty if not given. */
static bool query_macro_name(httpd_req_t *req, const char *key, char out[MACRO_NAME_MAX + 1])
{
    char v[CONFIG_HTTPD_MAX_URI_LEN + 1];
    out[0] = 0;
    if (!query_param(req, key, v, sizeof(v)) || !v[0]) return true;
    for (char *p = v; *p; p++) *p = tolower((unsigned char)*p);
    if (!macro_name_valid(v)) return false;
    strlcpy(out, v, MACRO_NAME_MAX + 1);
    return true;
}

static int32_t query_int(httpd_req_t *req, const char *key, int32_t def, int32_t min, int32_t max)
{
    char v[16];
    if (!query_param(req, key, v, sizeof(v))) return def;
    long n = strtol(v, NULL, 10);
    if (n < min) n = min;
    if (n > max) n = max;
    return (int32_t)n;
}

/* reads the request body into a malloc'ed, NUL-terminated buffer (max bytes) */
static char *read_body(httpd_req_t *req, size_t max)
{
    if (req->content_len <= 0 || (size_t)req->content_len >= max) return NULL;
    char *buf = calloc(1, req->content_len + 1);
    if (!buf) return NULL;
    int got = 0, timeouts = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 3) continue;   /* give up after ~3 receive timeouts */
        if (r <= 0) { free(buf); return NULL; }
        got += r;
    }
    return buf;
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t send_ok(httpd_req_t *req) { return send_json(req, "200 OK", "{\"ok\":true}"); }

#define BAD_MACRO_NAME "macro name: a-z 0-9 _ - , max 15 characters"

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *err)
{
    char esc[200], json[256];
    json_escape(err, esc, sizeof(esc));
    snprintf(json, sizeof(json), "{\"ok\":false,\"error\":\"%s\"}", esc);
    return send_json(req, status, json);
}

static bool path_tail(httpd_req_t *req, const char *prefix, char *out, size_t n)
{
    strlcpy(out, req->uri + strlen(prefix), n);
    char *q = strchr(out, '?');
    if (q) *q = 0;
    url_decode(out);
    for (char *p = out; *p; p++) *p = tolower((unsigned char)*p);
    return out[0] != 0;
}

static void cmd_from_query(httpd_req_t *req, kb_cmd_t *cmd)
{
    kb_cmd_defaults(cmd);
    cmd->press_ms = query_int(req, "press", g_cfg.press_ms, 20, 2000);
    cmd->gap_ms = query_int(req, "gap", g_cfg.gap_ms, 0, 10000);
    cmd->idle_ms = query_int(req, "idle", -1, -1, 3600000);
    cmd->attempts = (uint8_t)query_int(req, "attempts", 0, 0, 30);
}

static esp_err_t enqueue_seq_label(httpd_req_t *req, const char *seq, const char *label)
{
    static kb_cmd_t cmd;
    char err[96];
    cmd_from_query(req, &cmd);
    strlcpy(cmd.seq, seq, sizeof(cmd.seq));
    strlcpy(cmd.label, label ? label : "", sizeof(cmd.label));
    if (!kb_enqueue(&cmd, err, sizeof(err))) return send_error(req, "400 Bad Request", err);
    return send_json(req, "200 OK", "{\"ok\":true,\"queued\":true}");
}

static esp_err_t enqueue_seq(httpd_req_t *req, const char *seq) { return enqueue_seq_label(req, seq, NULL); }

/* ----------------------------------------------------------------- handlers */

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start);
}

static esp_err_t h_status(httpd_req_t *req)
{
    char *buf = app_status_json();
    if (!buf) return httpd_resp_send_500(req);
    esp_err_t r = send_json(req, "200 OK", buf);
    free(buf);
    return r;
}

static esp_err_t h_settings_get(httpd_req_t *req)
{
    char *buf = malloc(1536);
    if (!buf) return httpd_resp_send_500(req);
    settings_json(buf, 1536);
    esp_err_t r = send_json(req, "200 OK", buf);
    free(buf);
    return r;
}

/* body: key=value&key=value (form encoded). Unknown keys are rejected. */
static esp_err_t h_settings_post(httpd_req_t *req)
{
    char *body = read_body(req, 2048);
    if (!body) return send_error(req, "400 Bad Request", "send settings as form data");
    char err[96] = "";
    bool ok = true;
    settings_t before = g_cfg;
    char *save = NULL;
    for (char *pair = strtok_r(body, "&", &save); pair && ok; pair = strtok_r(NULL, "&", &save)) {
        char *eq = strchr(pair, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = pair, *val = eq + 1;
        url_decode(key);
        url_decode(val);
        if ((strcmp(key, "mqtt_pass") == 0 || strcmp(key, "ui_pass") == 0) && strcmp(val, "********") == 0) continue;  /* unchanged */
        ok = settings_set(key, val, err, sizeof(err));
    }
    free(body);
    if (!ok) {
        g_cfg = before;    /* drop partial changes */
        return send_error(req, "400 Bad Request", err);
    }
    if (!settings_save()) {
        g_cfg = before;
        return send_error(req, "500 Internal Server Error", "could not save settings");
    }
    if (strcmp(before.mqtt_uri, g_cfg.mqtt_uri) || strcmp(before.mqtt_user, g_cfg.mqtt_user) ||
        strcmp(before.mqtt_pass, g_cfg.mqtt_pass) || strcmp(before.mqtt_prefix, g_cfg.mqtt_prefix)) {
        ha_mqtt_restart();
    }
    app_notify();
    return send_ok(req);
}

static esp_err_t h_wake(httpd_req_t *req)
{
    char err[96];
    bool force = query_int(req, "force", 0, 0, 1);
    if (!wake_now(force, err, sizeof(err))) return send_error(req, "409 Conflict", err);
    return send_json(req, "200 OK", "{\"ok\":true,\"waking\":true}");
}

static esp_err_t h_start(httpd_req_t *req)
{
    char err[96], macro[MACRO_NAME_MAX + 1];
    if (!query_macro_name(req, "macro", macro)) return send_error(req, "400 Bad Request", BAD_MACRO_NAME);
    bool force = query_int(req, "force", 0, 0, 1);
    if (!remote_start(macro, force, err, sizeof(err))) return send_error(req, "409 Conflict", err);
    return send_json(req, "200 OK", "{\"ok\":true,\"waking\":true}");
}

static esp_err_t h_key(httpd_req_t *req)
{
    char key[48], seq[96];
    const char *prefix = strncmp(req->uri, "/api/key/", 9) == 0 ? "/api/key/" : "/key/";
    if (!path_tail(req, prefix, key, sizeof(key))) return send_error(req, "400 Bad Request", "key missing");
    int32_t hold = query_int(req, "hold", 0, 0, 10000);
    int32_t times = query_int(req, "times", 1, 1, 50);
    if (hold > 0) snprintf(seq, sizeof(seq), "hold:%s:%ld", key, (long)hold);
    else if (times > 1) snprintf(seq, sizeof(seq), "%s*%ld", key, (long)times);
    else strlcpy(seq, key, sizeof(seq));
    static kb_cmd_t cmd;
    char err[96];
    cmd_from_query(req, &cmd);
    strlcpy(cmd.seq, seq, sizeof(cmd.seq));
    if (!kb_enqueue(&cmd, err, sizeof(err))) return send_error(req, "400 Bad Request", err);
    if (kb_recording()) kb_record_key(seq);
    return send_json(req, "200 OK", "{\"ok\":true,\"queued\":true}");
}

static esp_err_t h_sequence(httpd_req_t *req)
{
    char *seq = calloc(1, SEQ_MAX_LEN);
    if (!seq) return httpd_resp_send_500(req);
    if (!query_param(req, "s", seq, SEQ_MAX_LEN)) {
        free(seq);
        seq = read_body(req, SEQ_MAX_LEN);
        if (!seq) return send_error(req, "400 Bad Request", "send the sequence as body or ?s=");
    }
    esp_err_t r = enqueue_seq(req, seq);
    free(seq);
    return r;
}

static esp_err_t h_macros_list(httpd_req_t *req)
{
    bool prev = query_int(req, "previous", 0, 0, 1);
    char *names = prev ? macro_list_previous() : macro_list();
    char *esc = malloc(SEQ_MAX_LEN * 2);
    if (!names || !esc) { free(names); free(esc); return httpd_resp_send_500(req); }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, "{");
    bool first = true;
    char *save = NULL;
    for (char *n = strtok_r(names, ",", &save); n; n = strtok_r(NULL, ",", &save)) {
        char *m = prev ? macro_load_previous(n) : macro_load(n);
        if (!m) { free(names); free(esc); return ESP_FAIL; }    /* cut the answer off rather than leave one out */
        json_escape(m, esc, SEQ_MAX_LEN * 2);
        if (!first) httpd_resp_sendstr_chunk(req, ",");
        httpd_resp_sendstr_chunk(req, "\"");
        httpd_resp_sendstr_chunk(req, n);
        httpd_resp_sendstr_chunk(req, "\":\"");
        httpd_resp_sendstr_chunk(req, esc);
        httpd_resp_sendstr_chunk(req, "\"");
        first = false;
        free(m);
    }
    free(names);
    free(esc);
    httpd_resp_sendstr_chunk(req, "}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

/* POST /api/macros/<name>          run
   POST /api/macros/<name>?save=1   store body (sequence); &rename_from=<old> also changes what uses old, and deletes it
   POST /api/macros/<name>?delete=1 delete  (also DELETE)
   GET  /api/macros/<name>          return sequence */
static esp_err_t h_macro(httpd_req_t *req)
{
    char name[48];
    const char *prefix = strncmp(req->uri, "/api/macros/", 12) == 0 ? "/api/macros/" : "/macro/";
    if (!path_tail(req, prefix, name, sizeof(name)) || !macro_name_valid(name)) {
        return send_error(req, "400 Bad Request", BAD_MACRO_NAME);
    }
    if (req->method == HTTP_DELETE || (req->method == HTTP_POST && query_int(req, "delete", 0, 0, 1))) {
        char *m = macro_load(name);
        if (!m) return send_error(req, "404 Not Found", "unknown macro");
        free(m);
        return macro_delete(name) ? send_ok(req) : send_error(req, "500 Internal Server Error", "could not delete macro");
    }
    if (query_int(req, "save", 0, 0, 1) || req->method == HTTP_PUT) {
        char from[MACRO_NAME_MAX + 1], err[160];
        if (!query_macro_name(req, "rename_from", from)) return send_error(req, "400 Bad Request", BAD_MACRO_NAME);
        char *body = read_body(req, SEQ_MAX_LEN);
        if (!body) return send_error(req, "400 Bad Request", "send the sequence as body");
        if (from[0] && strcmp(from, name) != 0) {
            char *old = macro_load(from);
            bool known = old != NULL, done = known && macro_rename(from, name, body, err, sizeof(err));
            free(old);
            free(body);
            if (!known) return send_error(req, "404 Not Found", "unknown macro");
            return done ? send_ok(req) : send_error(req, "409 Conflict", err);
        }
        if (!macro_check(name, body, err, sizeof(err))) { free(body); return send_error(req, "400 Bad Request", err); }
        bool ok = macro_save(name, body);
        free(body);
        return ok ? send_ok(req) : send_error(req, "500 Internal Server Error", "could not save macro");
    }
    if (req->method == HTTP_GET && strcmp(prefix, "/api/macros/") == 0 && query_int(req, "export", 0, 0, 1)) {
        char *m = macro_load(name);
        if (!m) return send_error(req, "404 Not Found", "unknown macro");
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "format", "ps5-remote-macro");
        cJSON_AddStringToObject(o, "firmware", FW_VERSION);
        cJSON_AddStringToObject(o, "name", name);
        cJSON_AddStringToObject(o, "sequence", m);
        free(m);
        char *out = cJSON_Print(o);
        cJSON_Delete(o);
        if (!out) return httpd_resp_send_500(req);
        char cd[80];
        snprintf(cd, sizeof(cd), "attachment; filename=\"ps5-remote-macro-%.15s.json\"", name);
        httpd_resp_set_hdr(req, "Content-Disposition", cd);
        esp_err_t r = send_json(req, "200 OK", out);
        cJSON_free(out);
        return r;
    }
    if (req->method == HTTP_GET && strcmp(prefix, "/api/macros/") == 0) {
        bool prev = query_int(req, "previous", 0, 0, 1);
        char *m = prev ? macro_load_previous(name) : macro_load(name);
        if (!m) return send_error(req, "404 Not Found", "unknown macro");
        char *esc = malloc(SEQ_MAX_LEN * 2), *json = malloc(SEQ_MAX_LEN * 2 + 64);
        if (!esc || !json) { free(m); free(esc); free(json); return httpd_resp_send_500(req); }
        json_escape(m, esc, SEQ_MAX_LEN * 2);
        snprintf(json, SEQ_MAX_LEN * 2 + 64, "{\"name\":\"%s\",\"sequence\":\"%s\"}", name, esc);
        esp_err_t r = send_json(req, "200 OK", json);
        free(m); free(esc); free(json);
        return r;
    }
    char err[96];
    static char run[SEQ_MAX_LEN];
    int b = macro_begin(name, run, sizeof(run), err, sizeof(err));
    if (b < 0) return send_error(req, "409 Conflict", err);
    if (b == 1) return send_json(req, "200 OK", "{\"ok\":true,\"waking\":true}");
    if (b == 2) return send_json(req, "200 OK", "{\"ok\":true,\"skipped\":\"already jailbroken\"}");
    char label[40] = "";
    if (strncmp(run, "macro:", 6) != 0) snprintf(label, sizeof(label), "%.15s (jailbroken steps)", name);
    return enqueue_seq_label(req, run, label);
}

/* ---------------------------------------------------------------- payloads */

static esp_err_t send_payloads(httpd_req_t *req)
{
    char *out = payload_list_json();
    if (!out) return httpd_resp_send_500(req);
    esp_err_t r = send_json(req, "200 OK", out);
    cJSON_free(out);
    return r;
}

/* GET  /api/payloads           stored list
   POST /api/payloads?ref=<id>  change an entry, or add it: [&name=][&show=0|1][&update=0|1]; &delete=1 removes it */
static esp_err_t h_payloads(httpd_req_t *req)
{
    if (req->method == HTTP_GET) return send_payloads(req);
    char err[96], ref[PAYLOAD_REF_MAX * 3 + 1] = "", name[160] = "";
    query_param(req, "ref", ref, sizeof(ref));
    query_param(req, "name", name, sizeof(name));
    bool ok = query_int(req, "delete", 0, 0, 1) ? payload_remove(ref, err, sizeof(err))
            : payload_set(ref, name, query_int(req, "show", -1, -1, 1), query_int(req, "update", -1, -1, 1), err, sizeof(err));
    return ok ? send_payloads(req) : send_error(req, "400 Bad Request", err);
}

/* POST /api/payloads/load   read the list from the Payload Manager on the console */
static esp_err_t h_payloads_load(httpd_req_t *req)
{
    char err[96];
    return payload_fetch(false, err, sizeof(err)) < 0 ? send_error(req, "502 Bad Gateway", err) : send_payloads(req);
}

/* POST /api/payloads/launch?ref=<id> */
static esp_err_t h_payloads_launch(httpd_req_t *req)
{
    char err[96], ref[PAYLOAD_REF_MAX * 3 + 1] = "";
    query_param(req, "ref", ref, sizeof(ref));
    if (!payload_start(ref, err, sizeof(err))) return send_error(req, "409 Conflict", err);
    return send_json(req, "200 OK", "{\"ok\":true,\"queued\":true}");
}

/* GET  /api/quick   list of quick starts
   POST /api/quick   form body name=&macro=&payloads=<id>,<id>: add one, with ?id=<n> change it; ?id=<n>&delete=1 removes it */
static esp_err_t h_quick(httpd_req_t *req)
{
    if (req->method == HTTP_POST) {
        char err[96];
        int id = query_int(req, "id", 0, -1, 9999);        /* no silent limit: that would hit another one */
        bool ok;
        if (query_int(req, "delete", 0, 0, 1)) {
            ok = quick_remove(id, err, sizeof(err));
        } else {
            char *body = read_body(req, 4096), *save = NULL;
            if (!body) return send_error(req, "400 Bad Request", "send name, macro and payloads as form data");
            const char *name = "", *macro = "", *payloads = "";
            for (char *pair = strtok_r(body, "&", &save); pair; pair = strtok_r(NULL, "&", &save)) {
                char *val = strchr(pair, '=');
                if (!val) continue;
                *val++ = 0;
                url_decode(val);
                if (!strcmp(pair, "name")) name = val;
                else if (!strcmp(pair, "macro")) macro = val;
                else if (!strcmp(pair, "payloads")) payloads = val;
            }
            ok = quick_set(id, name, macro, payloads, err, sizeof(err));
            free(body);
        }
        if (!ok) return send_error(req, "400 Bad Request", err);
    }
    char *out = quick_json();
    if (!out) return httpd_resp_send_500(req);
    esp_err_t r = send_json(req, "200 OK", out);
    cJSON_free(out);
    return r;
}

/* POST /api/quick/start?id=<n> */
static esp_err_t h_quick_start(httpd_req_t *req)
{
    char err[96];
    int r = quick_start(query_int(req, "id", 0, -1, 9999), err, sizeof(err));
    if (r < 0) return send_error(req, "409 Conflict", err);
    return send_json(req, "200 OK", r ? "{\"ok\":true,\"waking\":true}" : "{\"ok\":true,\"queued\":true}");
}

static esp_err_t h_record_start(httpd_req_t *req)
{
    kb_record_start();
    return send_ok(req);
}

static esp_err_t h_record_stop(httpd_req_t *req)
{
    char name[MACRO_NAME_MAX + 1];
    if (!query_macro_name(req, "name", name)) return send_error(req, "400 Bad Request", BAD_MACRO_NAME);
    const char *rec = kb_record_stop();
    bool saved = false;
    if (name[0]) {
        if (!rec[0]) return send_error(req, "400 Bad Request", "nothing recorded");
        saved = macro_save(name, rec);
        if (!saved) return send_error(req, "500 Internal Server Error", "could not save macro");
    }
    char *esc = malloc(SEQ_MAX_LEN * 2), *json = malloc(SEQ_MAX_LEN * 2 + 128);
    if (!esc || !json) { free(esc); free(json); return httpd_resp_send_500(req); }
    json_escape(rec, esc, SEQ_MAX_LEN * 2);
    snprintf(json, SEQ_MAX_LEN * 2 + 128, "{\"ok\":true,\"saved\":%s,\"name\":\"%s\",\"sequence\":\"%s\"}",
             saved ? "true" : "false", name, esc);
    esp_err_t r = send_json(req, "200 OK", json);
    free(esc);
    free(json);
    return r;
}

static esp_err_t h_pair(httpd_req_t *req) { kb_pair_start(); return send_ok(req); }
static esp_err_t h_unpair(httpd_req_t *req) { kb_unpair(); return send_ok(req); }
static esp_err_t h_disconnect(httpd_req_t *req) { kb_disconnect(); return send_ok(req); }

static esp_err_t h_connect(httpd_req_t *req)
{
    static kb_cmd_t cmd;
    char err[96];
    cmd_from_query(req, &cmd);
    cmd.connect_only = true;
    cmd.idle_ms = query_int(req, "idle", 0, 0, 3600000);
    if (!kb_enqueue(&cmd, err, sizeof(err))) return send_error(req, "503 Service Unavailable", err);
    return send_json(req, "200 OK", "{\"ok\":true,\"queued\":true}");
}

static esp_err_t h_reboot(httpd_req_t *req)
{
    send_ok(req);
    restart_later(500);
    return ESP_OK;
}

/* form value of an address: "" if missing, false if too long */
static bool form_ip(const char *body, const char *key, char out[48])
{
    out[0] = 0;
    esp_err_t e = httpd_query_key_value(body, key, out, 48);
    if (e == ESP_ERR_HTTPD_RESULT_TRUNC) return false;
    if (e != ESP_OK) { out[0] = 0; return true; }
    url_decode(out);
    char *s = out + strspn(out, " \t");
    memmove(out, s, strlen(s) + 1);
    out[strcspn(out, " \t")] = 0;
    return true;
}

/* POST /api/wifi  body: ssid=&password= and/or ip_mode=dhcp|static&ip=&mask=&gateway=&dns=
   Without ssid the stored network is kept, without ip_mode the stored address. */
static esp_err_t h_wifi(httpd_req_t *req)
{
    char *body = read_body(req, 768);
    if (!body) return send_error(req, "400 Bad Request", "send ssid and password as form data");
    char mode[8] = "", ip[48], mask[48], gw[48], dns[48], err[96];
    bool has_mode = httpd_query_key_value(body, "ip_mode", mode, sizeof(mode)) != ESP_ERR_NOT_FOUND;
    bool fixed = !strcmp(mode, "static");
    bool fits = form_ip(body, "ip", ip) && form_ip(body, "mask", mask) && form_ip(body, "gateway", gw) && form_ip(body, "dns", dns);
    /* URL-encoded: up to 3 bytes per character */
    char ssid[32 * 3 + 1] = "", pass[64 * 3 + 1] = "";
    esp_err_t e1 = httpd_query_key_value(body, "ssid", ssid, sizeof(ssid));
    esp_err_t e2 = httpd_query_key_value(body, "password", pass, sizeof(pass));
    free(body);
    if (e1 == ESP_ERR_HTTPD_RESULT_TRUNC) return send_error(req, "400 Bad Request", "SSID too long");
    if (e1 != ESP_OK) ssid[0] = 0;
    bool keep_net = !ssid[0] && has_mode && !net_ap_mode();     /* only the address changes */
    if (!ssid[0] && !keep_net) return send_error(req, "400 Bad Request", "ssid missing");
    if (has_mode && !fixed && strcmp(mode, "dhcp")) return send_error(req, "400 Bad Request", "ip_mode: dhcp or static");
    if (fixed && (!fits || !ip[0])) return send_error(req, "400 Bad Request", "IP address: expected e.g. 192.168.1.50");
    if (e2 == ESP_ERR_HTTPD_RESULT_TRUNC) return send_error(req, "400 Bad Request", "password too long");
    if (e2 != ESP_OK) pass[0] = 0;
    url_decode(ssid);
    url_decode(pass);
    settings_t before = g_cfg;
    if (has_mode && !settings_set_address(fixed ? ip : "", mask, gw, dns, err, sizeof(err))) return send_error(req, "400 Bad Request", err);
    const char *werr = keep_net ? NULL : net_set_wifi(ssid, pass);
    if (werr) { g_cfg = before; return send_error(req, "400 Bad Request", werr); }
    if (has_mode && !settings_save_address()) {
        g_cfg = before;
        return send_error(req, "500 Internal Server Error", "could not save the IP address");
    }
    send_json(req, "200 OK", "{\"ok\":true,\"restarting\":true}");
    restart_later(800);
    return ESP_OK;
}

/* POST /api/update/check     look for a new release; result in "update" of /api/status
   POST /api/update/install   restart and install the latest release from GitHub */
static esp_err_t h_update_check(httpd_req_t *req)
{
    char err[96];
    return update_check(err, sizeof(err)) ? send_ok(req) : send_error(req, "503 Service Unavailable", err);
}

static esp_err_t h_update_install(httpd_req_t *req)
{
    char err[96];
    if (!update_install(err, sizeof(err))) return send_error(req, "409 Conflict", err);
    return send_json(req, "200 OK", "{\"ok\":true,\"restarting\":true}");
}

static esp_err_t h_ota(httpd_req_t *req)
{
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part || req->content_len <= 0) return send_error(req, "400 Bad Request", "send firmware.bin as body");
    esp_ota_handle_t ota;
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "ota begin failed");
    }
    char *buf = malloc(4096);
    if (!buf) { esp_ota_abort(ota); return httpd_resp_send_500(req); }
    int remaining = req->content_len, timeouts = 0;
    app_set_status("updating");
    while (remaining > 0) {
        int r = httpd_req_recv(req, buf, remaining < 4096 ? remaining : 4096);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 6) continue;   /* ~30 s without data: give up */
        if (r <= 0 || esp_ota_write(ota, buf, r) != ESP_OK) {
            free(buf);
            esp_ota_abort(ota);
            app_set_status("idle");
            return send_error(req, "500 Internal Server Error", "ota write failed");
        }
        remaining -= r;
        timeouts = 0;
    }
    free(buf);
    if (esp_ota_end(ota) != ESP_OK || esp_ota_set_boot_partition(part) != ESP_OK) {
        app_set_status("idle");
        return send_error(req, "500 Internal Server Error", "ota image invalid");
    }
    send_json(req, "200 OK", "{\"ok\":true,\"restarting\":true}");
    restart_later(500);
    return ESP_OK;
}

/* GET /api/log?since=<pos>  log text written after pos; header X-Log-Next = next pos
   POST /api/log/clear */
static esp_err_t h_log(httpd_req_t *req)
{
    char q[24] = "";
    uint32_t since = 0;
    if (query_param(req, "since", q, sizeof(q))) since = (uint32_t)strtoul(q, NULL, 10);
    char *buf = malloc(8192);
    if (!buf) return httpd_resp_send_500(req);
    uint32_t next = 0;
    size_t n = log_read(since, buf, 8192, &next);
    char nx[16];
    snprintf(nx, sizeof(nx), "%" PRIu32, next);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "X-Log-Next", nx);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, buf, (ssize_t)n);
    free(buf);
    return r;
}

static esp_err_t h_log_clear(httpd_req_t *req)
{
    log_clear();
    return send_ok(req);
}

/* ---------------------------------------------------------- backup/restore */

/* moves the array key out of json (freed) into root */
static bool add_list(cJSON *root, const char *key, char *json)
{
    cJSON *o = json ? cJSON_Parse(json) : NULL;
    cJSON *arr = cJSON_DetachItemFromObjectCaseSensitive(o, key);
    bool ok = arr && cJSON_AddItemToObject(root, key, arr);
    cJSON_Delete(o);
    cJSON_free(json);
    return ok;
}

static bool add_macros(cJSON *root)
{
    cJSON *mac = cJSON_AddObjectToObject(root, "macros");
    char *names = macro_list(), *save = NULL;
    bool ok = mac && names;
    for (char *n = ok ? strtok_r(names, ",", &save) : NULL; n && ok; n = strtok_r(NULL, ",", &save)) {
        char *m = macro_load(n);
        ok = m && cJSON_AddStringToObject(mac, n, m);
        free(m);
    }
    free(names);
    return ok;
}

/* GET /api/backup?macros=1&settings=1  - passwords (MQTT, web UI) and Wi-Fi are never included */
static esp_err_t h_backup(httpd_req_t *req)
{
    bool with_macros = query_int(req, "macros", 1, 0, 1);
    bool with_settings = query_int(req, "settings", 1, 0, 1);
    bool ok = true;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "format", "ps5-remote-backup");
    cJSON_AddStringToObject(root, "firmware", FW_VERSION);
    if (with_settings) {
        char *buf = malloc(2048);
        ok = false;
        if (buf) {
            settings_json(buf, 2048);
            cJSON *set = cJSON_Parse(buf);
            free(buf);
            if (set) {
                /* has_<secret> flags say nothing useful in a backup; the device's own address belongs to
                   Wi-Fi, which is not part of it (a second device must not get the same one) */
                cJSON *it = set->child;
                while (it) {
                    cJSON *next = it->next;
                    if (strncmp(it->string, "has_", 4) == 0 || strncmp(it->string, "sta_", 4) == 0) cJSON_DeleteItemFromObject(set, it->string);
                    it = next;
                }
                ok = cJSON_AddItemToObject(root, "settings", set);
            }
        }
    }
    if (with_macros) ok = ok && add_macros(root) && add_list(root, "quick", quick_json()) && add_list(root, "payloads", payload_list_json());
    char *out = ok ? cJSON_Print(root) : NULL;
    cJSON_Delete(root);
    if (!out) return send_error(req, "500 Internal Server Error", "not enough memory for a complete backup, try again");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"ps5-remote-backup.json\"");
    esp_err_t r = send_json(req, "200 OK", out);
    cJSON_free(out);
    return r;
}

/* POST /api/restore?mode=merge|replace&name=<new name for a single macro>
   body: a backup (format ps5-remote-backup) or one shared macro (format ps5-remote-macro)
   replace: 409 and nothing is changed if not all macros and quick starts can be stored
   (500 if the old ones could not be put back either).
   Otherwise ok is false if something was left out or needs attention (warnings). */
static esp_err_t h_restore(httpd_req_t *req)
{
    char *body = read_body(req, 32768);
    if (!body) return send_error(req, "400 Bad Request", "send the backup JSON as body (max 32 KB)");
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) return send_error(req, "400 Bad Request", "not valid JSON");
    const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(root, "format");
    bool single = cJSON_IsString(fmt) && strcmp(fmt->valuestring, "ps5-remote-macro") == 0;
    if (!single && !(cJSON_IsString(fmt) && strcmp(fmt->valuestring, "ps5-remote-backup") == 0)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "not a PS5 Remote backup or macro file");
    }
    char mode[12] = "merge";
    query_param(req, "mode", mode, sizeof(mode));
    bool replace = strcmp(mode, "replace") == 0;

    cJSON *res = cJSON_CreateObject();
    cJSON *imported = cJSON_AddArrayToObject(res, "macros_imported");
    cJSON *skipped = cJSON_AddArrayToObject(res, "macros_skipped");
    cJSON *serr = cJSON_AddArrayToObject(res, "settings_errors");
    cJSON *warnings = cJSON_AddArrayToObject(res, "warnings");
    int applied = 0;
    bool attention = false;
    char err[96];

    if (single) {
        const cJSON *nm = cJSON_GetObjectItemCaseSensitive(root, "name");
        const cJSON *sq = cJSON_GetObjectItemCaseSensitive(root, "sequence");
        char name[MACRO_NAME_MAX + 4] = "";     /* longer than allowed, so that a cut name stays invalid */
        bool name_ok = query_macro_name(req, "name", name);
        if (name_ok && !name[0] && cJSON_IsString(nm)) strlcpy(name, nm->valuestring, sizeof(name));
        for (char *p = name; *p; p++) *p = tolower((unsigned char)*p);
        if (!name_ok || !macro_name_valid(name) || !cJSON_IsString(sq)) {
            cJSON_AddItemToArray(skipped, cJSON_CreateString("invalid macro name or sequence"));
        } else if (!macro_check(name, sq->valuestring, err, sizeof(err))) {
            cJSON_AddItemToArray(skipped, cJSON_CreateString(err));
        } else if (macro_save(name, sq->valuestring)) {
            cJSON_AddItemToArray(imported, cJSON_CreateString(name));
        } else {
            cJSON_AddItemToArray(skipped, cJSON_CreateString("could not save (storage full?)"));
        }
    } else {
        cJSON *mac = cJSON_GetObjectItemCaseSensitive(root, "macros");
        const cJSON *pays = cJSON_GetObjectItemCaseSensitive(root, "payloads"), *quick = cJSON_GetObjectItemCaseSensitive(root, "quick");
        int quicks = 0;
        if (replace) {
            char why[128], msg[200];
            restore_t r = restore_replace(cJSON_IsObject(mac) ? mac : NULL, cJSON_IsArray(quick) ? quick : NULL, &quicks, warnings, why, sizeof(why));
            if (r == RESTORE_UNCHANGED || r == RESTORE_BROKEN) {
                cJSON_Delete(root);
                cJSON_Delete(res);
                bool broken = r == RESTORE_BROKEN;
                snprintf(msg, sizeof(msg), broken ? "Restore failed halfway, please check your macros - %s" : "Nothing restored - %s", why);
                return send_error(req, broken ? "500 Internal Server Error" : "409 Conflict", msg);
            }
            if (r == RESTORE_CHECK) attention = true;
            const cJSON *m;
            if (cJSON_IsObject(mac)) cJSON_ArrayForEach(m, mac) cJSON_AddItemToArray(imported, cJSON_CreateString(m->string));
        } else if (cJSON_IsObject(mac)) {
            /* A macro that uses macro:<other> is only valid once <other> exists, and the file
               can list them in any order: repeat until a pass imports nothing more. */
            bool progress = true, last = false;
            while (mac->child) {
                last = !progress;
                progress = false;
                for (cJSON *m = mac->child, *next; m; m = next) {
                    next = m->next;
                    char msg[128];
                    if (!macro_name_valid(m->string) || !cJSON_IsString(m)) {
                        snprintf(msg, sizeof(msg), "%.20s: invalid name or value", m->string);
                        cJSON_AddItemToArray(skipped, cJSON_CreateString(msg));
                    } else if (!macro_check(m->string, m->valuestring, err, sizeof(err))) {
                        if (!last) continue;
                        snprintf(msg, sizeof(msg), "%s: %s", m->string, err);
                        cJSON_AddItemToArray(skipped, cJSON_CreateString(msg));
                    } else if (macro_save(m->string, m->valuestring)) {
                        cJSON_AddItemToArray(imported, cJSON_CreateString(m->string));
                        progress = true;
                    } else {
                        snprintf(msg, sizeof(msg), "%s: could not save (storage full?)", m->string);
                        cJSON_AddItemToArray(skipped, cJSON_CreateString(msg));
                    }
                    cJSON_Delete(cJSON_DetachItemViaPointer(mac, m));
                }
            }
        }
        if (cJSON_IsArray(pays) && !payload_restore(pays, err, sizeof(err))) cJSON_AddItemToArray(skipped, cJSON_CreateString(err));
        const cJSON *q;
        if (!replace && cJSON_IsArray(quick)) cJSON_ArrayForEach(q, quick) {
            char msg[160];
            if (quick_restore(q, err, sizeof(err))) { quicks++; continue; }
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(q, "name"));
            snprintf(msg, sizeof(msg), "quick start %.39s: %s", name ? name : "", err);
            cJSON_AddItemToArray(skipped, cJSON_CreateString(msg));
        }
        if (cJSON_IsArray(quick)) {
            cJSON_AddNumberToObject(res, "quick_imported", quicks);
            if (!restore_check_quick(quick, warnings)) attention = true;
        }
        const cJSON *set = cJSON_GetObjectItemCaseSensitive(root, "settings");
        if (cJSON_IsObject(set)) {
            settings_t before = g_cfg;
            const cJSON *v;
            cJSON_ArrayForEach(v, set) {
                const char *k = v->string;
                if (!k || !strncmp(k, "has_", 4) || !strncmp(k, "sta_", 4) || !strcmp(k, "mqtt_pass") || !strcmp(k, "ui_pass")) continue;
                char val[128];
                if (cJSON_IsString(v)) strlcpy(val, v->valuestring, sizeof(val));
                else if (cJSON_IsNumber(v)) snprintf(val, sizeof(val), "%.15g", v->valuedouble);    /* not rounded: settings_set refuses 20.5 */
                else continue;
                if (settings_set(k, val, err, sizeof(err))) applied++;
                else cJSON_AddItemToArray(serr, cJSON_CreateString(err));
            }
            if (applied && !settings_save()) {
                g_cfg = before;
                applied = 0;
                cJSON_AddItemToArray(serr, cJSON_CreateString("could not save settings"));
            } else if (applied && (strcmp(before.mqtt_uri, g_cfg.mqtt_uri) || strcmp(before.mqtt_user, g_cfg.mqtt_user) ||
                                   strcmp(before.mqtt_prefix, g_cfg.mqtt_prefix))) {
                ha_mqtt_restart();
            }
        }
    }
    cJSON_Delete(root);
    bool left_out = skipped->child || serr->child;
    cJSON_AddBoolToObject(res, "ok", !left_out && !attention);
    if (single && left_out) cJSON_AddStringToObject(res, "error", skipped->child->valuestring);
    else if (left_out) cJSON_AddStringToObject(res, "error", "not everything could be restored");
    else if (attention) cJSON_AddStringToObject(res, "error", warnings->child ? warnings->child->valuestring : "restored, please check your macros");
    cJSON_AddNumberToObject(res, "settings_applied", applied);
    char *out = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    app_notify();
    if (!out) return httpd_resp_send_500(req);
    esp_err_t r = send_json(req, "200 OK", out);
    cJSON_free(out);
    return r;
}

static esp_err_t h_forget_pairings(httpd_req_t *req)
{
    kb_forget_all();
    return send_ok(req);
}

/* POST /api/factory-reset  body: confirm=RESET[&keep_wifi=1] */
static esp_err_t h_factory_reset(httpd_req_t *req)
{
    char *body = read_body(req, 128);
    char confirm[12] = "", keep[4] = "";
    if (body) {
        httpd_query_key_value(body, "confirm", confirm, sizeof(confirm));
        httpd_query_key_value(body, "keep_wifi", keep, sizeof(keep));
        free(body);
    }
    if (strcmp(confirm, "RESET") != 0) return send_error(req, "400 Bad Request", "send confirm=RESET");
    send_json(req, "200 OK", "{\"ok\":true,\"restarting\":true}");
    factory_reset(keep[0] == '1');
    return ESP_OK;
}

/* ------------------------------------------------------------------- login */

/* Optional HTTP Basic auth (any user name, password = setting ui_pass). */
static bool authorized(httpd_req_t *req)
{
    if (!g_cfg.ui_pass[0]) return true;
    char hdr[160];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) return false;
    if (strncasecmp(hdr, "Basic ", 6) != 0) return false;
    unsigned char dec[120];
    size_t n = 0;
    if (mbedtls_base64_decode(dec, sizeof(dec) - 1, &n, (const unsigned char *)hdr + 6, strlen(hdr + 6)) != 0) return false;
    dec[n] = 0;
    char *colon = strchr((char *)dec, ':');
    if (!colon) return false;
    const char *pw = colon + 1;
    size_t a = strlen(pw), b = strlen(g_cfg.ui_pass);
    unsigned diff = a ^ b;
    for (size_t i = 0; i < a && i < b; i++) diff |= (unsigned char)pw[i] ^ (unsigned char)g_cfg.ui_pass[i];
    return diff == 0;
}

static esp_err_t auth_gate(httpd_req_t *req)
{
    if (!authorized(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"PS5 Remote\", charset=\"UTF-8\"");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"login required\"}");
    }
    /* Bluetooth is off and the flash is being written: only look, don't touch */
    if (update_running() && req->method != HTTP_GET) return send_error(req, "409 Conflict", "firmware update in progress");
    esp_err_t (*h)(httpd_req_t *) = req->user_ctx;
    return h(req);
}

/* -------------------------------------------------------------------- start */

void web_start(void)
{
    if (s_srv) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 48;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    if (httpd_start(&s_srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "http server start failed");
        return;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/",                  .method = HTTP_GET,    .handler = h_index},
        {.uri = "/api/status",        .method = HTTP_GET,    .handler = h_status},
        {.uri = "/api/settings",      .method = HTTP_GET,    .handler = h_settings_get},
        {.uri = "/api/settings",      .method = HTTP_POST,   .handler = h_settings_post},
        {.uri = "/api/wake",          .method = HTTP_POST,   .handler = h_wake},
        {.uri = "/api/start",         .method = HTTP_POST,   .handler = h_start},
        {.uri = "/api/key/*",         .method = HTTP_POST,   .handler = h_key},
        {.uri = "/api/sequence",      .method = HTTP_POST,   .handler = h_sequence},
        {.uri = "/api/macros",        .method = HTTP_GET,    .handler = h_macros_list},
        {.uri = "/api/macros/*",      .method = HTTP_GET,    .handler = h_macro},
        {.uri = "/api/macros/*",      .method = HTTP_POST,   .handler = h_macro},
        {.uri = "/api/macros/*",      .method = HTTP_PUT,    .handler = h_macro},
        {.uri = "/api/macros/*",      .method = HTTP_DELETE, .handler = h_macro},
        {.uri = "/api/record/start",  .method = HTTP_POST,   .handler = h_record_start},
        {.uri = "/api/record/stop",   .method = HTTP_POST,   .handler = h_record_stop},
        {.uri = "/api/payloads",      .method = HTTP_GET,    .handler = h_payloads},
        {.uri = "/api/payloads",      .method = HTTP_POST,   .handler = h_payloads},
        {.uri = "/api/payloads/load", .method = HTTP_POST,   .handler = h_payloads_load},
        {.uri = "/api/payloads/launch", .method = HTTP_POST, .handler = h_payloads_launch},
        {.uri = "/api/quick",         .method = HTTP_GET,    .handler = h_quick},
        {.uri = "/api/quick",         .method = HTTP_POST,   .handler = h_quick},
        {.uri = "/api/quick/start",   .method = HTTP_POST,   .handler = h_quick_start},
        {.uri = "/api/pair",          .method = HTTP_POST,   .handler = h_pair},
        {.uri = "/api/unpair",        .method = HTTP_POST,   .handler = h_unpair},
        {.uri = "/api/connect",       .method = HTTP_POST,   .handler = h_connect},
        {.uri = "/api/disconnect",    .method = HTTP_POST,   .handler = h_disconnect},
        {.uri = "/api/reboot",        .method = HTTP_POST,   .handler = h_reboot},
        {.uri = "/api/wifi",          .method = HTTP_POST,   .handler = h_wifi},
        {.uri = "/api/ota",           .method = HTTP_POST,   .handler = h_ota},
        {.uri = "/api/update/check",  .method = HTTP_POST,   .handler = h_update_check},
        {.uri = "/api/update/install", .method = HTTP_POST,  .handler = h_update_install},
        {.uri = "/api/log",           .method = HTTP_GET,    .handler = h_log},
        {.uri = "/api/backup",        .method = HTTP_GET,    .handler = h_backup},
        {.uri = "/api/restore",       .method = HTTP_POST,   .handler = h_restore},
        {.uri = "/api/forget-pairings", .method = HTTP_POST, .handler = h_forget_pairings},
        {.uri = "/api/factory-reset", .method = HTTP_POST,   .handler = h_factory_reset},
        {.uri = "/api/log/clear",     .method = HTTP_POST,   .handler = h_log_clear},
        /* short URL aliases (wake-on-pad style /wake/playstation included) */
        {.uri = "/status",            .method = HTTP_GET,    .handler = h_status},
        {.uri = "/key/*",             .method = HTTP_POST,   .handler = h_key},
        {.uri = "/sequence",          .method = HTTP_POST,   .handler = h_sequence},
        {.uri = "/macro/*",           .method = HTTP_POST,   .handler = h_macro},
        {.uri = "/macros",            .method = HTTP_GET,    .handler = h_macros_list},
        {.uri = "/wake/playstation",  .method = HTTP_POST,   .handler = h_wake},
        {.uri = "/ota",               .method = HTTP_POST,   .handler = h_ota},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_uri_t u = uris[i];
        u.user_ctx = (void *)u.handler;     /* every route goes through the optional login */
        u.handler = auth_gate;
        httpd_register_uri_handler(s_srv, &u);
    }
    ESP_LOGI(TAG, "http server running");
}
