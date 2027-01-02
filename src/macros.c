/* Stored macros: a name and a sequence each, plus the version before the last change. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#include "esp_log.h"
#include "nvs.h"

#include "app.h"

static const char *TAG = "macros";

#define SEPARATORS ",;\n\r"

static char *load_ns(const char *ns, const char *name)
{
    nvs_handle_t h;
    if (!macro_name_valid(name) || nvs_open(ns, NVS_READONLY, &h) != ESP_OK) return NULL;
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

char *macro_load(const char *name) { return load_ns(MACRO_NS, name); }
char *macro_load_previous(const char *name) { return load_ns(MACRO_PREV_NS, name); }

/* NULL = out of memory; never a shortened list */
static char *list_ns(const char *ns)
{
    size_t len = 0;
    char *out = calloc(1, 1);
    nvs_iterator_t it = NULL;
    esp_err_t e = nvs_entry_find(NVS_DEFAULT_PART_NAME, ns, NVS_TYPE_STR, &it);
    while (out && e == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        size_t n = strlen(info.key);
        char *bigger = realloc(out, len + n + 2);
        if (!bigger) { free(out); out = NULL; break; }
        out = bigger;
        if (len) out[len++] = ',';
        memcpy(out + len, info.key, n + 1);
        len += n;
        e = nvs_entry_next(&it);
    }
    if (out && e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) { free(out); out = NULL; }
    nvs_release_iterator(it);
    if (!out) ESP_LOGE(TAG, "could not list the macros");
    return out;
}

char *macro_list(void) { return list_ns(MACRO_NS); }
char *macro_list_previous(void) { return list_ns(MACRO_PREV_NS); }

bool name_in_list(const char *name, const char *list)
{
    size_t n = strlen(name);
    for (const char *p = list; *p; ) {
        size_t l = strcspn(p, ",");
        if (l == n && strncmp(p, name, n) == 0) return true;
        p += l + (p[l] == ',');
    }
    return false;
}

bool macro_store(const char *name, const char *seq, bool previous)
{
    nvs_handle_t h;
    if (!macro_name_valid(name) || strlen(seq) >= SEQ_MAX_LEN) return false;
    if (nvs_open(previous ? MACRO_PREV_NS : MACRO_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, name, seq) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool macro_erase(const char *name)
{
    nvs_handle_t h;
    if (!macro_name_valid(name) || nvs_open(MACRO_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_erase_key(h, name) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool macro_save(const char *name, const char *seq)
{
    if (!macro_name_valid(name) || strlen(seq) >= SEQ_MAX_LEN) return false;
    char *cur = macro_load(name);
    bool same = cur && strcmp(cur, seq) == 0;
    if (cur && !same) macro_store(name, cur, true);
    free(cur);
    if (same) return true;
    bool ok = macro_store(name, seq, false);
    if (ok) app_notify();
    return ok;
}

bool macro_delete(const char *name)
{
    char *cur = macro_load(name);
    if (cur) macro_store(name, cur, true);
    free(cur);
    bool ok = macro_erase(name);
    if (ok) app_notify();
    return ok;
}

/* ------------------------------------------------------------- check, rename */

/* the stored macros, but with seq under name (and under alias, the old name in a rename) */
typedef struct { const char *name, *alias, *seq; } changed_t;

static char *get_stored(const char *name, const void *arg) { return macro_load(name); }

static char *get_changed(const char *name, const void *arg)
{
    const changed_t *c = arg;
    if (strcmp(name, c->name) == 0 || (c->alias && strcmp(name, c->alias) == 0)) return strdup(c->seq);
    return macro_load(name);
}

static bool check(const changed_t *c, char *err, size_t errlen)
{
    if (!kb_validate_macro(c->name, c->seq, get_changed, c, err, errlen)) return false;
    if (!strcasestr(c->seq, "macro:")) return true;
    /* it uses other macros: the ones that use it must not become too deep */
    char *names = macro_list(), *save = NULL;
    if (!names) { snprintf(err, errlen, "out of memory"); return false; }
    bool ok = true;
    for (char *n = strtok_r(names, ",", &save); n && ok; n = strtok_r(NULL, ",", &save)) {
        if (strcmp(n, c->name) == 0 || (c->alias && strcmp(n, c->alias) == 0)) continue;
        char *seq = macro_load(n);
        if (seq && kb_validate_macro(n, seq, get_stored, NULL, err, errlen) &&
            !kb_validate_macro(n, seq, get_changed, c, err, errlen)) {
            snprintf(err, errlen, "macro %s uses this one and would be nested too deep", n);
            ok = false;
        }
        free(seq);
    }
    free(names);
    return ok;
}

bool macro_check(const char *name, const char *seq, char *err, size_t errlen)
{
    changed_t c = {.name = name, .seq = seq};
    return check(&c, err, errlen);
}

/* copy of seq with macro:<from> and ifjb:<from> changed to <to>; it may be longer than SEQ_MAX_LEN. NULL = out of memory */
static char *rename_refs(const char *seq, const char *from, const char *to, bool *changed)
{
    size_t fl = strlen(from), tl = strlen(to), o = 0;
    char *out = malloc(strlen(seq) + (strlen(seq) / 6 + 1) * tl + 1);      /* a reference has at least 6 characters */
    *changed = false;
    if (!out) return NULL;
    for (const char *p = seq; *p; ) {
        size_t n = strcspn(p, SEPARATORS), i = 0;
        while (i < n && isspace((unsigned char)p[i])) i++;
        size_t pre = strncasecmp(p + i, "macro:", 6) == 0 ? 6 : strncasecmp(p + i, "ifjb:", 5) == 0 ? 5 : 0;
        size_t end = n;
        while (end > i && isspace((unsigned char)p[end - 1])) end--;
        if (pre && end - i == pre + fl && strncasecmp(p + i + pre, from, fl) == 0) {
            memcpy(out + o, p, i + pre);
            memcpy(out + o + i + pre, to, tl);
            o += i + pre + tl;
            *changed = true;
        } else {
            memcpy(out + o, p, end);
            o += end;
        }
        memcpy(out + o, p + end, n - end);
        o += n - end;
        p += n;
        if (*p) out[o++] = *p++;
    }
    out[o] = 0;
    return out;
}

/* Changes the references in all other macros. write = false only checks whether it is possible. */
static bool rename_in_macros(const char *from, const char *to, bool write, char *err, size_t errlen)
{
    char *names = macro_list(), *save = NULL;
    if (!names) { snprintf(err, errlen, "out of memory"); return false; }
    bool ok = true;
    for (char *n = strtok_r(names, ",", &save); n && ok; n = strtok_r(NULL, ",", &save)) {
        if (strcmp(n, from) == 0 || strcmp(n, to) == 0) continue;
        bool changed = false;
        char *seq = macro_load(n), *now = seq ? rename_refs(seq, from, to, &changed) : NULL;
        if (!now) {
            snprintf(err, errlen, "could not read macro %s", n);
            ok = false;
        } else if (changed && strlen(now) >= SEQ_MAX_LEN) {
            snprintf(err, errlen, "macro %s uses it and has no room for the longer name", n);
            ok = false;
        } else if (changed && write && !macro_store(n, now, false)) {
            snprintf(err, errlen, "could not change macro %s (storage full?)", n);
            ok = false;
        }
        free(seq);
        free(now);
    }
    free(names);
    return ok;
}

bool macro_rename(const char *from, const char *to, const char *seq, char *err, size_t errlen)
{
    bool changed;
    char *own = rename_refs(seq, from, to, &changed);
    if (!own) { snprintf(err, errlen, "out of memory"); return false; }
    changed_t c = {.name = to, .alias = from, .seq = own};
    bool ok = strlen(own) < SEQ_MAX_LEN;
    if (!ok) snprintf(err, errlen, "sequence too long");
    ok = ok && check(&c, err, errlen) && rename_in_macros(from, to, false, err, errlen);
    if (ok && !(ok = macro_save(to, own))) snprintf(err, errlen, "could not save macro");
    free(own);
    if (!ok) return false;
    /* the old macro goes last: until then every reference works, whichever name it has */
    char why[96] = "";
    ok = rename_in_macros(from, to, true, why, sizeof(why)) && quick_rename_macro(from, to, why, sizeof(why));
    if (ok && strcmp(g_cfg.start_macro, from) == 0) {
        strlcpy(g_cfg.start_macro, to, sizeof(g_cfg.start_macro));
        if (!(ok = settings_save())) {
            strlcpy(g_cfg.start_macro, from, sizeof(g_cfg.start_macro));
            snprintf(why, sizeof(why), "could not change the start macro");
        }
    }
    if (ok && !(ok = macro_delete(from))) snprintf(why, sizeof(why), "could not delete %s", from);
    if (ok && strcmp(app_selected_macro(), from) == 0) app_set_selected_macro(to);
    if (!ok) snprintf(err, errlen, "saved as %s, %s is still there: %s", to, from, why);
    app_notify();
    return ok;
}
