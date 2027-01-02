/*
 * PS5 Remote - shared declarations
 *
 * One original ESP32 that
 *   1. wakes a PlayStation from fully off by briefly posing as its paired controller, and
 *   2. acts as a Bluetooth Classic keyboard to navigate the system menu (macros).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FW_NAME     "ps5-remote"
#define FW_VERSION  "1.3.1"

#define MACRO_NAME_MAX   15     /* NVS key limit */
#define SEQ_MAX_LEN      1024
#define MAC_STR_LEN      18
#define IP_STR_LEN       16

/* ---------------------------------------------------------------- settings */

typedef struct {
    /* wake */
    char     controller_mac[MAC_STR_LEN];   /* paired controller's Bluetooth address (spoofed for wake) */
    char     console_mac[MAC_STR_LEN];      /* console Bluetooth address; empty = paired keyboard host */
    /* remote start routine */
    char     ps5_ip[IP_STR_LEN];            /* optional: wait for ping instead of a fixed boot delay */
    char     start_macro[MACRO_NAME_MAX + 1];
    uint16_t boot_delay_s;                  /* used when ps5_ip is empty */
    uint16_t online_delay_s;                /* wait after the console is on */
    uint16_t jb_port;                       /* TCP port open while jailbroken (0 = no check) */
    uint16_t boot_timeout_s;                /* give up waiting for the console */
    /* keyboard timing */
    uint16_t press_ms;
    uint16_t gap_ms;
    uint16_t conn_delay_ms;                 /* wait after the keyboard has connected, before the first key */
    uint32_t idle_ms;                       /* disconnect after this idle time, 0 = stay connected */
    uint16_t timing_scale;                  /* percent, scales wait: steps in macros */
    uint8_t  connect_attempts;
    /* device */
    char     hostname[32];
    char     bt_name[32];
    /* fixed IPv4 address in the Wi-Fi network; sta_ip empty = DHCP. Set together, see settings_set_address() */
    char     sta_ip[IP_STR_LEN];
    char     sta_mask[IP_STR_LEN];
    char     sta_gw[IP_STR_LEN];            /* optional */
    char     sta_dns[IP_STR_LEN];           /* optional, empty = gateway */
    /* MQTT / Home Assistant */
    char     mqtt_uri[96];
    char     mqtt_user[48];
    char     mqtt_pass[64];
    char     ui_pass[33];                  /* web UI / HTTP API password (empty = no login) */
    char     mqtt_prefix[32];               /* Home Assistant discovery prefix */
    uint8_t  update_mode;                   /* UPDATE_OFF, UPDATE_NOTIFY or UPDATE_AUTO */
} settings_t;

extern settings_t g_cfg;

void settings_load(void);
bool settings_save(void);
/* set one field by key from a string; validates. Does not save. */
bool settings_set(const char *key, const char *value, char *err, size_t errlen);
/* The device's own IPv4 address: checks the four values together. ip "" = DHCP, mask "" = 255.255.255.0. Does not save. */
bool settings_set_address(const char *ip, const char *mask, const char *gw, const char *dns, char *err, size_t errlen);
bool settings_save_address(void);            /* stores only these four values */
/* JSON object with all settings (secrets replaced by "has_..." flags) */
int  settings_json(char *buf, size_t len);
bool settings_get_str(const char *key, char *out, size_t len);
bool parse_mac(const char *s, uint8_t out[6]);
bool macro_name_valid(const char *n);

/* ------------------------------------------------------------------ status */

void app_set_status(const char *status);
void app_set_error(const char *err);         /* "" clears */
const char *app_status(void);
const char *app_last_error(void);
const char *app_last_wake(void);
void app_set_last_wake(const char *result);
void app_notify(void);                       /* state changed: push to MQTT */
char *app_status_json(void);                  /* caller frees; NULL = out of memory */
void app_set_selected_macro(const char *name);
const char *app_selected_macro(void);

/* ------------------------------------------------------------------- wake */

typedef enum { WAKE_ONLY = 1, WAKE_THEN_MACRO = 2 } wake_action_t;

/* store a wake request in RTC memory and restart; the wake runs on the next boot */
bool wake_request(wake_action_t action, const char *macro, char *err, size_t errlen);
/* called early in app_main: performs a pending wake. Returns true and fills
   macro (may be "") when a remote-start routine should follow. */
bool wake_boot_handler(char *macro, size_t macro_len, bool *then_macro);

/* --------------------------------------------------------------- keyboard */

typedef struct {
    char     seq[SEQ_MAX_LEN];
    uint16_t press_ms;
    uint16_t gap_ms;
    int32_t  idle_ms;      /* <0: setting, 0: stay connected */
    uint8_t  attempts;     /* 0: setting */
    bool     connect_only;
    char     label[64];          /* shown in the activity line; empty = derived from seq */
    uint32_t payload_wait_ms;    /* how long a payload: step waits for the Payload Manager */
} kb_cmd_t;

void kb_init(void);
bool kb_enqueue(const kb_cmd_t *cmd, char *err, size_t errlen);
void kb_cmd_defaults(kb_cmd_t *cmd);
bool kb_validate(const char *seq, char *err, size_t errlen);
/* seq is to be stored as macro name; get returns a malloc'ed copy of the macros it uses, or NULL */
typedef char *(*macro_get_t)(const char *name, const void *arg);
bool kb_validate_macro(const char *name, const char *seq, macro_get_t get, const void *arg, char *err, size_t errlen);
void kb_pair_start(void);
void kb_unpair(void);
void kb_disconnect(void);
bool kb_connected(void);
bool kb_paired(const uint8_t **host);
bool kb_busy(void);
bool kb_pairing(void);
int  kb_queue_len(void);
uint32_t kb_sequences_done(void);
const char *kb_protocol(void);
void kb_record_start(void);
/* stops recording; returns recorded sequence (static buffer) */
const char *kb_record_stop(void);
bool kb_recording(void);
void kb_record_key(const char *token);

/* ------------------------------------------------------------------ macros */

#define MACRO_NS       "macros"
#define MACRO_PREV_NS  "macro_prev"          /* last version of each macro before a save or delete */

char *macro_load(const char *name);          /* malloc'ed, caller frees */
bool macro_save(const char *name, const char *seq);
bool macro_delete(const char *name);
char *macro_list(void);                      /* all names, comma separated; caller frees. NULL = could not be read */
char *macro_load_previous(const char *name);     /* last version before a save/delete, or NULL */
char *macro_list_previous(void);
bool name_in_list(const char *name, const char *list);   /* list: comma separated */
/* could seq be stored as macro name, and do the macros that use it still run? */
bool macro_check(const char *name, const char *seq, char *err, size_t errlen);
/* saves seq as macro to, changes macros, quick starts and the start macro from from to to, then deletes from */
bool macro_rename(const char *from, const char *to, const char *seq, char *err, size_t errlen);
/* Only for restore.c: without keeping the version before, without a notification. previous = store as that version */
bool macro_store(const char *name, const char *seq, bool previous);
bool macro_erase(const char *name);
void kb_forget_all(void);                        /* remove every Bluetooth bond and the paired host */
void factory_reset(bool keep_wifi);              /* erases settings, macros, pairing (and Wi-Fi), restarts */

/* --------------------------------------------------------------- payloads */

/* Payloads installed in the Payload Manager on the console. ref = catalog id or slot key. */
#define PAYLOAD_REF_MAX  127
#define PAYLOAD_SHOW     0x01   /* button on the Control page and in Home Assistant */
#define PAYLOAD_UPDATE   0x02   /* let the Payload Manager update it before every start */
#define PAYLOAD_HIDDEN   0x04   /* removed from the list by the user, still installed on the console */
#define PAYLOAD_MANUAL   0x08   /* added by id, not reported by the console */
#define PAYLOAD_WAIT_MACRO_MS   90000   /* in a macro the jailbreak may still be running */
#define PAYLOAD_WAIT_DIRECT_MS  8000

bool payload_ref_valid(const char *ref);
void payload_init(void);
int  payload_fetch(bool automatic, char *err, size_t errlen);    /* reads the list from the console; count or -1 */
void payload_auto_refresh(bool console_on);      /* called by the presence task */
char *payload_list_json(void);                   /* stored list; caller frees with cJSON_free */
/* calls cb for every entry with this flag, or for all entries (flag 0) that are not hidden */
void payload_each(unsigned flag, void (*cb)(const char *ref, const char *name, void *arg), void *arg);
char *name_clean(const char *src);               /* copy without control characters, quotes and backslashes, max 39 bytes */
/* change (or add) a list entry; show/update: 0, 1 or -1 = leave as it is */
bool payload_set(const char *ref, const char *name, int show, int update, char *err, size_t errlen);
struct cJSON;
bool payload_restore(const struct cJSON *arr, char *err, size_t errlen);   /* "payloads" of a backup */
bool payload_remove(const char *ref, char *err, size_t errlen);
bool payload_running_manager(void);              /* does the Payload Manager answer? */
bool payload_start(const char *ref, char *err, size_t errlen);   /* queue one payload */
/* waits for the Payload Manager, updates if chosen, starts it. Blocks; used by the keyboard task. */
bool payload_run(const char *ref, uint32_t wait_ms, char *err, size_t errlen);

/* ------------------------------------------------------------ quick starts */

/* A name, a macro and the payloads that are started after it. ids 1..QUICK_MAX */
#define QUICK_MAX  8

void quick_init(void);
char *quick_json(void);                          /* caller frees with cJSON_free */
bool quick_name(int id, char *name, size_t len);         /* false if there is no such quick start */
/* id 0 = add one; refs = payload ids, comma separated */
bool quick_set(int id, const char *name, const char *macro, const char *refs, char *err, size_t errlen);
bool quick_rename_macro(const char *from, const char *to, char *err, size_t errlen);
bool quick_restore(const struct cJSON *o, char *err, size_t errlen);      /* one of a backup: overwrites the one with this name */
/* all of a backup instead of the stored ones; returns how many, or -1 and changes nothing. write = false only checks */
int  quick_replace(const struct cJSON *arr, bool write, char *err, size_t errlen);
bool quick_remove(int id, char *err, size_t errlen);
/* 1 = the console is being turned on first, 0 = queued, -1 = error */
int  quick_start(int id, char *err, size_t errlen);
int  quick_pending(const char *macro);           /* quick start with payloads whose macro waits for the console, or 0 */
void quick_pending_clear(void);
bool quick_enqueue(int id, const char *first, char *err, size_t errlen);   /* the steps in first, then the payloads */

/* ---------------------------------------------------------------- restore */

typedef enum {
    RESTORE_OK,
    RESTORE_CHECK,          /* restored, but an old macro could not be deleted: see warnings */
    RESTORE_UNCHANGED,      /* failed, everything is as it was: see err */
    RESTORE_BROKEN,         /* failed, and not everything could be put back: see err */
} restore_t;

/* Replaces all macros and quick starts by those of a backup (NULL = not in it) */
restore_t restore_replace(const struct cJSON *macros, const struct cJSON *quick, int *quicks, struct cJSON *warnings, char *err, size_t errlen);
/* Does the macro of every restored quick start exist? If not, or if that could not be checked: false and a text in warnings */
bool restore_check_quick(const struct cJSON *quick, struct cJSON *warnings);

/* ---------------------------------------------------------------- network */

void net_init(void);
bool net_connected(void);
bool net_ap_mode(void);
const char *net_ip(void);
int  net_rssi(void);
void net_ssid(char *out, size_t len);        /* station SSID, or the setup AP's in setup mode */
bool net_ping(const char *ip, int count, int timeout_ms);
int  ps5_online(void);                       /* -1 unknown/not configured, 0 off, 1 on */
typedef enum { CONSOLE_UNKNOWN = -1, CONSOLE_OFF = 0, CONSOLE_STANDBY = 1, CONSOLE_ON = 2 } console_state_t;
int  console_state(void);                    /* cached by the presence task */
int  console_jailbroken(void);               /* cached: -1 unknown, 0 no, 1 yes */
int  net_console_query(void);                /* live: discovery protocol, ping fallback */
bool net_tcp_open(const char *ip, uint16_t port, int timeout_ms);
const char *console_state_str(int s);
const char *net_set_wifi(const char *ssid, const char *pass);   /* NULL = ok, else error text */
bool net_wait_connected_ms(uint32_t ms);
void net_wait_connected(void);

/* ------------------------------------------------------- firmware updates */

enum { UPDATE_OFF = 0, UPDATE_NOTIFY = 1, UPDATE_AUTO = 2 };   /* setting update_mode */

bool update_boot_handler(void);              /* true: this boot only installs an update, without Bluetooth and MQTT */
void update_start(void);                     /* starts that, or reports the result of the last one */
bool update_running(void);
void update_tick(void);                      /* called by the presence task */
bool update_check(char *err, size_t errlen);     /* look for a new release in the background */
bool update_install(char *err, size_t errlen);   /* restarts and installs the latest release */
int  update_json(char *buf, size_t len);

/* -------------------------------------------------------------------- web */

void web_start(void);

/* ------------------------------------------------------- Home Assistant MQTT */

void ha_mqtt_start(void);
void ha_mqtt_restart(void);
void ha_mqtt_publish_state(void);
void ha_mqtt_publish_discovery(void);
bool ha_mqtt_connected(void);

/* ------------------------------------------------------------------ helpers */

void json_escape(const char *src, char *dst, size_t n);
void bda_to_str(const uint8_t *b, char *out, size_t n);
void restart_later(uint32_t ms);
bool remote_start(const char *macro, bool force, char *err, size_t errlen);
#define OPT_WAKE    0x01   /* "wake":   turn the console on first */
#define OPT_SKIPJB  0x02   /* "skipjb": skip the macro if already jailbroken */
#define OPT_IFJB    0x04   /* "ifjb:<macro>": run that macro instead if already jailbroken */
/* leading option steps of a sequence; ifjb (may be NULL) receives the ifjb macro name */
unsigned seq_options(const char *seq, char *ifjb, size_t ifjblen);
int jailbreak_check(void);                /* live: -1 unknown, 0 no, 1 yes */
void app_set_info(const char *msg);
/* one-line progress shown in the web UI and Home Assistant */
void app_set_activity(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_init(void);
size_t log_read(uint32_t since, char *out, size_t outlen, uint32_t *next);
void log_clear(void);
/* Call before running a stored macro. Returns 1 if a wake was started (the macro
   runs after boot), 2 if the macro was skipped (already jailbroken), 0 if something
   should run now - the sequence to enqueue is in run ("macro:<name>", or the
   steps for an already jailbroken console), -1 on error (err filled). */
int macro_begin(const char *name, char *run, size_t runlen, char *err, size_t errlen);
bool seq_starts_payload(const char *seq, const char *ref);   /* does the sequence (or a macro in it) start it already? */
/* steps after the "jailbroken:" marker; returns false if the macro has no marker */
bool seq_jb_branch(const char *seq, char *out, size_t outlen);
bool wake_now(bool force, char *err, size_t errlen);
