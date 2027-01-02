/*
 * Starts payloads through the Payload Manager that runs on the console
 * (https://github.com/itsPLK/ps5-payload-manager, port 8084).
 *
 * update and launch use its documented Payload API (/api/v1, since 0.6.5). The list of
 * installed payloads (/list_payloads) and the autoload state (/autoload_status) are what
 * its own web UI uses; they are not part of that API and may change.
 *
 * A payload is identified by its catalog id ("shadowmountplus"), which stays the same
 * across versions, or by its slot key ("local/mytool") if it was uploaded or copied from USB.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "cJSON.h"

#include "app.h"

static const char *TAG = "payload";

#define PM_PORT             8084
#define PM_CONNECT_MS       2000
#define PM_BODY_MAX         16384
#define PM_ITEM_MAX         12288   /* one entry of /list_payloads */
#define AUTOLOAD_MAX_S      180     /* give up waiting for the Payload Manager's autoload */
#define AUTO_FIRST_S        120     /* first automatic read after the Payload Manager has appeared: its own
                                       web UI is to read the list first, which hands over old favorites once */
#define AUTO_EVERY_S        900
#define NVS_NS              "payloads"
#define NVS_KEY             "list"
#define LIST_MAX_BYTES      3500    /* the settings storage is small (24 KB for everything) */
#define NAME_MAX_LEN        39      /* fits kb_cmd_t.label */

/* ------------------------------------------------------------------ stored list */

/* One line per payload: ref \t name \t flags. NVS reads are atomic; changes take s_lock,
   they come from the web server and from the automatic refresh. */

static SemaphoreHandle_t s_lock;

void payload_init(void) { s_lock = xSemaphoreCreateMutex(); }
static void lock(void) { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

typedef struct {
    char    *ref;
    char    *slot;      /* only while loading from the console */
    char    *name;
    unsigned flags;
} item_t;

typedef struct {
    item_t *v;
    size_t  n;
} list_t;

bool payload_ref_valid(const char *ref)
{
    size_t n = ref ? strlen(ref) : 0;
    if (n == 0 || n > PAYLOAD_REF_MAX) return false;
    for (const char *p = ref; *p; p++) {
        if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || strchr("._-/@", *p))) return false;
    }
    return isalnum((unsigned char)ref[0]);
}

static void list_free(list_t *l)
{
    for (size_t i = 0; i < l->n; i++) { free(l->v[i].ref); free(l->v[i].slot); free(l->v[i].name); }
    free(l->v);
    l->v = NULL;
    l->n = 0;
}

static item_t *list_find(const list_t *l, const char *ref)
{
    for (size_t i = 0; i < l->n; i++) if (strcmp(l->v[i].ref, ref) == 0) return &l->v[i];
    return NULL;
}

/* "ProsperoSunshine_v1.0.elf" -> "ProsperoSunshine": the version in the name would be wrong
   after an update. Same rule as the Payload Manager uses for its slot keys. */
static void strip_version(char *file)
{
    char *dot = strrchr(file, '.');
    if (dot && (!strcasecmp(dot, ".elf") || !strcasecmp(dot, ".bin"))) *dot = 0;
    for (char *p = file; *p; p++) {
        if (p == file || !strchr("_-. ", *p)) continue;
        const char *next = p + 1;
        if (*next == 'v' || *next == 'V') next++;
        if (isdigit((unsigned char)*next)) { *p = 0; return; }
    }
}

/* printable copy without separators and quotes, cut between UTF-8 characters */
char *name_clean(const char *src)
{
    char out[NAME_MAX_LEN + 1];
    size_t o = 0;
    for (; *src && o < NAME_MAX_LEN; src++) {
        unsigned char c = (unsigned char)*src;
        if (c < 0x20 || c == 0x7F || c == '"' || c == '\\') continue;
        out[o++] = (char)c;
    }
    if (*src) {
        while (o && ((unsigned char)out[o - 1] & 0xC0) == 0x80) o--;
        if (o && (unsigned char)out[o - 1] >= 0xC0) o--;
    }
    while (o && out[o - 1] == ' ') o--;
    out[o] = 0;
    return strdup(out);
}

static bool list_add(list_t *l, const char *ref, const char *slot, const char *name, unsigned flags)
{
    item_t *v = realloc(l->v, (l->n + 1) * sizeof(item_t));
    if (!v) return false;
    l->v = v;
    item_t it = {.ref = strdup(ref), .slot = slot ? strdup(slot) : NULL, .name = name_clean(name), .flags = flags};
    if (it.name && !it.name[0]) { free(it.name); it.name = strdup(ref); }
    if (!it.ref || !it.name || (slot && !it.slot)) { free(it.ref); free(it.slot); free(it.name); return false; }
    l->v[l->n++] = it;
    return true;
}

/* false if it could not be read completely: then it must not be written back */
static bool list_load(list_t *l)
{
    l->v = NULL;
    l->n = 0;
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (e != ESP_OK) return e == ESP_ERR_NVS_NOT_FOUND;
    size_t len = 0;
    char *buf = NULL;
    e = nvs_get_blob(h, NVS_KEY, NULL, &len);
    if (e == ESP_OK) e = (buf = malloc(len + 1)) ? nvs_get_blob(h, NVS_KEY, buf, &len) : ESP_ERR_NO_MEM;
    nvs_close(h);
    if (e != ESP_OK) { free(buf); return e == ESP_ERR_NVS_NOT_FOUND; }
    buf[len] = 0;
    bool ok = true;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *name = strchr(line, '\t'), *flags = name ? strchr(name + 1, '\t') : NULL;
        if (!flags) continue;
        *name++ = 0;
        *flags++ = 0;
        if (payload_ref_valid(line) && !list_add(l, line, NULL, name, (unsigned)strtoul(flags, NULL, 10))) ok = false;
    }
    free(buf);
    return ok;
}

/* is this what is stored already? */
static bool list_same(nvs_handle_t h, const char *buf, size_t len)
{
    size_t n = 0;
    if (nvs_get_blob(h, NVS_KEY, NULL, &n) != ESP_OK || n != len) return false;
    char *old = malloc(n);
    bool same = old && nvs_get_blob(h, NVS_KEY, old, &n) == ESP_OK && memcmp(old, buf, len) == 0;
    free(old);
    return same;
}

/* Payloads with flags go first if the storage limit cuts the list; dropped = entries left out.
   An unchanged list is not written again (flash wear) and not published again. */
static bool list_save(const list_t *l, size_t *dropped)
{
    char *buf = malloc(LIST_MAX_BYTES + 1);
    if (!buf) return false;
    size_t o = 0, lost = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < l->n; i++) {
            const item_t *it = &l->v[i];
            if ((it->flags != 0) != (pass == 0)) continue;
            int n = snprintf(buf + o, LIST_MAX_BYTES + 1 - o, "%s\t%s\t%u\n", it->ref, it->name, it->flags);
            if (n < 0 || (size_t)n > LIST_MAX_BYTES - o) { lost++; continue; }
            o += (size_t)n;
        }
    }
    if (dropped) *dropped = lost;
    bool ok = false, changed = false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        changed = !o || !list_same(h, buf, o);
        esp_err_t e = !changed ? ESP_OK : o ? nvs_set_blob(h, NVS_KEY, buf, o) : nvs_erase_key(h, NVS_KEY);
        if (!o && e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
        ok = e == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
        if (!ok) ESP_LOGE(TAG, "could not store the payload list: %s", esp_err_to_name(e));
    }
    free(buf);
    if (ok && changed) ha_mqtt_publish_discovery();
    return ok;
}

char *payload_list_json(void)
{
    list_t l;
    if (!list_load(&l)) { list_free(&l); return NULL; }
    cJSON *root = cJSON_CreateObject(), *arr = cJSON_AddArrayToObject(root, "payloads");
    for (size_t i = 0; i < l.n; i++) {
        if (l.v[i].flags & PAYLOAD_HIDDEN) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ref", l.v[i].ref);
        cJSON_AddStringToObject(o, "name", l.v[i].name);
        cJSON_AddBoolToObject(o, "show", l.v[i].flags & PAYLOAD_SHOW);
        cJSON_AddBoolToObject(o, "update", l.v[i].flags & PAYLOAD_UPDATE);
        if (l.v[i].flags & PAYLOAD_MANUAL) cJSON_AddTrueToObject(o, "manual");
        cJSON_AddItemToArray(arr, o);
    }
    list_free(&l);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

void payload_each(unsigned flag, void (*cb)(const char *ref, const char *name, void *arg), void *arg)
{
    list_t l;
    list_load(&l);
    for (size_t i = 0; i < l.n; i++) if (flag ? l.v[i].flags & flag : !(l.v[i].flags & PAYLOAD_HIDDEN)) cb(l.v[i].ref, l.v[i].name, arg);
    list_free(&l);
}

/* name to show and stored flags; the ref itself if it is not in the list */
static unsigned payload_info(const char *ref, char *name, size_t n)
{
    list_t l;
    list_load(&l);
    const item_t *it = list_find(&l, ref);
    unsigned flags = it ? it->flags : 0;
    strlcpy(name, it ? it->name : ref, n);
    list_free(&l);
    return flags;
}

bool payload_set(const char *ref, const char *name, int show, int update, char *err, size_t errlen)
{
    if (!payload_ref_valid(ref)) { snprintf(err, errlen, "payload id: a-z 0-9 . _ - (max %d characters)", PAYLOAD_REF_MAX); return false; }
    list_t l;
    lock();
    bool loaded = list_load(&l), added = false;
    item_t *it = list_find(&l, ref);
    if (!it && (added = list_add(&l, ref, NULL, name && name[0] ? name : ref, PAYLOAD_MANUAL))) it = &l.v[l.n - 1];
    size_t dropped = 0;
    bool ok = false;
    if (it && loaded) {
        it->flags &= ~PAYLOAD_HIDDEN;
        if (show >= 0) it->flags = (it->flags & ~PAYLOAD_SHOW) | (show ? PAYLOAD_SHOW : 0);
        if (update >= 0) it->flags = (it->flags & ~PAYLOAD_UPDATE) | (update ? PAYLOAD_UPDATE : 0);
        ok = list_save(&l, &dropped);
    }
    unlock();
    list_free(&l);
    if (ok && added && dropped) { snprintf(err, errlen, "the payload list is full"); return false; }
    if (!ok) snprintf(err, errlen, "could not save (storage full?)");
    return ok;
}

bool payload_remove(const char *ref, char *err, size_t errlen)
{
    list_t l, keep = {0};
    lock();
    bool loaded = list_load(&l), found = list_find(&l, ref) != NULL, ok = found && loaded;
    for (size_t i = 0; ok && i < l.n; i++) {
        bool gone = strcmp(l.v[i].ref, ref) == 0;
        if (gone && (l.v[i].flags & PAYLOAD_MANUAL)) continue;
        /* installed on the console: only hidden, or the next refresh would bring it back */
        ok = list_add(&keep, l.v[i].ref, NULL, l.v[i].name, gone ? PAYLOAD_HIDDEN : l.v[i].flags);
    }
    ok = ok && list_save(&keep, NULL);
    unlock();
    list_free(&l);
    list_free(&keep);
    if (!ok) snprintf(err, errlen, found || !loaded ? "could not save the payload list" : "unknown payload");
    return ok;
}

/* Adds the entries of a backup to the list, in one write. */
bool payload_restore(const cJSON *arr, char *err, size_t errlen)
{
    list_t l;
    lock();
    bool ok = list_load(&l);
    const cJSON *o;
    cJSON_ArrayForEach(o, arr) {
        const cJSON *ref = cJSON_GetObjectItemCaseSensitive(o, "ref"), *name = cJSON_GetObjectItemCaseSensitive(o, "name");
        if (!ok || !cJSON_IsString(ref) || !payload_ref_valid(ref->valuestring)) continue;
        item_t *it = list_find(&l, ref->valuestring);
        if (!it) {
            ok = list_add(&l, ref->valuestring, NULL, cJSON_IsString(name) ? name->valuestring : ref->valuestring,
                          cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "manual")) ? PAYLOAD_MANUAL : 0);
            if (!ok) break;
            it = &l.v[l.n - 1];
        }
        it->flags = (it->flags & PAYLOAD_MANUAL) | (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "show")) ? PAYLOAD_SHOW : 0) |
                    (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "update")) ? PAYLOAD_UPDATE : 0);
    }
    size_t dropped = 0;
    ok = ok && (!l.n || list_save(&l, &dropped));
    unlock();
    list_free(&l);
    if (!ok) snprintf(err, errlen, "payload list: could not save (storage full?)");
    else if (dropped) { snprintf(err, errlen, "payload list: full, %u left out", (unsigned)dropped); ok = false; }
    return ok;
}

/* ------------------------------------------------------------------ HTTP client */

typedef bool (*body_cb_t)(void *ctx, const char *data, size_t len);     /* false = stop reading */

#define PM_UNREACHABLE   0      /* nothing listens there */
#define PM_NO_ANSWER    -1      /* connected, but no complete answer in time */

static int pm_connect(void)
{
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(PM_PORT)};
    if (inet_pton(AF_INET, g_cfg.ps5_ip, &to.sin_addr) != 1) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    bool open = connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0;
    if (!open && errno == EINPROGRESS) {
        fd_set w;
        FD_ZERO(&w);
        FD_SET(fd, &w);
        struct timeval tv = {.tv_sec = PM_CONNECT_MS / 1000, .tv_usec = (PM_CONNECT_MS % 1000) * 1000};
        int so_err = -1;
        socklen_t l = sizeof(so_err);
        open = select(fd + 1, NULL, &w, NULL, &tv) > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &l) == 0 && so_err == 0;
    }
    if (!open) { close(fd); return -1; }
    fcntl(fd, F_SETFL, fl);
    return fd;
}

/* Returns the HTTP status, PM_UNREACHABLE or PM_NO_ANSWER. */
static int pm_request(const char *method, const char *path, int timeout_s, body_cb_t cb, void *ctx)
{
    if (!net_connected()) return PM_UNREACHABLE;
    const size_t cap = 1024;
    char *buf = malloc(cap + 1);
    int fd = buf ? pm_connect() : -1;
    if (fd < 0) { free(buf); return PM_UNREACHABLE; }

    int64_t end = esp_timer_get_time() + (int64_t)timeout_s * 1000000;
    struct timeval tv = {.tv_sec = timeout_s < 10 ? timeout_s : 10};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    tv.tv_sec = 1;                              /* short, so that the deadline is checked */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* the marker only on actions: on /autoload_status it would tell the Payload Manager that
       its browser page has opened */
    int n = snprintf(buf, cap, "%s %s HTTP/1.1\r\nHost: %s:%d\r\n%sConnection: close\r\n\r\n",
                     method, path, g_cfg.ps5_ip, PM_PORT,
                     strcmp(method, "POST") == 0 ? "X-PLDMGR-Request: 1\r\nContent-Length: 0\r\n" : "");
    int status = PM_NO_ANSWER;
    size_t have = 0;
    long left = -1;                             /* body bytes still to come, -1 = until the connection closes */
    bool in_body = false, complete = false;
    if (n > 0 && n < (int)cap && send(fd, buf, n, 0) == n) {
        while (!complete && esp_timer_get_time() < end) {
            int r = recv(fd, buf + have, cap - have, 0);
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            if (r <= 0) { complete = r == 0 && in_body && left < 0; break; }
            have += (size_t)r;
            buf[have] = 0;
            if (!in_body) {
                char *head = strstr(buf, "\r\n\r\n");
                if (!head) { if (have == cap) break; continue; }
                *head = 0;
                int code = 0;
                if (sscanf(buf, "HTTP/1.%*d %d", &code) != 1) break;
                status = code;
                for (char *line = strstr(buf, "\r\n"); line; line = strstr(line + 2, "\r\n")) {
                    if (strncasecmp(line + 2, "Content-Length:", 15) == 0) left = strtol(line + 17, NULL, 10);
                }
                in_body = true;
                size_t skip = (size_t)(head + 4 - buf);
                have -= skip;
                memmove(buf, buf + skip, have);
            }
            if (left >= 0 && (long)have > left) have = (size_t)left;
            if (have && !cb(ctx, buf, have)) break;
            if (left >= 0) left -= (long)have;
            have = 0;
            complete = left == 0;
        }
    }
    close(fd);
    free(buf);
    return complete ? status : PM_NO_ANSWER;
}

typedef struct { char *p; size_t n; } body_t;

static bool body_append(void *ctx, const char *data, size_t len)
{
    body_t *b = ctx;
    if (b->n + len > PM_BODY_MAX) return false;
    char *p = realloc(b->p, b->n + len + 1);
    if (!p) return false;
    memcpy(p + b->n, data, len);
    b->p = p;
    b->n += len;
    p[b->n] = 0;
    return true;
}

/* request with a JSON object as answer (NULL if there is none); caller deletes it */
static int pm_json(const char *method, const char *path, int timeout_s, cJSON **out)
{
    body_t b = {0};
    int status = pm_request(method, path, timeout_s, body_append, &b);
    *out = status > 0 && b.p ? cJSON_Parse(b.p) : NULL;
    free(b.p);
    return status;
}

static const char *js(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}

/* ---------------------------------------------------- list of installed payloads */

/* Splits {"items":[{...},{...}], ...} into its objects while it arrives: the whole
   answer can be larger than the free memory. */
typedef struct {
    int     depth;
    bool    str, esc, oom;
    char   *buf;
    size_t  len, cap;
    list_t *list;
} split_t;

/* the Payload Manager itself cannot be started through its API */
static bool is_manager(const char *s)
{
    static const char *const names[] = {"pldmgr", "payload-manager", "payload_manager", "payload manager", "payloadmanager"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) if (strncasecmp(s, names[i], strlen(names[i])) == 0) return true;
    return false;
}

static bool add_installed(list_t *list, const char *json)
{
    cJSON *o = cJSON_Parse(json);
    if (!o) return true;                        /* skip what cannot be read */
    const char *slot = js(o, "slot"), *id = js(o, "id"), *name = js(o, "name"), *file = js(o, "filename");
    bool ok = true;
    if (payload_ref_valid(slot) && !is_manager(id) && !is_manager(name) && !is_manager(file)) {
        bool repo = strcmp(js(o, "kind"), "repo") == 0 && payload_ref_valid(id) && !strpbrk(id, "/@");
        char base[128];
        strlcpy(base, name[0] ? name : file, sizeof(base));
        if (!name[0]) strip_version(base);
        ok = list_add(list, repo ? id : slot, slot, base[0] ? base : slot, 0);
    }
    cJSON_Delete(o);
    return ok;
}

static bool split_feed(void *ctx, const char *data, size_t len)
{
    split_t *s = ctx;
    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        bool end = false;
        if (s->str) {
            if (s->esc) s->esc = false;
            else if (c == '\\') s->esc = true;
            else if (c == '"') s->str = false;
        } else if (c == '"') {
            s->str = true;
        } else if (c == '{' || c == '[') {
            if (++s->depth == 3 && c == '{') s->len = 0;
        } else if (c == '}' || c == ']') {
            end = s->depth == 3 && c == '}';
            s->depth--;
        }
        if (s->depth < 3 && !end) continue;
        if (s->len + 1 >= s->cap) {
            if (s->cap >= PM_ITEM_MAX) { s->len = 0; continue; }      /* too large: gives no valid JSON, skipped */
            char *p = realloc(s->buf, s->cap + 1024);
            if (!p) { s->oom = true; return false; }
            s->buf = p;
            s->cap += 1024;
        }
        s->buf[s->len++] = c;
        if (end) {
            s->buf[s->len] = 0;
            if (!add_installed(s->list, s->buf)) { s->oom = true; return false; }
            s->len = 0;
        }
    }
    return true;
}

int payload_fetch(bool automatic, char *err, size_t errlen)
{
    if (!g_cfg.ps5_ip[0]) { snprintf(err, errlen, "set the console IP address first (Settings, Turn on)"); return -1; }
    list_t found = {0};
    split_t s = {.list = &found};
    int status = pm_request("GET", "/list_payloads", 10, split_feed, &s);
    free(s.buf);
    int result = -1;
    if (s.oom) {
        snprintf(err, errlen, "not enough memory for the payload list");
    } else if (status == PM_UNREACHABLE) {
        snprintf(err, errlen, "Payload Manager not reachable (%s:%d) - is it running?", g_cfg.ps5_ip, PM_PORT);
    } else if (status == PM_NO_ANSWER) {
        snprintf(err, errlen, "no answer from the Payload Manager");
    } else if (status != 200 || s.depth != 0) {
        snprintf(err, errlen, "the Payload Manager gave no payload list (HTTP %d)", status);
    } else if (found.n == 0) {
        snprintf(err, errlen, "no installed payloads found in the Payload Manager");
    } else {
        /* the same id from two sources: only the slot key tells them apart */
        bool *twice = calloc(found.n, sizeof(bool));
        for (size_t i = 0; twice && i < found.n; i++) {
            for (size_t j = i + 1; j < found.n; j++) if (!strcmp(found.v[i].ref, found.v[j].ref)) twice[i] = twice[j] = true;
        }
        for (size_t i = 0; twice && i < found.n; i++) {
            if (!twice[i]) continue;
            free(found.v[i].ref);
            found.v[i].ref = found.v[i].slot;
            found.v[i].slot = NULL;
        }
        free(twice);
        list_t old;
        lock();
        bool loaded = list_load(&old);
        for (size_t i = 0; i < found.n; i++) {
            const item_t *o = list_find(&old, found.v[i].ref);
            /* loading by hand shows removed payloads again */
            if (o) found.v[i].flags = o->flags & ~(PAYLOAD_MANUAL | (automatic ? 0 : PAYLOAD_HIDDEN));
        }
        for (size_t i = 0; i < old.n; i++) {
            if ((old.v[i].flags & PAYLOAD_MANUAL) && !list_find(&found, old.v[i].ref))
                list_add(&found, old.v[i].ref, NULL, old.v[i].name, old.v[i].flags);
        }
        list_free(&old);
        size_t dropped = 0;
        if (loaded && list_save(&found, &dropped)) {
            result = (int)(found.n - dropped);
            ESP_LOGI(TAG, "%d payloads loaded from the console%s", result, dropped ? " (list full, rest left out)" : "");
        } else {
            snprintf(err, errlen, "could not save the payload list (storage full?)");
        }
        unlock();
    }
    list_free(&found);
    return result;
}

/* Called every few seconds with the console state. Once a list has been loaded by hand, it is
   kept up to date while the Payload Manager is running. */
void payload_auto_refresh(bool console_on)
{
    static int64_t next;        /* 0: Payload Manager not seen since the console was turned on */
    if (!console_on) { next = 0; return; }
    int64_t now = esp_timer_get_time();
    if (next && (now < next || kb_busy())) return;
    list_t l;
    list_load(&l);
    bool used = l.n > 0;
    list_free(&l);
    if (!used) return;
    if (!next) {
        if (net_tcp_open(g_cfg.ps5_ip, PM_PORT, 1000)) next = now + (int64_t)AUTO_FIRST_S * 1000000;
        return;
    }
    char err[96];
    if (payload_fetch(true, err, sizeof(err)) >= 0) {
        next = now + (int64_t)AUTO_EVERY_S * 1000000;
    } else {
        ESP_LOGW(TAG, "payload list not refreshed: %s", err);
        next = 0;
    }
}

/* ------------------------------------------------------------------------ start */

static void pause_ms(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }

/* waits until the Payload Manager answers and its API can be used */
static bool wait_manager(const char *name, uint32_t wait_ms, bool *waited, char *err, size_t errlen)
{
    int64_t end = esp_timer_get_time() + (int64_t)wait_ms * 1000;
    *waited = false;
    for (;;) {
        cJSON *j = NULL;
        int status = pm_json("GET", "/api/v1/info", 5, &j);
        bool ok = status == 200 && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "ok"));
        bool off = ok && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(j, "enabled"));
        cJSON_Delete(j);
        if (off) { snprintf(err, errlen, "the API is turned off in the Payload Manager's settings"); return false; }
        if (ok) return true;
        if (status > 0 && status < 500) { snprintf(err, errlen, "Payload Manager 0.6.5 or newer is needed (HTTP %d)", status); return false; }
        if (esp_timer_get_time() >= end) { snprintf(err, errlen, "Payload Manager not reachable (port %d)", PM_PORT); return false; }
        if (!*waited) app_set_activity("%s: waiting for the Payload Manager (max %u s)", name, (unsigned)(wait_ms / 1000));
        *waited = true;
        pause_ms(1000);
    }
}

/* Lets the Payload Manager finish its own autoload first. It answers shortly before its
   autoload begins, so "disabled" only counts after settle_s seconds. */
static void wait_autoload(const char *name, int settle_s)
{
    int64_t t0 = esp_timer_get_time();
    bool told = false;
    for (;;) {
        cJSON *j = NULL;
        pm_json("GET", "/autoload_status", 5, &j);
        char state[16];
        strlcpy(state, js(j, "state"), sizeof(state));
        cJSON_Delete(j);
        int secs = (int)((esp_timer_get_time() - t0) / 1000000);
        if (!strcmp(state, "waiting") || !strcmp(state, "countdown") || !strcmp(state, "executing")) {
            if (secs >= AUTOLOAD_MAX_S) { ESP_LOGW(TAG, "autoload still running after %d s, continuing", secs); return; }
            if (!told) app_set_activity("%s: waiting for the Payload Manager's autoload", name);
            told = true;
        } else if (strcmp(state, "disabled") != 0 || secs >= settle_s) {
            return;             /* done, aborted, failed, off - or an answer this firmware does not know */
        }
        pause_ms(1000);
    }
}

/* "/api/v1/<action>?id=<id>" or "?slot=<slot key>", URL-encoded */
static void action_path(const char *action, const char *ref, char *out, size_t n)
{
    size_t o = (size_t)snprintf(out, n, "/api/v1/%s?%s=", action, strpbrk(ref, "/@") ? "slot" : "id");
    for (const char *p = ref; *p && o + 4 < n; p++) {
        if (*p == '/' || *p == '@') o += (size_t)snprintf(out + o, n - o, "%%%02X", (unsigned char)*p);
        else out[o++] = *p;
    }
    out[o] = 0;
}

bool payload_run(const char *ref, uint32_t wait_ms, char *err, size_t errlen)
{
    if (!g_cfg.ps5_ip[0]) { snprintf(err, errlen, "payload: set the console IP address in the settings"); return false; }
    char name[NAME_MAX_LEN + 1], path[PAYLOAD_REF_MAX * 3 + 32], msg[96];
    unsigned flags = payload_info(ref, name, sizeof(name));
    bool waited;
    if (!wait_manager(name, wait_ms, &waited, err, errlen)) return false;
    wait_autoload(name, waited ? 10 : wait_ms > PAYLOAD_WAIT_DIRECT_MS ? 3 : 0);

    if (flags & PAYLOAD_UPDATE) {
        app_set_activity("%s: checking for an update", name);
        action_path("update", ref, path, sizeof(path));
        cJSON *j = NULL;
        int status = pm_json("POST", path, 120, &j);
        if (status == 200 && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "updated"))) {
            snprintf(msg, sizeof(msg), "%s updated to %.24s", name, js(j, "version"));
            app_set_info(msg);
        } else if (status != 200) {             /* the installed version still works */
            snprintf(msg, sizeof(msg), "%s not updated: %.40s", name, js(j, "error")[0] ? js(j, "error") : "no answer");
            app_set_info(msg);
        }
        cJSON_Delete(j);
    }

    app_set_activity("Starting %s", name);
    action_path("launch", ref, path, sizeof(path));
    cJSON *j = NULL;
    int status = pm_json("POST", path, 60, &j);
    bool ok = status == 200 && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "ok"));
    if (ok) {
        ESP_LOGI(TAG, "%s started (%s %s)", name, ref, js(j, "version"));
    } else {
        const char *code = js(j, "error");
        if (!strcmp(code, "not_installed")) snprintf(err, errlen, "%s is not installed in the Payload Manager", name);
        else if (!strcmp(code, "ambiguous_slot")) snprintf(err, errlen, "%s is installed twice - load the payload list again", name);
        else if (!strcmp(code, "launch_failed")) snprintf(err, errlen, "%s could not be started by the Payload Manager", name);
        else if (js(j, "message")[0]) snprintf(err, errlen, "%s: %s", name, js(j, "message"));
        else snprintf(err, errlen, "%s: no answer to the start request", name);     /* not repeated: it may have started */
    }
    cJSON_Delete(j);
    return ok;
}

bool payload_running_manager(void)
{
    return g_cfg.ps5_ip[0] && net_connected() && net_tcp_open(g_cfg.ps5_ip, PM_PORT, 1500);
}

bool payload_start(const char *ref, char *err, size_t errlen)
{
    if (!payload_ref_valid(ref)) { snprintf(err, errlen, "invalid payload id"); return false; }
    kb_cmd_t *cmd = malloc(sizeof(*cmd));
    if (!cmd) { snprintf(err, errlen, "out of memory"); return false; }
    kb_cmd_defaults(cmd);
    cmd->payload_wait_ms = PAYLOAD_WAIT_DIRECT_MS;
    snprintf(cmd->seq, sizeof(cmd->seq), "payload:%s", ref);
    payload_info(ref, cmd->label, sizeof(cmd->label));
    bool ok = kb_enqueue(cmd, err, errlen);
    free(cmd);
    return ok;
}
