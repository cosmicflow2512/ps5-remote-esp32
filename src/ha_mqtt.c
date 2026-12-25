/*
 * Home Assistant integration over MQTT discovery.
 *
 * Topics (base = ps5remote/<id>):
 *   <base>/availability      online / offline (last will)
 *   <base>/state             status JSON (same as GET /api/status)
 *   <base>/settings          settings JSON (same as GET /api/settings)
 *   <base>/macro_steps       steps of the selected macro (plain text)
 *   <base>/cmd/<action>      wake, run (payload = macro), start, run_macro, disconnect, pair, reboot, key (payload = key),
 *                            quick_start (payload = its number), start_payload (the one chosen in the select),
 *                            payload (payload = id of a payload in the Payload Manager)
 *   <base>/set/<name>        settings, selected_macro, macro_steps
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "mqtt_client.h"

#include "app.h"

static const char *TAG = "ha";

#define BIT_DISCOVERY  BIT0
#define BIT_STATE      BIT1
#define BIT_RESTART    BIT2
#define BUF_LEN        1536

static esp_mqtt_client_handle_t s_client;
static EventGroupHandle_t s_ev;
static volatile bool s_connected;
static char s_node[24];        /* ps5remote_xxxxxx */
static char s_base[40];        /* ps5remote/xxxxxx */
static char s_macros_published[512];
static char *s_payloads_published;      /* object ids, comma separated */
static char s_sel_ref[PAYLOAD_REF_MAX + 1], s_sel_option[PAYLOAD_REF_MAX + 1];   /* payload chosen in the select */
static char s_uri[96], s_user[48], s_pass[64], s_will[64];

bool ha_mqtt_connected(void) { return s_connected; }

void ha_mqtt_publish_state(void)
{
    if (s_ev) xEventGroupSetBits(s_ev, BIT_STATE);
}

void ha_mqtt_publish_discovery(void)
{
    if (s_ev) xEventGroupSetBits(s_ev, BIT_DISCOVERY);
}

void ha_mqtt_restart(void)
{
    if (s_ev) xEventGroupSetBits(s_ev, BIT_RESTART);
}

static void pub(const char *topic, const char *data, bool retain)
{
    if (!s_client || !s_connected) return;
    esp_mqtt_client_publish(s_client, topic, data, 0, 1, retain);
}

/* ------------------------------------------------------------- discovery */

static char *s_buf;

static int dev_block(char *b, size_t n)
{
    return snprintf(b, n,
        "\"availability_topic\":\"%s/availability\","
        "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"PS5 Remote\",\"manufacturer\":\"" FW_NAME "\","
        "\"model\":\"ESP32 PS5 Remote\",\"sw_version\":\"" FW_VERSION "\",\"configuration_url\":\"http://%s/\"}",
        s_base, s_node, net_ip());
}

/* extra: additional JSON members without leading comma */
static void disc(const char *component, const char *obj, const char *name, const char *extra)
{
    char topic[224];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config", g_cfg.mqtt_prefix, component, s_node, obj);
    size_t len = strlen(extra) + 768;
    char *buf = malloc(len);
    if (!buf) return;
    int o = snprintf(buf, len, "{\"name\":\"%s\",\"unique_id\":\"%s_%s\",", name, s_node, obj);
    o += dev_block(buf + o, len - o);
    snprintf(buf + o, len - o, ",%s}", extra);
    pub(topic, buf, true);
    free(buf);
}

static void disc_button(const char *obj, const char *name, const char *icon, const char *cmd, const char *payload, const char *cat)
{
    char x[448];
    snprintf(x, sizeof(x), "\"command_topic\":\"%s/cmd/%s\",\"payload_press\":\"%s\",\"icon\":\"%s\"%s%s%s",
             s_base, cmd, payload, icon, cat ? ",\"entity_category\":\"" : "", cat ? cat : "", cat ? "\"" : "");
    disc("button", obj, name, x);
}

static void disc_number(const char *key, const char *name, int min, int max, int step, const char *unit, const char *icon)
{
    char x[512];
    snprintf(x, sizeof(x),
             "\"command_topic\":\"%s/set/%s\",\"state_topic\":\"%s/settings\",\"value_template\":\"{{ value_json.%s }}\","
             "\"min\":%d,\"max\":%d,\"step\":%d,\"mode\":\"box\",%s%s%s\"icon\":\"%s\","
             "\"entity_category\":\"config\"",
             s_base, key, s_base, key, min, max, step,
             unit[0] ? "\"unit_of_measurement\":\"" : "", unit, unit[0] ? "\"," : "", icon);
    disc("number", key, name, x);
}

static void disc_text_setting(const char *key, const char *name, int max, const char *pattern, const char *icon)
{
    char x[512];
    snprintf(x, sizeof(x),
             "\"command_topic\":\"%s/set/%s\",\"state_topic\":\"%s/settings\",\"value_template\":\"{{ value_json.%s }}\","
             "\"max\":%d,%s%s%s\"icon\":\"%s\",\"entity_category\":\"config\"",
             s_base, key, s_base, key, max, pattern ? "\"pattern\":\"" : "", pattern ? pattern : "", pattern ? "\"," : "", icon);
    disc("text", key, name, x);
}

static int options_json(char *out, size_t n, const char *names)
{
    size_t o = snprintf(out, n, "[");
    char tmp[512];
    strlcpy(tmp, names, sizeof(tmp));
    char *save = NULL;
    int count = 0;
    for (char *m = strtok_r(tmp, ",", &save); m && o < n; m = strtok_r(NULL, ",", &save)) {
        o += snprintf(out + o, n - o, "%s\"%s\"", count ? "," : "", m);
        count++;
    }
    if (count == 0 && o < n) o += snprintf(out + o, n - o, "\"-\"");
    if (o < n) snprintf(out + o, n - o, "]");
    return count;
}

static void disc_remove(const char *component, const char *obj)
{
    char topic[224];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config", g_cfg.mqtt_prefix, component, s_node, obj);
    pub(topic, "", true);
}

static bool name_in_list(const char *name, const char *list)
{
    size_t n = strlen(name);
    for (const char *p = list; *p; ) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == n && strncmp(p, name, n) == 0) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

/* macro select + one button per macro ("Run <name>") */
static void disc_macros(void)
{
    char names[512], opts[640], x[1024];
    macro_list(names, sizeof(names));
    options_json(opts, sizeof(opts), names);
    snprintf(x, sizeof(x),
             "\"command_topic\":\"%s/set/selected_macro\",\"state_topic\":\"%s/state\","
             "\"value_template\":\"{{ value_json.selected_macro }}\",\"options\":%s,\"icon\":\"mdi:playlist-edit\"",
             s_base, s_base, opts);
    disc("select", "selected_macro", "Macro to edit", x);

    char tmp[512], obj[32], label[40];
    strlcpy(tmp, names, sizeof(tmp));
    char *save = NULL;
    for (char *m = strtok_r(tmp, ",", &save); m; m = strtok_r(NULL, ",", &save)) {
        snprintf(obj, sizeof(obj), "macro_%s", m);
        snprintf(label, sizeof(label), "Run %s", m);
        disc_button(obj, label, "mdi:play-circle-outline", "run", m, NULL);
    }
    /* macros deleted since the last publish */
    strlcpy(tmp, s_macros_published, sizeof(tmp));
    save = NULL;
    for (char *m = strtok_r(tmp, ",", &save); m; m = strtok_r(NULL, ",", &save)) {
        if (!name_in_list(m, names)) {
            snprintf(obj, sizeof(obj), "macro_%s", m);
            disc_remove("button", obj);
        }
    }
    strlcpy(s_macros_published, names, sizeof(s_macros_published));
}

/* one button per payload that is switched on in the payload list ("Start <name>") */
static void payload_button(const char *ref, const char *name, void *arg)
{
    char **ids = arg;
    char obj[PAYLOAD_REF_MAX + 9], label[56];
    snprintf(obj, sizeof(obj), "payload_%s", ref);
    for (char *p = obj; *p; p++) if (strchr("./@", *p)) *p = '_';
    snprintf(label, sizeof(label), "Start %s", name);
    disc_button(obj, label, "mdi:rocket-launch-outline", "payload", ref, NULL);
    size_t have = *ids ? strlen(*ids) : 0;
    char *n = realloc(*ids, have + strlen(obj) + 2);
    if (!n) return;
    sprintf(n + have, "%s%s", have ? "," : "", obj);
    *ids = n;
}

static void disc_payloads(void)
{
    char *ids = NULL, *save = NULL;
    payload_each(PAYLOAD_SHOW, payload_button, &ids);
    /* switched off or removed since the last publish */
    for (char *o = s_payloads_published ? strtok_r(s_payloads_published, ",", &save) : NULL; o; o = strtok_r(NULL, ",", &save)) {
        if (!name_in_list(o, ids ? ids : "")) disc_remove("button", o);
    }
    free(s_payloads_published);
    s_payloads_published = ids;
}

/* One button per quick start. The entity id holds its number, so it stays when it is renamed. */
static void disc_quick(void)
{
    for (int id = 1; id <= QUICK_MAX; id++) {
        char obj[24] = "quick_start", num[4], name[48], x[320];
        snprintf(num, sizeof(num), "%d", id);
        if (id > 1) snprintf(obj, sizeof(obj), "quick_start_%d", id);
        if (!quick_name(id, name, sizeof(name))) { disc_remove("button", obj); continue; }
        snprintf(x, sizeof(x), "\"command_topic\":\"%s/cmd/quick_start\",\"payload_press\":\"%s\",\"icon\":\"mdi:rocket-launch\","
                 "\"default_entity_id\":\"button.ps5_remote_%s\"", s_base, num, obj);
        disc("button", obj, name, x);
    }
}

/* Select with every payload in the list, plus a button that starts the chosen one. If two
   payloads have the same name, the second one is listed by its id. */
typedef struct { char *json; size_t len; bool have; const char *option; } options_t;

static void payload_option(const char *ref, const char *name, void *arg)
{
    options_t *o = arg;
    char item[PAYLOAD_REF_MAX + 4];
    snprintf(item, sizeof(item), "\"%s\"", name);
    if (o->json && strstr(o->json, item)) snprintf(item, sizeof(item), "\"%s\"", ref);
    size_t n = strlen(item);
    char *j = realloc(o->json, o->len + n + 2);
    if (!j) return;
    snprintf(j + o->len, n + 2, "%s%s", o->len ? "," : "", item);
    o->len += n + (o->len ? 1 : 0);
    o->json = j;
    item[n - 1] = 0;
    if (!strcmp(ref, s_sel_ref) && !strcmp(item + 1, s_sel_option)) o->have = true;
    if (o->option && !strcmp(item + 1, o->option)) {        /* chosen just now */
        strlcpy(s_sel_ref, ref, sizeof(s_sel_ref));
        strlcpy(s_sel_option, o->option, sizeof(s_sel_option));
        o->have = true;
    }
}

static void publish_selected_payload(void)
{
    char topic[64];
    snprintf(topic, sizeof(topic), "%s/selected_payload", s_base);
    pub(topic, s_sel_option[0] ? s_sel_option : "None", true);
}

static void disc_payload_select(void)
{
    options_t o = {0};
    payload_each(0, payload_option, &o);
    if (!o.json) {
        disc_remove("select", "payload");
        disc_remove("button", "start_payload");
        return;
    }
    if (!o.have) s_sel_ref[0] = s_sel_option[0] = 0;        /* no longer in the list */
    size_t len = o.len + 256;
    char *x = malloc(len);
    if (x) {
        snprintf(x, len, "\"command_topic\":\"%s/set/selected_payload\",\"state_topic\":\"%s/selected_payload\","
                 "\"options\":[%s],\"icon\":\"mdi:package-variant\"", s_base, s_base, o.json);
        disc("select", "payload", "Payload", x);
    }
    free(x);
    free(o.json);
    disc_button("start_payload", "Start selected payload", "mdi:play-circle-outline", "start_payload", "PRESS", NULL);
    publish_selected_payload();
}

static void publish_discovery(void)
{
    char x[512];
    disc_button("wake", "Turn on console", "mdi:power", "wake", "PRESS", NULL);
    disc_button("disconnect", "Disconnect keyboard", "mdi:bluetooth-off", "disconnect", "PRESS", NULL);
    disc_button("pair", "Keyboard pairing mode", "mdi:bluetooth-connect", "pair", "PRESS", "config");
    snprintf(x, sizeof(x), "\"command_topic\":\"%s/cmd/reboot\",\"payload_press\":\"PRESS\",\"device_class\":\"restart\","
             "\"entity_category\":\"config\"", s_base);
    disc("button", "reboot", "Restart", x);

    disc_button("key_up", "Key up", "mdi:arrow-up-bold", "key", "up", NULL);
    disc_button("key_down", "Key down", "mdi:arrow-down-bold", "key", "down", NULL);
    disc_button("key_left", "Key left", "mdi:arrow-left-bold", "key", "left", NULL);
    disc_button("key_right", "Key right", "mdi:arrow-right-bold", "key", "right", NULL);
    disc_button("key_enter", "Key enter", "mdi:keyboard-return", "key", "enter", NULL);
    disc_button("key_back", "Key back", "mdi:keyboard-esc", "key", "esc", NULL);
    disc_button("key_backspace", "Key backspace", "mdi:backspace-outline", "key", "backspace", NULL);
    disc_button("key_home", "Key PS Home", "mdi:home-outline", "key", "hold:pause:1500", NULL);
    disc_button("key_control_center", "Key PS Control Center", "mdi:controller", "key", "pause", NULL);

    disc_quick();
    disc_macros();
    disc_payloads();
    disc_payload_select();
    snprintf(x, sizeof(x),
             "\"command_topic\":\"%s/set/macro_steps\",\"state_topic\":\"%s/macro_steps\",\"max\":255,"
             "\"icon\":\"mdi:format-list-numbered\"", s_base, s_base);
    disc("text", "macro_steps", "Macro steps", x);

    disc_number("timing_scale", "Macro timing", 25, 400, 5, "%", "mdi:timer-cog-outline");
    disc_number("press_ms", "Key press time", 20, 2000, 10, "ms", "mdi:gesture-tap");
    disc_number("gap_ms", "Key gap", 0, 10000, 10, "ms", "mdi:timer-sand");
    disc_number("conn_delay_ms", "Delay after keyboard connects", 300, 30000, 100, "ms", "mdi:bluetooth-connect");
    disc_number("idle_ms", "Keyboard idle disconnect", 0, 600000, 1000, "ms", "mdi:timer-off-outline");
    disc_number("connect_attempts", "Connect attempts", 1, 30, 1, "x", "mdi:repeat");
    disc_number("boot_delay_s", "Boot delay", 5, 600, 1, "s", "mdi:timer-outline");
    disc_number("online_delay_s", "Delay after console online", 0, 300, 1, "s", "mdi:timer-outline");
    disc_number("boot_timeout_s", "Boot timeout", 30, 900, 5, "s", "mdi:timer-alert-outline");
    disc_number("jb_port", "Jailbreak check port", 0, 65535, 1, "", "mdi:lock-open-variant-outline");

    disc_text_setting("controller_mac", "Controller address", 17, "^$|^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$", "mdi:controller");
    disc_text_setting("console_mac", "Console address", 17, "^$|^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$", "mdi:bluetooth");
    disc_text_setting("ps5_ip", "Console IP", 15, NULL, "mdi:ip-network");

    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ value_json.status }}\",\"icon\":\"mdi:information-outline\"", s_base);
    disc("sensor", "status", "Status", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ value_json.last_error }}\",\"icon\":\"mdi:alert-circle-outline\","
             "\"entity_category\":\"diagnostic\"", s_base);
    disc("sensor", "last_error", "Last error", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ value_json.last_wake }}\",\"icon\":\"mdi:power\","
             "\"entity_category\":\"diagnostic\"", s_base);
    disc("sensor", "last_wake", "Last wake result", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ value_json.wifi.rssi }}\",\"unit_of_measurement\":\"dBm\","
             "\"device_class\":\"signal_strength\",\"state_class\":\"measurement\",\"entity_category\":\"diagnostic\"", s_base);
    disc("sensor", "rssi", "Wi-Fi signal", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ 'ON' if value_json.keyboard.connected else 'OFF' }}\","
             "\"device_class\":\"connectivity\",\"icon\":\"mdi:keyboard\"", s_base);
    disc("binary_sensor", "keyboard_connected", "Keyboard connected", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ 'ON' if value_json.ps5_online else 'OFF' }}\","
             "\"device_class\":\"connectivity\",\"icon\":\"mdi:sony-playstation\"", s_base);
    disc("binary_sensor", "console_online", "Console online", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ value_json.console }}\","
             "\"device_class\":\"enum\",\"options\":[\"on\",\"standby\",\"off\",\"unknown\"],\"icon\":\"mdi:sony-playstation\"", s_base);
    disc("sensor", "console", "Console", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ 'ON' if value_json.jailbroken else 'OFF' }}\","
             "\"icon\":\"mdi:lock-open-variant\"", s_base);
    disc("binary_sensor", "jailbroken", "Jailbroken", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ value_json.info }}\",\"icon\":\"mdi:information-outline\","
             "\"entity_category\":\"diagnostic\"", s_base);
    disc("sensor", "info", "Last info", x);
    snprintf(x, sizeof(x), "\"state_topic\":\"%s/state\",\"value_template\":\"{{ value_json.activity }}\",\"icon\":\"mdi:progress-clock\"", s_base);
    disc("sensor", "activity", "Activity", x);
    ESP_LOGI(TAG, "discovery published");
}

static void publish_state(void)
{
    char topic[64];
    app_status_json(s_buf, BUF_LEN);
    snprintf(topic, sizeof(topic), "%s/state", s_base);
    pub(topic, s_buf, true);
    settings_json(s_buf, BUF_LEN);
    snprintf(topic, sizeof(topic), "%s/settings", s_base);
    pub(topic, s_buf, true);

    const char *sel = app_selected_macro();
    char *m = sel[0] ? macro_load(sel) : NULL;
    snprintf(topic, sizeof(topic), "%s/macro_steps", s_base);
    if (!m) pub(topic, "", true);
    else if (strlen(m) <= 255) pub(topic, m, true);
    else pub(topic, "(longer than 255 characters - edit it in the web UI)", true);
    free(m);

    /* macro list changed: refresh select options */
    char names[512];
    macro_list(names, sizeof(names));
    if (strcmp(names, s_macros_published) != 0) disc_macros();
}

/* --------------------------------------------------------------- commands */

static void handle(const char *topic, const char *payload)
{
    char err[96] = "";
    size_t bl = strlen(s_base);
    if (strncmp(topic, s_base, bl) != 0) {
        /* Home Assistant birth message */
        char birth[48];
        snprintf(birth, sizeof(birth), "%s/status", g_cfg.mqtt_prefix);
        if (strcmp(topic, birth) == 0 && strcmp(payload, "online") == 0) ha_mqtt_publish_discovery();
        return;
    }
    const char *t = topic + bl;
    static kb_cmd_t cmd;

    if (!strcmp(t, "/cmd/wake")) {
        if (!wake_now(false, err, sizeof(err))) app_set_error(err);
    } else if (!strcmp(t, "/cmd/start")) {
        if (!remote_start(NULL, false, err, sizeof(err))) app_set_error(err);
    } else if (!strcmp(t, "/cmd/run") || !strcmp(t, "/cmd/run_macro")) {
        const char *name = !strcmp(t, "/cmd/run") ? payload : app_selected_macro();
        if (!name[0]) { app_set_error("no macro given"); return; }
        static char run[SEQ_MAX_LEN];
        int b = macro_begin(name, run, sizeof(run), err, sizeof(err));
        if (b < 0) { app_set_error(err); return; }
        if (b > 0) return;   /* waking, or skipped */
        kb_cmd_defaults(&cmd);
        strlcpy(cmd.seq, run, sizeof(cmd.seq));
        if (strncmp(run, "macro:", 6) != 0) snprintf(cmd.label, sizeof(cmd.label), "%.15s (jailbroken steps)", name);
        if (!kb_enqueue(&cmd, err, sizeof(err))) app_set_error(err);
    } else if (!strcmp(t, "/cmd/key")) {
        kb_cmd_defaults(&cmd);
        strlcpy(cmd.seq, payload, sizeof(cmd.seq));
        if (!kb_enqueue(&cmd, err, sizeof(err))) app_set_error(err);
        else kb_record_key(payload);
    } else if (!strcmp(t, "/cmd/payload")) {
        if (!payload_start(payload, err, sizeof(err))) app_set_error(err);
    } else if (!strcmp(t, "/cmd/quick_start")) {
        if (quick_start(atoi(payload), err, sizeof(err)) < 0) app_set_error(err);
    } else if (!strcmp(t, "/cmd/start_payload")) {
        if (!s_sel_ref[0]) app_set_error("select a payload first");
        else if (!payload_start(s_sel_ref, err, sizeof(err))) app_set_error(err);
    } else if (!strcmp(t, "/set/selected_payload")) {
        options_t o = {.option = payload};
        payload_each(0, payload_option, &o);
        free(o.json);
        if (!o.have || strcmp(s_sel_option, payload) != 0) app_set_error("unknown payload");
        publish_selected_payload();
    } else if (!strcmp(t, "/cmd/disconnect")) {
        kb_disconnect();
    } else if (!strcmp(t, "/cmd/pair")) {
        kb_pair_start();
    } else if (!strcmp(t, "/cmd/reboot")) {
        restart_later(500);
    } else if (!strcmp(t, "/set/selected_macro")) {
        char *m = macro_load(payload);
        if (!m) { app_set_error("unknown macro"); return; }
        free(m);
        app_set_selected_macro(payload);
    } else if (!strcmp(t, "/set/macro_steps")) {
        const char *sel = app_selected_macro();
        if (!sel[0]) { app_set_error("select a macro first"); return; }
        if (!kb_validate(payload, err, sizeof(err))) { app_set_error(err); app_notify(); return; }
        if (!macro_save(sel, payload)) app_set_error("could not save macro");
        else app_set_error("");
    } else if (!strncmp(t, "/set/", 5)) {
        const char *key = t + 5;
        if (!strncmp(key, "mqtt_", 5) || !strcmp(key, "ui_pass")) return;   /* not settable over MQTT */
        settings_t before = g_cfg;
        if (!settings_set(key, payload, err, sizeof(err))) { app_set_error(err); app_notify(); return; }
        if (!settings_save()) { g_cfg = before; app_set_error("could not save settings"); app_notify(); return; }
        app_set_error("");
        app_notify();
    }
}

static void on_mqtt(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t ev = data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED: {
        s_connected = true;
        ESP_LOGI(TAG, "MQTT connected");
        char topic[64];
        snprintf(topic, sizeof(topic), "%s/cmd/#", s_base);
        esp_mqtt_client_subscribe(s_client, topic, 0);
        snprintf(topic, sizeof(topic), "%s/set/#", s_base);
        esp_mqtt_client_subscribe(s_client, topic, 0);
        snprintf(topic, sizeof(topic), "%s/status", g_cfg.mqtt_prefix);
        esp_mqtt_client_subscribe(s_client, topic, 0);
        xEventGroupSetBits(s_ev, BIT_DISCOVERY | BIT_STATE);
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        break;
    case MQTT_EVENT_DATA: {
        if (ev->current_data_offset != 0 || ev->total_data_len != ev->data_len) break;   /* ignore fragments */
        char topic[96], payload[SEQ_MAX_LEN];
        int tl = ev->topic_len < (int)sizeof(topic) - 1 ? ev->topic_len : (int)sizeof(topic) - 1;
        int pl = ev->data_len < (int)sizeof(payload) - 1 ? ev->data_len : (int)sizeof(payload) - 1;
        memcpy(topic, ev->topic, tl);
        topic[tl] = 0;
        memcpy(payload, ev->data, pl);
        payload[pl] = 0;
        /* a retained command would run again on every reconnect */
        if (ev->retain && strstr(topic, "/cmd/")) {
            ESP_LOGW(TAG, "ignoring retained command on %s", topic);
            break;
        }
        handle(topic, payload);
        break;
    }
    default:
        break;
    }
}

static void client_start(void)
{
    if (!g_cfg.mqtt_uri[0]) {
        ESP_LOGI(TAG, "MQTT not configured");
        return;
    }
    strlcpy(s_uri, g_cfg.mqtt_uri, sizeof(s_uri));
    strlcpy(s_user, g_cfg.mqtt_user, sizeof(s_user));
    strlcpy(s_pass, g_cfg.mqtt_pass, sizeof(s_pass));
    snprintf(s_will, sizeof(s_will), "%s/availability", s_base);
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = s_uri,
        .credentials.client_id = s_node,
        .credentials.username = s_user[0] ? s_user : NULL,
        .credentials.authentication.password = s_pass[0] ? s_pass : NULL,
        .session.last_will = {.topic = s_will, .msg = "offline", .qos = 1, .retain = 1},
        .session.keepalive = 30,
        .buffer.size = 2048,
        .buffer.out_size = 2048,
        .task.stack_size = 6144,
    };
    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) { ESP_LOGE(TAG, "MQTT init failed"); return; }
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, on_mqtt, NULL);
    esp_mqtt_client_start(s_client);
}

static void client_stop(void)
{
    if (!s_client) return;
    if (s_connected) pub(s_will, "offline", true);
    esp_mqtt_client_stop(s_client);
    esp_mqtt_client_destroy(s_client);
    s_client = NULL;
    s_connected = false;
}

static void ha_task(void *arg)
{
    client_start();
    for (;;) {
        EventBits_t b = xEventGroupWaitBits(s_ev, BIT_DISCOVERY | BIT_STATE | BIT_RESTART, pdTRUE, pdFALSE, portMAX_DELAY);
        if (b & BIT_RESTART) {
            client_stop();
            client_start();
            continue;
        }
        if (!s_connected) continue;
        if (b & BIT_DISCOVERY) {
            pub(s_will, "online", true);
            publish_discovery();
        }
        if (b & (BIT_STATE | BIT_DISCOVERY)) publish_state();
    }
}

void ha_mqtt_start(void)
{
    if (s_ev) return;
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_node, sizeof(s_node), "ps5remote_%02x%02x%02x", mac[3], mac[4], mac[5]);
    snprintf(s_base, sizeof(s_base), "ps5remote/%02x%02x%02x", mac[3], mac[4], mac[5]);
    s_buf = malloc(BUF_LEN);
    s_ev = xEventGroupCreate();
    xTaskCreate(ha_task, "ha_mqtt", 6144, NULL, 4, NULL);
}
