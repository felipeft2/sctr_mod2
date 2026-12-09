#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cJSON.h>

#include "config.h"
#include "functions.h"

// Config files are a few KB; anything far larger is a wrong path.
#define CONFIG_MAX_BYTES (1 << 20)

enum key_group { G50 = 1u << 0, G51 = 1u << 1 };

static bool positive(double v){ return v > 0.0; }
static bool non_negative(double v){ return v >= 0.0; }
static bool ratio(double v){ return v > 0.0 && v <= 1.0; }

// Every parameter is a double (current and tms are typedefs of double), so
// one table describes them all. Names match relay_model.Params.
static const struct key_def {
    const char* name;
    size_t offset;
    unsigned group;
    bool (*valid)(double);
    const char* rule;
} KEYS[] = {
    { "pickup50",  offsetof(function_params, params50.pickup_current), G50, positive,     "> 0" },
    { "dropout50", offsetof(function_params, params50.dropout_ratio),  G50, ratio,        "in (0, 1]" },
    { "pickup51",  offsetof(function_params, params51.pickup_current), G51, positive,     "> 0" },
    { "tms",       offsetof(function_params, params51.tmsetting),      G51, positive,     "> 0" },
    { "k",         offsetof(function_params, params51.k),              G51, positive,     "> 0" },
    { "alpha",     offsetof(function_params, params51.alpha),          G51, positive,     "> 0" },
    { "k_reset",   offsetof(function_params, params51.k_reset),        G51, non_negative, ">= 0" },
};
#define NKEYS (sizeof(KEYS) / sizeof(KEYS[0]))

static double* field(function_params* p, size_t offset){
    return (double*)((char*)p + offset);
}

// Applies the keys of obj (allowed: those in `groups`, plus "id" when
// allow_id) on top of *out. On the first bad key it logs why, prefixed with
// `what`, and returns false with *out unchanged.
static bool apply_keys(const cJSON* obj, unsigned groups, bool allow_id,
                       function_params* out, const char* what){
    if(!cJSON_IsObject(obj)){
        LOGC("%s: not a JSON object", what);
        return false;
    }
    function_params p = *out;
    bool seen[NKEYS] = { false };
    bool seen_id = false;
    const cJSON* item;
    cJSON_ArrayForEach(item, obj){
        const char* name = item->string;
        if(allow_id && strcmp(name, "id") == 0){
            // cJSON keeps repeated keys; only the first would be read.
            if(seen_id){
                LOGC("%s: \"id\" appears twice", what);
                return false;
            }
            seen_id = true;
            continue;
        }
        size_t k = 0;
        while(k < NKEYS && !((KEYS[k].group & groups) && strcmp(name, KEYS[k].name) == 0))
            ++k;
        if(k == NKEYS){
            LOGC("%s: unknown key \"%s\"", what, name);
            return false;
        }
        if(seen[k]){
            LOGC("%s: \"%s\" appears twice", what, name);
            return false;
        }
        seen[k] = true;
        if(!cJSON_IsNumber(item)){
            LOGC("%s: \"%s\" is not a number", what, name);
            return false;
        }
        double v = item->valuedouble;
        if(!isfinite(v) || !KEYS[k].valid(v)){
            LOGC("%s: \"%s\" = %g, must be %s", what, name, v, KEYS[k].rule);
            return false;
        }
        *field(&p, KEYS[k].offset) = v;
    }
    *out = p;
    return true;
}

// The entry's "id": a non-negative integer (EMPTY_SLOT_ID is -1).
static bool get_id(const cJSON* entry, int* out){
    const cJSON* jid = cJSON_GetObjectItemCaseSensitive(entry, "id");
    if(!cJSON_IsNumber(jid))
        return false;
    double v = jid->valuedouble;
    if(!isfinite(v) || v != floor(v) || v < 0 || v > INT32_MAX)
        return false;
    *out = (int)v;
    return true;
}

// One path: non-empty, shorter than FIELD_PATH_MAX, and no empty segment
// ("a..b", ".a", "a.").
static bool valid_path(const char* path){
    size_t n = strlen(path);
    if(n == 0 || n >= FIELD_PATH_MAX || path[0] == '.' || path[n - 1] == '.')
        return false;
    return strstr(path, "..") == NULL;
}

// A field: a path, or a list of 1..FIELD_ALTS alternative paths.
static bool get_field(const cJSON* item, struct field_spec* out, const char* what){
    struct field_spec f = { 0 };
    if(cJSON_IsString(item)){
        if(!valid_path(item->valuestring)){
            LOGC("fields: %s: bad path \"%s\"", what, item->valuestring);
            return false;
        }
        strcpy(f.path[f.n++], item->valuestring);
        *out = f;
        return true;
    }
    if(!cJSON_IsArray(item) || cJSON_GetArraySize(item) < 1
       || cJSON_GetArraySize(item) > FIELD_ALTS){
        LOGC("fields: %s must be a path or a list of 1 to %d paths", what, FIELD_ALTS);
        return false;
    }
    const cJSON* alt;
    cJSON_ArrayForEach(alt, item){
        if(!cJSON_IsString(alt) || !valid_path(alt->valuestring)){
            LOGC("fields: %s: every alternative must be a non-empty path "
                 "of fewer than %d characters", what, FIELD_PATH_MAX);
            return false;
        }
        strcpy(f.path[f.n++], alt->valuestring);
    }
    *out = f;
    return true;
}

// The "fields" block. All or nothing, like the other blocks: on the first
// error it logs why and returns false with *out unchanged.
static bool get_fields(const cJSON* obj, struct packet_fields* out){
    if(!cJSON_IsObject(obj)){
        LOGC("fields: not a JSON object");
        return false;
    }
    struct packet_fields f = *out;
    bool seen_id = false, seen_ts = false, seen_ph = false;
    const cJSON* item;
    cJSON_ArrayForEach(item, obj){
        const char* name = item->string;
        bool* seen = strcmp(name, "id") == 0 ? &seen_id
                   : strcmp(name, "ts") == 0 ? &seen_ts
                   : strcmp(name, "phases") == 0 ? &seen_ph : NULL;
        if(seen == NULL){
            LOGC("fields: unknown key \"%s\"", name);
            return false;
        }
        if(*seen){
            LOGC("fields: \"%s\" appears twice", name);
            return false;
        }
        *seen = true;
        if(seen == &seen_id && !get_field(item, &f.id, "id"))
            return false;
        if(seen == &seen_ts && !get_field(item, &f.ts, "ts"))
            return false;
        if(seen == &seen_ph){
            if(!cJSON_IsArray(item) || cJSON_GetArraySize(item) != NPHASES){
                LOGC("fields: \"phases\" must be a list of %d fields (A, B, C)", NPHASES);
                return false;
            }
            static const char* const names[NPHASES] = { "phases[0]", "phases[1]", "phases[2]" };
            for(int i = 0; i < NPHASES; ++i)
                if(!get_field(cJSON_GetArrayItem(item, i), &f.phase[i], names[i]))
                    return false;
        }
    }
    *out = f;
    return true;
}

static void log_fields(const struct packet_fields* f){
    char id[160], ts[160], ph[NPHASES][160];
    field_spec_str(&f->id, id, sizeof(id));
    field_spec_str(&f->ts, ts, sizeof(ts));
    for(int i = 0; i < NPHASES; ++i)
        field_spec_str(&f->phase[i], ph[i], sizeof(ph[i]));
    LOGC("fields: id=%s ts=%s A=%s B=%s C=%s", id, ts, ph[0], ph[1], ph[2]);
}

static void log_params(const char* who, function_params p){
    LOGC("%s: 50 pickup50=%g dropout50=%g | 51 pickup51=%g tms=%g k=%g alpha=%g k_reset=%g",
         who, p.params50.pickup_current, p.params50.dropout_ratio,
         p.params51.pickup_current, p.params51.tmsetting,
         p.params51.k, p.params51.alpha, p.params51.k_reset);
}

// Whole file into a NUL-terminated buffer, or NULL (errno set).
static char* read_file(const char* path){
    FILE* f = fopen(path, "rb");
    if(f == NULL)
        return NULL;
    char* buf = malloc(CONFIG_MAX_BYTES + 1);
    if(buf == NULL){
        fclose(f);
        errno = ENOMEM;
        return NULL;
    }
    size_t n = fread(buf, 1, CONFIG_MAX_BYTES + 1, f);
    int err = ferror(f) ? EIO : (n > CONFIG_MAX_BYTES ? EFBIG : 0);
    fclose(f);
    if(err != 0){
        free(buf);
        errno = err;
        return NULL;
    }
    buf[n] = '\0';
    return buf;
}

struct entry {
    int id;
    bool has_id;
    bool ok;
    function_params params;
};

int load_config(systemContext* ctx, const char* path){
    char* text = read_file(path);
    if(text == NULL){
        LOGC("cannot read %s: %s; every MCU uses the built-in defaults", path, strerror(errno));
        return -1;
    }
    cJSON* root = cJSON_Parse(text);
    if(root == NULL || !cJSON_IsObject(root)){
        // Main thread, before the workers start: cJSON's global error
        // pointer is safe to read here.
        const char* at = root == NULL ? cJSON_GetErrorPtr() : NULL;
        LOGC("%s is not a JSON object%s%ld; every MCU uses the built-in defaults",
             path, at ? ": syntax error at byte " : "", at ? (long)(at - text) : 0L);
        cJSON_Delete(root);
        free(text);
        return -1;
    }

    function_params fallback = default_params;
    const cJSON* d50 = NULL;
    const cJSON* d51 = NULL;
    const cJSON* mcus = NULL;
    const cJSON* jfields = NULL;
    const cJSON* item;
    cJSON_ArrayForEach(item, root){
        if(strcmp(item->string, "default50") == 0)      d50 = item;
        else if(strcmp(item->string, "default51") == 0) d51 = item;
        else if(strcmp(item->string, "mcus") == 0)      mcus = item;
        else if(strcmp(item->string, "fields") == 0)    jfields = item;
        else LOGC("%s: ignoring unknown top-level key \"%s\"", path, item->string);
    }
    struct packet_fields fields = default_fields;
    if(jfields != NULL && !get_fields(jfields, &fields)){
        LOGC("fields ignored: the built-in field names are used");
        fields = default_fields;
    }
    if(d50 != NULL && !apply_keys(d50, G50, false, &fallback, "default50"))
        LOGC("default50 ignored: the built-in 50 defaults are used");
    if(d51 != NULL && !apply_keys(d51, G51, false, &fallback, "default51"))
        LOGC("default51 ignored: the built-in 51 defaults are used");

    int n = 0;
    if(mcus == NULL)
        LOGC("%s has no \"mcus\" list: every MCU uses the file defaults", path);
    else if(!cJSON_IsArray(mcus))
        LOGC("\"mcus\" is not a list: every MCU uses the file defaults");
    else
        n = cJSON_GetArraySize(mcus);

    struct entry* entries = n > 0 ? calloc((size_t)n, sizeof(*entries)) : NULL;
    if(n > 0 && entries == NULL){
        LOGC("out of memory: every MCU uses the file defaults");
        n = 0;
    }

    int i = 0;
    const cJSON* list = n > 0 ? mcus : NULL;
    cJSON_ArrayForEach(item, list){
        struct entry* e = &entries[i];
        char what[64];
        if(!cJSON_IsObject(item) || !get_id(item, &e->id)){
            LOGC("mcus[%d]: no \"id\" that is a non-negative integer; entry ignored", i);
            ++i;
            continue;
        }
        e->has_id = true;
        snprintf(what, sizeof(what), "mcus[%d] (id %d)", i, e->id);
        e->params = fallback;
        e->ok = apply_keys(item, G50 | G51, true, &e->params, what);
        if(!e->ok)
            LOGC("%s ignored: MCU %d uses the file defaults", what, e->id);
        ++i;
    }

    // An id in two entries, valid or not: there's no telling which one was
    // meant, and a typo in one copy must not let the other win silently.
    for(i = 0; i < n; ++i){
        if(!entries[i].has_id)
            continue;
        int count = 0, first = i;
        for(int j = 0; j < n; ++j){
            if(entries[j].has_id && entries[j].id == entries[i].id){
                ++count;
                if(j < first)
                    first = j;
            }
        }
        if(count < 2)
            continue;
        if(first == i)
            LOGC("id %d appears in %d entries: all of them are ignored, "
                 "MCU %d uses the file defaults", entries[i].id, count, entries[i].id);
        entries[i].ok = false;
    }

    int configured = 0, rejected = 0;
    pthread_mutex_lock(&ctx->params_lock);
    ctx->fallback_params = fallback;
    ctx->fields = fields;
    for(i = 0; i < MAXWORKERS; ++i){
        ctx->predefined_worker_params[i].id = EMPTY_SLOT_ID;
        ctx->predefined_worker_params[i].params = fallback;
    }
    for(i = 0; i < n; ++i){
        if(!entries[i].ok){
            ++rejected;
            continue;
        }
        if(configured == MAXWORKERS){
            LOGC("more than %d MCUs: id %d ignored, it uses the file defaults",
                 MAXWORKERS, entries[i].id);
            ++rejected;
            continue;
        }
        ctx->predefined_worker_params[configured].id = entries[i].id;
        ctx->predefined_worker_params[configured].params = entries[i].params;
        ++configured;
    }
    pthread_mutex_unlock(&ctx->params_lock);

    log_fields(&fields);
    log_params("defaults", fallback);
    for(i = 0; i < configured; ++i){
        char who[32];
        snprintf(who, sizeof(who), "id %d", ctx->predefined_worker_params[i].id);
        log_params(who, ctx->predefined_worker_params[i].params);
    }
    LOGC("loaded %s: %d MCUs configured, %d entries rejected", path, configured, rejected);

    free(entries);
    cJSON_Delete(root);
    free(text);
    return configured;
}
