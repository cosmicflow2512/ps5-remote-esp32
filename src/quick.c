/* Quick starts: a name, a macro and the payloads that are started after it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "nvs.h"
#include "cJSON.h"

#include "app.h"

static const char *TAG = "quick";

#define NVS_NS     "payloads"
#define NVS_KEY    "quick"
#define MAX_BYTES  1500         /* the NVS partition is small */

/* stored as one line each: id \t name \t macro \t ref,ref,... */
typedef struct {
    int  id;
    char *name, *macro, *refs;  /* point into the list's buffer, or to the caller's strings */
} quick_t;

typedef struct {
    char   *buf;
    quick_t v[QUICK_MAX + 1];
    int     n;
} quicks_t;

static SemaphoreHandle_t s_lock;

void quick_init(void) { s_lock = xSemaphoreCreateMutex(); }

/* false if it could not be read: then it must not be written back */
static bool load(quicks_t *q)
{
    q->n = 0;
    q->buf = calloc(1, MAX_BYTES + 1);
    if (!q->buf) return false;
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (e != ESP_OK) return e == ESP_ERR_NVS_NOT_FOUND;
    size_t len = MAX_BYTES;
    e = nvs_get_blob(h, NVS_KEY, q->buf, &len);
    nvs_close(h);
    if (e != ESP_OK) { q->buf[0] = 0; return e == ESP_ERR_NVS_NOT_FOUND; }
    q->buf[len] = 0;
    char *save = NULL;
    for (char *line = strtok_r(q->buf, "\n", &save); line && q->n < QUICK_MAX; line = strtok_r(NULL, "\n", &save)) {
        char *name = strchr(line, '\t'), *macro = name ? strchr(name + 1, '\t') : NULL, *refs = macro ? strchr(macro + 1, '\t') : NULL;
        if (!refs) continue;
        *name++ = 0;
        *macro++ = 0;
        *refs++ = 0;
        q->v[q->n++] = (quick_t){.id = atoi(line), .name = name, .macro = macro, .refs = refs};
    }
    return true;
}

static quick_t *find(quicks_t *q, int id)
{
    for (int i = 0; i < q->n; i++) if (q->v[i].id == id) return &q->v[i];
    return NULL;
}

/* the stored form; NULL (and err) if it is too long */
static char *encode(const quicks_t *q, char *err, size_t errlen)
{
    char *buf = malloc(MAX_BYTES + 1);
    if (!buf) { snprintf(err, errlen, "out of memory"); return NULL; }
    size_t o = 0;
    buf[0] = 0;
    for (int i = 0; i < q->n && o <= MAX_BYTES; i++) {
        o += (size_t)snprintf(buf + o, MAX_BYTES + 1 - o, "%d\t%s\t%s\t%s\n", q->v[i].id, q->v[i].name, q->v[i].macro, q->v[i].refs);
    }
    if (o <= MAX_BYTES) return buf;
    free(buf);
    snprintf(err, errlen, "no space left - delete a quick start first");
    return NULL;
}

static bool save(const quicks_t *q, char *err, size_t errlen)
{
    char *buf = encode(q, err, errlen);
    if (!buf) return false;
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        e = buf[0] ? nvs_set_blob(h, NVS_KEY, buf, strlen(buf)) : nvs_erase_key(h, NVS_KEY);
        if (!buf[0] && e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }
    free(buf);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "could not store the quick starts: %s", esp_err_to_name(e));
        snprintf(err, errlen, "could not save (storage full?)");
        return false;
    }
    ha_mqtt_publish_discovery();
    return true;
}

char *quick_json(void)
{
    quicks_t q;
    if (!load(&q)) { free(q.buf); return NULL; }
    cJSON *root = cJSON_CreateObject(), *arr = cJSON_AddArrayToObject(root, "quick");
    for (int i = 0; i < q.n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", q.v[i].id);
        cJSON_AddStringToObject(o, "name", q.v[i].name);
        cJSON_AddStringToObject(o, "macro", q.v[i].macro);
        cJSON *p = cJSON_AddArrayToObject(o, "payloads");
        char *s = NULL;
        for (char *r = strtok_r(q.v[i].refs, ",", &s); r; r = strtok_r(NULL, ",", &s)) cJSON_AddItemToArray(p, cJSON_CreateString(r));
        cJSON_AddItemToArray(arr, o);
    }
    free(q.buf);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

bool quick_name(int id, char *name, size_t len)
{
    quicks_t q;
    load(&q);
    const quick_t *it = find(&q, id);
    if (it) strlcpy(name, it->name, len);
    free(q.buf);
    return it != NULL;
}

/* the cleaned name (caller frees), or NULL and err if this is not a valid quick start */
static char *check(const char *name, const char *macro, const char *refs, char *err, size_t errlen)
{
    if (macro[0] && !macro_name_valid(macro)) { snprintf(err, errlen, "unknown macro"); return NULL; }
    if (!macro[0] && !refs[0]) { snprintf(err, errlen, "choose a macro or a payload"); return NULL; }
    size_t seq = strlen("macro:") + strlen(macro);
    for (const char *p = refs; *p; ) {
        size_t n = strcspn(p, ",");
        char ref[PAYLOAD_REF_MAX + 1];
        if (n >= sizeof(ref)) n = sizeof(ref) - 1;
        memcpy(ref, p, n);
        ref[n] = 0;
        if (!payload_ref_valid(ref) || (p[n] && p[n] != ',')) { snprintf(err, errlen, "invalid payload id"); return NULL; }
        seq += n + strlen(", payload:");
        p += n + (p[n] == ',');
    }
    if (seq >= SEQ_MAX_LEN) { snprintf(err, errlen, "too many payloads"); return NULL; }
    char *clean = name_clean(name);
    if (!clean || !clean[0]) { free(clean); snprintf(err, errlen, "enter a name"); return NULL; }
    return clean;
}

/* restore: overwrite the one with the same name, else add it with this number if that is free */
static bool store(int id, bool restore, const char *name, const char *macro, const char *refs, char *err, size_t errlen)
{
    char *clean = check(name, macro, refs, err, errlen);
    if (!clean) return false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    quicks_t q;
    bool ok = false, loaded = load(&q);
    quick_t *it = id && !restore ? find(&q, id) : NULL;
    if (restore) {
        for (int i = 0; i < q.n && !it; i++) if (strcmp(q.v[i].name, clean) == 0) it = &q.v[i];
        if (it) id = it->id;
        else if (id < 1 || id > QUICK_MAX || find(&q, id)) id = 0;
    }
    if (!loaded) {
        snprintf(err, errlen, "could not read the quick starts");
    } else if (id && !it && !restore) {
        snprintf(err, errlen, "this quick start no longer exists");
    } else if (!it && q.n >= QUICK_MAX) {
        snprintf(err, errlen, "at most %d quick starts", QUICK_MAX);
    } else {
        if (!it) {
            if (!id) for (id = 1; find(&q, id); id++) { }       /* lowest free number */
            it = &q.v[q.n++];
        }
        *it = (quick_t){.id = id, .name = clean, .macro = (char *)macro, .refs = (char *)refs};
        ok = save(&q, err, errlen);
    }
    free(q.buf);
    xSemaphoreGive(s_lock);
    free(clean);
    return ok;
}

bool quick_set(int id, const char *name, const char *macro, const char *refs, char *err, size_t errlen)
{
    return store(id, false, name, macro, refs, err, errlen);
}

/* One quick start of a backup. refs (caller frees) = its payloads, comma separated; false if it is not valid. */
static bool parse(const cJSON *o, const char **name, const char **macro, char **refs, char *err, size_t errlen)
{
    *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "name"));
    *macro = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "macro"));
    *refs = calloc(1, SEQ_MAX_LEN);
    if (!*refs) { snprintf(err, errlen, "out of memory"); return false; }
    size_t n = 0;
    bool ok = *name && *macro;
    const cJSON *r;
    cJSON_ArrayForEach(r, cJSON_GetObjectItemCaseSensitive(o, "payloads")) {
        if (!cJSON_IsString(r)) ok = false;
        if (ok) n += (size_t)snprintf(*refs + n, SEQ_MAX_LEN - n, "%s%s", n ? "," : "", r->valuestring);
        if (n >= SEQ_MAX_LEN) ok = false;
        if (!ok) break;
    }
    if (!ok) snprintf(err, errlen, "not valid");
    return ok;
}

static int json_id(const cJSON *o)
{
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(o, "id");
    return cJSON_IsNumber(id) ? id->valueint : 0;
}

bool quick_restore(const cJSON *o, char *err, size_t errlen)
{
    const char *name, *macro;
    char *refs;
    bool ok = parse(o, &name, &macro, &refs, err, errlen) && store(json_id(o), true, name, macro, refs, err, errlen);
    free(refs);
    return ok;
}

int quick_replace(const cJSON *arr, bool write, char *err, size_t errlen)
{
    quicks_t q = {0};
    const cJSON *o;
    char why[64];
    bool ok = true;
    cJSON_ArrayForEach(o, arr) {
        const char *name, *macro;
        char *refs, *clean = NULL;
        if (q.n >= QUICK_MAX) {
            snprintf(err, errlen, "at most %d quick starts", QUICK_MAX);
            ok = false;
            break;
        }
        if (!parse(o, &name, &macro, &refs, why, sizeof(why)) || !(clean = check(name, macro, refs, why, sizeof(why)))) {
            snprintf(err, errlen, "quick start %.39s: %s", name ? name : "", why);
            free(refs);
            ok = false;
            break;
        }
        int id = json_id(o);
        if (id < 1 || id > QUICK_MAX || find(&q, id)) for (id = 1; find(&q, id); id++) { }
        q.v[q.n++] = (quick_t){.id = id, .name = clean, .macro = (char *)macro, .refs = refs};
    }
    if (ok && write) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        ok = save(&q, err, errlen);
        xSemaphoreGive(s_lock);
    } else if (ok) {
        char *buf = encode(&q, err, errlen);
        ok = buf != NULL;
        free(buf);
    }
    for (int i = 0; i < q.n; i++) { free(q.v[i].name); free(q.v[i].refs); }
    return ok ? q.n : -1;
}

bool quick_rename_macro(const char *from, const char *to, char *err, size_t errlen)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    quicks_t q;
    bool ok = load(&q), changed = false;
    if (!ok) snprintf(err, errlen, "could not read the quick starts");
    for (int i = 0; ok && i < q.n; i++) {
        if (strcmp(q.v[i].macro, from) != 0) continue;
        q.v[i].macro = (char *)to;
        changed = true;
    }
    if (changed) ok = save(&q, err, errlen);
    free(q.buf);
    xSemaphoreGive(s_lock);
    return ok;
}

bool quick_remove(int id, char *err, size_t errlen)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    quicks_t q;
    bool ok = load(&q);
    quick_t *it = ok ? find(&q, id) : NULL;
    if (!ok) {
        snprintf(err, errlen, "could not read the quick starts");
    } else if (it) {
        memmove(it, it + 1, (size_t)(&q.v[q.n] - (it + 1)) * sizeof(*it));
        q.n--;
        ok = save(&q, err, errlen);
    } else {
        ok = false;
        snprintf(err, errlen, "this quick start no longer exists");
    }
    free(q.buf);
    xSemaphoreGive(s_lock);
    return ok;
}

/* ------------------------------------------------------------------------ start */

/* Quick start whose macro waits for the console, kept over the restarts that turning the
   console on needs. */
#define PENDING_MAGIC 0x51534732u
static RTC_NOINIT_ATTR struct { uint32_t magic; int32_t id; } s_pending;

void quick_pending_clear(void) { s_pending.magic = 0; }

int quick_pending(const char *macro)
{
    if (s_pending.magic != PENDING_MAGIC) return 0;
    quicks_t q;
    load(&q);
    const quick_t *it = find(&q, s_pending.id);
    int id = it && strcmp(it->macro, macro) == 0 && it->refs[0] ? it->id : 0;
    free(q.buf);
    return id;
}

/* the steps in first ("" = none), then the payloads it does not start itself */
static bool enqueue(const quick_t *it, const char *first, char *err, size_t errlen)
{
    kb_cmd_t *cmd = malloc(sizeof(*cmd));
    char *refs = strdup(it->refs), *s = NULL;
    bool ok = false;
    if (!cmd || !refs) {
        snprintf(err, errlen, "out of memory");
    } else {
        kb_cmd_defaults(cmd);
        strlcpy(cmd->label, it->name, sizeof(cmd->label));
        size_t o = strlcpy(cmd->seq, first, sizeof(cmd->seq));
        for (char *r = strtok_r(refs, ",", &s); r && o < sizeof(cmd->seq); r = strtok_r(NULL, ",", &s)) {
            if (first[0] && seq_starts_payload(first, r)) continue;
            o += (size_t)snprintf(cmd->seq + o, sizeof(cmd->seq) - o, "%spayload:%s", o ? ", " : "", r);
        }
        if (o >= sizeof(cmd->seq)) snprintf(err, errlen, "%s: too many steps", it->name);
        else ok = kb_enqueue(cmd, err, errlen);
    }
    free(refs);
    free(cmd);
    return ok;
}

bool quick_enqueue(int id, const char *first, char *err, size_t errlen)
{
    quicks_t q;
    load(&q);
    const quick_t *it = find(&q, id);
    bool ok = it && enqueue(it, first, err, errlen);
    if (!it) snprintf(err, errlen, "this quick start no longer exists");
    free(q.buf);
    return ok;
}

static int start(const quick_t *it, char *run, char *err, size_t errlen)
{
    run[0] = 0;
    if (!it->macro[0]) return enqueue(it, "", err, errlen) ? 0 : -1;
    char *seq = macro_load(it->macro);
    if (!seq) { snprintf(err, errlen, "%s: macro %s does not exist", it->name, it->macro); return -1; }
    /* A macro without steps of its own for a jailbroken console would jailbreak it again. */
    char ifjb[MACRO_NAME_MAX + 1];
    bool own = (seq_options(seq, ifjb, sizeof(ifjb)) & (OPT_SKIPJB | OPT_IFJB)) || seq_jb_branch(seq, run, SEQ_MAX_LEN);
    free(seq);
    int r;
    if (it->refs[0] && !own && payload_running_manager()) {
        app_set_info("Payload Manager already running - macro skipped");
        r = 2;
    } else {
        s_pending.id = it->id;
        s_pending.magic = PENDING_MAGIC;
        r = macro_begin(it->macro, run, SEQ_MAX_LEN, err, errlen);
        if (r != 1) quick_pending_clear();      /* no restart: queue it now */
    }
    if (r == 1 || r < 0) return r;
    if (r == 2) {                               /* already jailbroken, the macro has nothing to do */
        if (!it->refs[0]) return 0;
        run[0] = 0;
    }
    return enqueue(it, run, err, errlen) ? 0 : -1;
}

int quick_start(int id, char *err, size_t errlen)
{
    quicks_t q;
    load(&q);
    const quick_t *it = find(&q, id);
    char *run = malloc(SEQ_MAX_LEN);
    int r = -1;
    if (!it) snprintf(err, errlen, "this quick start does not exist");
    else if (!run) snprintf(err, errlen, "out of memory");
    else r = start(it, run, err, errlen);
    free(run);
    free(q.buf);
    return r;
}
