/* Restoring a backup with "replace": everything or nothing. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "cJSON.h"

#include "app.h"

static const char *TAG = "restore";

static char *get_from_backup(const char *name, const void *arg)
{
    const cJSON *m = cJSON_GetObjectItemCaseSensitive((const cJSON *)arg, name);
    return cJSON_IsString(m) ? strdup(m->valuestring) : NULL;
}

static bool macros_valid(const cJSON *macros, char *err, size_t errlen)
{
    const cJSON *m;
    char why[96];
    cJSON_ArrayForEach(m, macros) {
        if (!macro_name_valid(m->string) || !cJSON_IsString(m)) {
            snprintf(err, errlen, "%.20s: invalid name or value", m->string);
        } else if (cJSON_GetObjectItemCaseSensitive(macros, m->string) != m) {
            snprintf(err, errlen, "%s is in the file twice", m->string);
        } else if (strlen(m->valuestring) >= SEQ_MAX_LEN) {
            snprintf(err, errlen, "%s: sequence too long", m->string);
        } else if (!kb_validate_macro(m->string, m->valuestring, get_from_backup, macros, why, sizeof(why))) {
            snprintf(err, errlen, "%s: %s", m->string, why);
        } else {
            continue;
        }
        return false;
    }
    return true;
}

/* The stored text of every macro that the backup changes (null = new). NULL = could not be read completely. */
static cJSON *remember_old(const cJSON *macros, const char *names)
{
    cJSON *old = cJSON_CreateObject();
    const cJSON *m;
    bool ok = old != NULL;
    cJSON_ArrayForEach(m, macros) {
        if (!ok) break;
        if (!name_in_list(m->string, names)) {
            ok = cJSON_AddNullToObject(old, m->string) != NULL;
            continue;
        }
        char *seq = macro_load(m->string);
        ok = seq && (strcmp(seq, m->valuestring) == 0 || cJSON_AddStringToObject(old, m->string, seq));
        free(seq);
    }
    if (ok) return old;
    cJSON_Delete(old);
    return NULL;
}

/* puts back the first n macros of old */
static bool undo(const cJSON *old, int n)
{
    bool ok = true;
    for (int pass = 0; pass < 2; pass++) {      /* first delete the new ones, that makes room */
        int i = 0;
        const cJSON *o;
        cJSON_ArrayForEach(o, old) {
            if (i++ >= n) break;
            if (pass == 0 && cJSON_IsNull(o)) ok = macro_erase(o->string) && ok;
            if (pass == 1 && cJSON_IsString(o)) ok = macro_store(o->string, o->valuestring, false) && ok;
        }
    }
    return ok;
}

restore_t restore_replace(const cJSON *macros, const cJSON *quick, int *quicks, cJSON *warnings, char *err, size_t errlen)
{
    *quicks = 0;
    if (macros && !macros_valid(macros, err, errlen)) return RESTORE_UNCHANGED;
    if (quick && quick_replace(quick, false, err, errlen) < 0) return RESTORE_UNCHANGED;

    char *names = macro_list();
    cJSON *old = names ? remember_old(macros, names) : NULL;
    if (!old) {
        free(names);
        snprintf(err, errlen, "out of memory");
        return RESTORE_UNCHANGED;
    }
    int done = 0;
    bool ok = true;
    restore_t result = RESTORE_OK;
    const cJSON *o;
    cJSON_ArrayForEach(o, old) {
        ok = macro_store(o->string, cJSON_GetObjectItemCaseSensitive(macros, o->string)->valuestring, false);
        if (!ok) { snprintf(err, errlen, "could not save %s (storage full?)", o->string); break; }
        done++;
    }
    if (ok && quick && (*quicks = quick_replace(quick, true, err, errlen)) < 0) ok = false;
    if (!ok) {
        *quicks = 0;
        result = undo(old, done) ? RESTORE_UNCHANGED : RESTORE_BROKEN;
        if (result == RESTORE_BROKEN) ESP_LOGE(TAG, "%s, and could not put back all macros", err);
    } else {
        /* all new ones are stored: now remove the others and keep the versions from before */
        char *save = NULL;
        for (char *n = macros ? strtok_r(names, ",", &save) : NULL; n; n = strtok_r(NULL, ",", &save)) {
            if (cJSON_GetObjectItemCaseSensitive(macros, n) || macro_delete(n)) continue;
            char msg[80];
            snprintf(msg, sizeof(msg), "macro %s is not in the file but could not be deleted", n);
            ESP_LOGE(TAG, "%s", msg);
            cJSON_AddItemToArray(warnings, cJSON_CreateString(msg));
            result = RESTORE_CHECK;
        }
        cJSON_ArrayForEach(o, old) if (cJSON_IsString(o)) macro_store(o->string, o->valuestring, true);
    }
    cJSON_Delete(old);
    free(names);
    app_notify();
    return result;
}

bool restore_check_quick(const cJSON *quick, cJSON *warnings)
{
    if (!quick->child) return true;
    char *names = macro_list();
    if (!names) {
        cJSON_AddItemToArray(warnings, cJSON_CreateString("could not check whether the macros of the quick starts exist"));
        return false;
    }
    bool ok = true;
    const cJSON *o;
    cJSON_ArrayForEach(o, quick) {
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "name"));
        const char *macro = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, "macro"));
        if (!name || !macro || !macro_name_valid(macro) || name_in_list(macro, names)) continue;
        char msg[120];
        snprintf(msg, sizeof(msg), "quick start %.39s: macro %s does not exist", name, macro);
        cJSON_AddItemToArray(warnings, cJSON_CreateString(msg));
        ok = false;
    }
    free(names);
    return ok;
}
