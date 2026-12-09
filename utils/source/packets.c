#include <inttypes.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <cJSON.h>

#include "packets.h"

// JSON keys of the phase currents in the event packet, in phase order. They
// match the default input fields, so a consumer reads both packet kinds the
// same way; the input names can be changed in the config (default_fields).
static const char* const PHASE_KEYS[NPHASES] = { "rmsA", "rmsB", "rmsC" };
static const char PHASE_NAMES[NPHASES] = { 'A', 'B', 'C' };

// "AC" for mask 0b101, "" for 0. out must hold NPHASES + 1 chars.
static void phase_string(uint8_t mask, char* out){
    int n = 0;
    for(int i = 0; i < NPHASES; ++i)
        if(mask & (1u << i))
            out[n++] = PHASE_NAMES[i];
    out[n] = '\0';
}

int serialize_packet(char* buffer, size_t len, struct output_packet outp){
    char ph50[NPHASES + 1], ph51[NPHASES + 1];
    phase_string(outp.phases50, ph50);
    phase_string(outp.phases51, ph51);
    // "current" is the largest phase current: consumers of the single-phase
    // format still get the value that matters for the trip.
    current imax = outp.x[0];
    for(int i = 1; i < NPHASES; ++i)
        imax = fmax(imax, outp.x[i]);
    // One line, fixed key order. "result50"/"result51" keep their old
    // meaning (state of each function) for consumers of the first format.
    int sz = snprintf(
        buffer, len,
        "{\"tipo\":\"protection_event\",\"mcu_id\":%d,\"ts\":%" PRId64 ","
        "\"function\":%d,\"event\":\"%s\",\"trip\":%s,"
        "\"result50\":%d,\"result51\":%d,"
        "\"phases50\":\"%s\",\"phases51\":\"%s\","
        "\"current\":%.6g,\"%s\":%.6g,\"%s\":%.6g,\"%s\":%.6g,"
        "\"seq\":%" PRIu32 ",\"retx\":%u}",
        outp.mcu_id, (int64_t)outp.ts,
        (int)outp.function, outp.event == EVENT_START ? "start" : "end",
        (outp.tripped50 || outp.tripped51) ? "true" : "false",
        outp.tripped50, outp.tripped51, ph50, ph51,
        imax, PHASE_KEYS[0], outp.x[0], PHASE_KEYS[1], outp.x[1],
        PHASE_KEYS[2], outp.x[2],
        outp.seq, (unsigned)outp.retx
    );
    // snprintf returns the length it *wanted* to write; a caller that sends
    // that many bytes would read past the buffer.
    if(sz < 0 || (size_t)sz >= len)
        return -1;
    return sz;
}

static bool get_int32(const cJSON* item, int32_t* out){
    if(!cJSON_IsNumber(item))
        return false;
    double v = item->valuedouble;
    if(!isfinite(v) || v != floor(v) || v < INT32_MIN || v > INT32_MAX)
        return false;
    *out = (int32_t)v;
    return true;
}

// JSON numbers are doubles: integers are exact only up to 2^53.
#define JSON_INT_MAX 9007199254740992.0

static bool get_int64(const cJSON* item, int64_t* out){
    if(!cJSON_IsNumber(item))
        return false;
    double v = item->valuedouble;
    if(!isfinite(v) || v != floor(v) || v < -JSON_INT_MAX || v > JSON_INT_MAX)
        return false;
    *out = (int64_t)v;
    return true;
}

const struct packet_fields default_fields = {
    .id = { 1, { "id" } },
    .ts = { 1, { "ts" } },
    .phase = { { 1, { "rmsA" } }, { 1, { "rmsB" } }, { 1, { "rmsC" } } },
};

void field_spec_str(const struct field_spec* f, char* out, size_t len){
    size_t used = 0;
    out[0] = '\0';
    for(int i = 0; i < f->n && used < len; ++i){
        int w = snprintf(out + used, len - used, "%s%s", i ? "|" : "", f->path[i]);
        if(w < 0)
            break;
        used += (size_t)w;
    }
}

// The item at a dotted path, or NULL.
static const cJSON* at_path(const cJSON* json, const char* path){
    char key[FIELD_PATH_MAX];
    const cJSON* item = json;
    while(item != NULL){
        const char* dot = strchr(path, '.');
        size_t n = dot ? (size_t)(dot - path) : strlen(path);
        if(n >= sizeof(key))
            return NULL;
        memcpy(key, path, n);
        key[n] = '\0';
        item = cJSON_GetObjectItemCaseSensitive(item, key);
        if(dot == NULL)
            return item;
        path = dot + 1;
    }
    return NULL;
}

// The first alternative present in the packet, or NULL.
static const cJSON* find(const cJSON* json, const struct field_spec* f){
    for(int i = 0; i < f->n; ++i){
        const cJSON* item = at_path(json, f->path[i]);
        if(item != NULL)
            return item;
    }
    return NULL;
}

bool parse_packet_data(
    const char *buffer,
    size_t len,
    const struct packet_fields* fields,
    struct packet_data *pkt
) {
    cJSON *json = cJSON_ParseWithLength(buffer, len);
    if (json == NULL)
        return false;

    int32_t mcu_id;
    int64_t ts;
    bool ok = get_int32(find(json, &fields->id), &mcu_id)
           && get_int64(find(json, &fields->ts), &ts);

    current x[NPHASES];
    for(int i = 0; ok && i < NPHASES; ++i){
        const cJSON *jx = find(json, &fields->phase[i]);
        ok = cJSON_IsNumber(jx) && isfinite(jx->valuedouble);
        if(ok)
            x[i] = jx->valuedouble;
    }

    if (ok) {
        *pkt = (struct packet_data){ .mcu_id = mcu_id, .ts = ts };
        memcpy(pkt->x, x, sizeof(x));
    }

    cJSON_Delete(json);
    return ok;
}
