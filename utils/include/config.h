#ifndef CONFIG_H
#define CONFIG_H

#include "system_context.h"

// Protection settings for a family of MCUs, read once at startup from one
// JSON file (the relay's first argument, e.g. configs/config_1.json):
//
//   {
//     "default50": { "pickup50": 50, "dropout50": 0.95 },
//     "default51": { "pickup51": 10, "tms": 0.5, "k": 0.14, "alpha": 0.02,
//                    "k_reset": 13.5 },
//     "mcus": [
//       { "id": 1 },
//       { "id": 2, "pickup50": 80, "tms": 0.3 }
//     ],
//     "fields": { "id": "id", "ts": "ts",
//                 "phases": [["rmsA", "rmsJanela.A"], "rmsB", "rmsC"] }
//   }
//
// "fields" says where the values are in a measurement packet (packets.h):
// each one a path, with '.' for nested objects, or a list of up to
// FIELD_ALTS alternatives tried in order. A key left out keeps its default
// ("id", "ts", "rmsA".."rmsC"). The id must be an integer and the ts integer
// microseconds; the phases are RMS amperes. A bad "fields" block (unknown or
// repeated key, bad path, not exactly 3 phases) is rejected whole: the
// built-in names are used.
//
// Every key is optional. A key left out of default50/default51 keeps its
// built-in value (default_params), and a key left out of an entry takes the
// file's default. MCUs with no entry use the file's defaults too.
//
// Validation is strict: one unknown, repeated, non-numeric or out-of-range
// key rejects the whole block or entry, and the reason is logged. A rejected
// default block means built-in values for that function; a rejected entry
// means file defaults for that MCU. An id that appears in more than one
// entry rejects all of them. Ranges: pickups, tms, k and alpha > 0,
// dropout50 in (0, 1], k_reset >= 0 (0 resets the 51 at once).
//
// A file that can't be read or isn't a JSON object leaves every MCU on the
// built-in defaults. Call before any thread that reads params starts.
// Returns the number of MCUs configured, or -1 if the file was unusable.
int load_config(systemContext* ctx, const char* path);

#endif
