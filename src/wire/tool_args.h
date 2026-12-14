/* Tool arguments come from the model. Emit one JSON value on one physical
 * line for RPC and MCP stdio. Keep malformed inputs as strings for diagnostics;
 * callers must not dispatch them to MCP. */
#ifndef AGENTC_WIRE_TOOL_ARGS_H
#define AGENTC_WIRE_TOOL_ARGS_H

#include "wire.h"

static inline bool agentc_write_tool_args(AgcJsonW *w, const char *raw) {
    if (!raw || !*raw) {
        agentc_jsonw_raw(w, "{}", 2);
        return true;
    }
    AgcJsonArena *doc = agentc_json_arena_new(0);
    const AgcJson *args = agentc_json_parse_in(doc, raw, agentc_strlen(raw));
    bool valid = args && agentc_json_type(args) == AGENTC_JSON_OBJ;
    if (valid)
        agentc_json_emit(w, args);
    else
        agentc_jsonw_cstr(w, raw);
    agentc_json_arena_free(doc);
    return valid;
}

#endif
