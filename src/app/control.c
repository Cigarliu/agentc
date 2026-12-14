/* Stdio-only control plane. The owner serializes updates between submissions.
 * A managed selection is pinned until a new explicit update. Do not import
 * project instructions or user-directory skills into managed skill roots. */
#include "app/rpc_dispatch.h"
#include "core/policy.h"
#include "core/prompt.h"
#include "mcp.h"
#include "wire.h"

#define MAX_ROOTS 32
#define MAX_SKILLS 256

typedef struct AgcControl {
    u64 rev;
    AgcTool *allowed;
    size_t nallowed;
    AgcTool *selected;
    char *text, *effective;
    const char *mode;
    char *roots[MAX_ROOTS];
    size_t nroots, nskills;
    AgcSkill *skills;
    size_t skill_bytes;
} Control;

static void drop(AgcTool *tools, size_t n) {
    for (size_t i = 0; i < n; i++) {
        agentc_free((char *)tools[i].name);
        agentc_free((char *)tools[i].label);
        agentc_free((char *)tools[i].desc);
        agentc_free((char *)tools[i].params_json);
    }
    agentc_free(tools);
}

static AgcTool *retain(const AgcTool *tools, size_t n) {
    AgcTool *copy = n ? agentc_alloc(n * sizeof *copy) : NULL;
    for (size_t i = 0; i < n; i++) {
        copy[i] = tools[i];
        copy[i].name = agentc_strdup(tools[i].name);
        copy[i].label = tools[i].label ? agentc_strdup(tools[i].label) : NULL;
        copy[i].desc = tools[i].desc ? agentc_strdup(tools[i].desc) : NULL;
        copy[i].params_json = tools[i].params_json ? agentc_strdup(tools[i].params_json) : NULL;
    }
    return copy;
}

void agentc_control_open(AgcRpc *r) {
    Control *c = r->control = agentc_alloc(sizeof *c);
    c->nallowed = r->cfg.ntools;
    c->allowed = retain(r->cfg.tools, c->nallowed);
    c->mode = r->cfg.system ? "replace" : "default";
    c->text = agentc_strdup(r->cfg.system ? r->cfg.system : "");
}

static void clear_skills(Control *c) {
    for (size_t i = 0; i < c->nroots; i++) agentc_free(c->roots[i]);
    agentc_skills_free(c->skills, c->nskills);
}

void agentc_control_close(AgcRpc *r) {
    Control *c = r->control;
    if (!c) return;
    clear_skills(c);
    drop(c->allowed, c->nallowed);
    if (c->selected) drop(c->selected, r->cfg.ntools);
    agentc_free(c->text);
    agentc_free(c->effective);
    agentc_free(c);
    r->control = NULL;
}

static const char *string(const AgcJson *v) {
    size_t n = 0;
    const char *s = agentc_json_str(v, &n);
    return s && agentc_strlen(s) == n ? s : NULL;
}

static bool permitted(AgcRpc *r, const char *name) {
    Control *c = r->control;
    for (size_t i = 0; i < c->nallowed; i++)
        if (agentc_streq(c->allowed[i].name, name)) return true;
    if (!r->cfg.managed_mcp) return false;
    char prefix[64];
    int n = agentc_snprintf(prefix, sizeof prefix, "mcp__%s__", r->cfg.managed_mcp);
    return n > 0 && (size_t)n < sizeof prefix && agentc_strlen(name) > (size_t)n &&
           agentc_str_eq_cstr(name, (size_t)n, prefix);
}

static void status(AgcRpc *r, AgcBuf *out) {
    Control *c = r->control;
    size_t n, bytes = 0;
    const AgcTool *tools = agentc_agent_current_tools(r->base.agent, &n);
    AgcJsonW w;
    agentc_jsonw_init(&w, out);
    agentc_jsonw_set_ascii(&w, true);
    agentc_jsonw_obj(&w);
#define NUMBER(key, v) do { agentc_jsonw_key(&w, key); agentc_jsonw_u64(&w, (u64)(v)); } while (0)
    NUMBER("revision", c->rev);
    agentc_jsonw_key(&w, "mode");
    agentc_jsonw_cstr(&w, c->mode);
    agentc_jsonw_key(&w, "tools");
    agentc_jsonw_arr(&w);
    for (size_t i = 0; i < n; i++) {
        agentc_jsonw_cstr(&w, tools[i].name);
        bytes += agentc_strlen(tools[i].name);
        if (tools[i].desc) bytes += agentc_strlen(tools[i].desc);
        if (tools[i].params_json) bytes += agentc_strlen(tools[i].params_json);
    }
    agentc_jsonw_end(&w);
    agentc_jsonw_key(&w, "skills");
    agentc_jsonw_arr(&w);
    for (size_t i = 0; i < c->nskills; i++) agentc_jsonw_cstr(&w, c->skills[i].name);
    agentc_jsonw_end(&w);
    NUMBER("context_tokens", agentc_agent_context_tokens(r->base.agent));
    NUMBER("tool_bytes", bytes);
    NUMBER("skill_bytes", c->skill_bytes);
    NUMBER("system_bytes", r->cfg.system ? agentc_strlen(r->cfg.system) : 0);
    NUMBER("max_tokens", r->cfg.max_tokens);
    NUMBER("reserve", r->cfg.compact_reserve);
    NUMBER("keep", r->cfg.compact_keep);
    agentc_jsonw_key(&w, "auto_compact");
    agentc_jsonw_bool(&w, r->cfg.auto_compact);
    agentc_jsonw_end(&w);
#undef NUMBER
}

static const char *get_mode(const AgcJson *value, const char *fallback) {
    if (!value) return fallback;
    const char *v = string(value);
    if (!v) return NULL;
    if (agentc_streq(v, "compose")) return "compose";
    if (agentc_streq(v, "default")) return "default";
    if (agentc_streq(v, "append")) return "append";
    if (agentc_streq(v, "replace")) return "replace";
    return NULL;
}

static bool positive(const AgcJson *req, const char *key, i64 current, i64 *out) {
    if (!agentc_json_get(req, key)) { *out = current; return true; }
    *out = agentc_json_get_int(req, key, -1);
    return *out > 0 && *out <= 2147483647;
}

/* Caller supplies a complete desired tool table when changing membership.
 * Still apply the native trust policy. Supplying zero tools is meaningful. */
static const char *apply(AgcRpc *r, const AgcJson *req) {
    Control *c = r->control;
    Control next = {0};
    AgcBuf names = {0}, sys = {0};
    AgcTool *all = NULL, *selected = NULL;
    size_t nsel = 0;
    const char *err = "invalid capabilities";
    const AgcJson *tools = agentc_json_get(req, "tools");
    const AgcJson *roots = agentc_json_get(req, "skill_roots");
    const AgcJson *system = agentc_json_get(req, "system");
    const AgcJson *refresh = agentc_json_get(req, "refresh");
    const AgcJson *automatic = agentc_json_get(req, "auto_compact");
    const char *text = system ? string(system) : c->text;
    i64 limit, keep, reserve;
    if (agentc_json_get(req, "expected_revision") &&
        agentc_json_get_int(req, "expected_revision", -1) != (i64)c->rev) return "revision conflict";
    next.mode = get_mode(agentc_json_get(req, "mode"), system ? "replace" : c->mode);
    if (!next.mode || !text || agentc_strlen(text) > 65536 ||
        (tools && (agentc_json_type(tools) != AGENTC_JSON_ARR || agentc_json_len(tools) > 512)) ||
        (roots && (agentc_json_type(roots) != AGENTC_JSON_ARR || agentc_json_len(roots) > MAX_ROOTS)) ||
        (automatic && agentc_json_type(automatic) != AGENTC_JSON_TRUE &&
         agentc_json_type(automatic) != AGENTC_JSON_FALSE) ||
        !positive(req, "max_tokens", r->cfg.max_tokens, &limit) ||
        !positive(req, "keep", r->cfg.compact_keep, &keep) ||
        !positive(req, "reserve", r->cfg.compact_reserve, &reserve)) goto done;
    if ((!*text && (agentc_streq(next.mode, "replace") || agentc_streq(next.mode, "compose")))) goto done;
    size_t nr = roots ? agentc_json_len(roots) : c->nroots;
    for (size_t i = 0; i < nr; i++) {
        const char *p = roots ? string(agentc_json_at(roots, i)) : c->roots[i];
        if (!p || !*p || agentc_strlen(p) > 2048) goto done;
        next.roots[next.nroots++] = agentc_strdup(p);
    }
    if (agentc_streq(next.mode, "compose") || agentc_streq(next.mode, "append")) {
        next.nskills = agentc_skills_from_roots((const char *const *)next.roots, nr,
                                               &next.skills, MAX_SKILLS + 1);
        if (next.nskills > MAX_SKILLS) goto done;
    }
    if (agentc_json_get(req, "skill_count") &&
        (i64)next.nskills != agentc_json_get_int(req, "skill_count", -1)) goto done;
    size_t current_n;
    const AgcTool *current = agentc_agent_current_tools(r->base.agent, &current_n);
    size_t n = tools ? agentc_json_len(tools) : current_n;
    for (size_t i = 0; i < n; i++) {
        const char *name = tools ? string(agentc_json_at(tools, i)) : current[i].name;
        if (!name || !*name || agentc_strlen(name) > 256 || !permitted(r, name)) {
            err = "inactive tool";
            goto done;
        }
        for (const char *p = name; *p; p++) if (*p == ',' || (u8)*p <= 32) goto done;
        if (i) agentc_buf_byte(&names, ',');
        agentc_buf_cstr(&names, name);
    }
    agentc_buf_byte(&names, 0);
    if (refresh) {
        const char *server = string(refresh);
        if (!server || !*server || agentc_mcp_refresh_tools(server)) {
            err = "MCP refresh failed";
            goto done;
        }
    }
    size_t navail = agentc_ext_tools(NULL, 0);
    all = agentc_alloc((navail + 1) * sizeof *all);
    navail = agentc_ext_tools(all, navail);
    ToolPolicy policy = {.tools_flag = (const char *)names.p};
    if (agentc_policy_apply(all, navail, &policy, false, &selected, &nsel) || nsel != n) {
        err = "inactive tool";
        goto done;
    }
    if (agentc_streq(next.mode, "append")) {
        char *base = agentc_prompt_build(selected, nsel);
        if (base) agentc_buf_cstr(&sys, base);
        agentc_free(base);
        agentc_buf_byte(&sys, '\n');
    }
    if (!agentc_streq(next.mode, "default")) {
        agentc_buf_cstr(&sys, text);
        size_t start = sys.len;
        agentc_prompt_add_skills(&sys, next.skills, next.nskills);
        next.skill_bytes = sys.len - start;
        if (sys.len > 262144) goto done;
        agentc_buf_byte(&sys, 0);
        next.effective = (char *)sys.p;
        sys = (AgcBuf){0};
    }
    next.text = agentc_strdup(text);
    next.selected = retain(selected, nsel);
    next.allowed = c->allowed;
    next.nallowed = c->nallowed;
    next.rev = c->rev + 1;
    agentc_agent_set_recompose(r->base.agent, NULL, NULL);
    agentc_agent_set_tools(r->base.agent, selected, nsel);
    agentc_agent_set_system(r->base.agent, next.effective);
    clear_skills(c);
    if (c->selected) drop(c->selected, r->cfg.ntools);
    agentc_free(c->text);
    agentc_free(c->effective);
    *c = next;
    r->cfg.recompose = NULL;
    r->cfg.tools = c->selected;
    r->cfg.ntools = nsel;
    r->cfg.system = c->effective;
    r->cfg.max_tokens = limit;
    r->cfg.compact_keep = (u32)keep;
    r->cfg.compact_reserve = (u32)reserve;
    r->cfg.auto_compact = agentc_json_get_bool(req, "auto_compact", r->cfg.auto_compact);
    agentc_agent_set_max_tokens(r->base.agent, limit);
    agentc_agent_set_auto_compact(r->base.agent, r->cfg.auto_compact);
    agentc_agent_set_compact_limits(r->base.agent, (u32)reserve, (u32)keep);
    err = NULL;
done:
    if (err) clear_skills(&next);
    agentc_free(all);
    agentc_free(selected);
    agentc_buf_free(&names);
    agentc_buf_free(&sys);
    return err;
}

bool agentc_control_dispatch(AgcRpc *r, const AgcJson *req, const char *cmd) {
    bool read = agentc_streq(cmd, "get_capabilities") || agentc_streq(cmd, "list_tools") ||
                agentc_streq(cmd, "list_skills") || agentc_streq(cmd, "get_context_usage");
    if (!read && !agentc_streq(cmd, "apply_capabilities") && !agentc_streq(cmd, "set_active_tools") &&
        !agentc_streq(cmd, "set_system_prompt") && !agentc_streq(cmd, "refresh_mcp") &&
        !agentc_streq(cmd, "update_settings") && !agentc_streq(cmd, "reload_skills")) return false;
    const char *err = NULL;
    if (!read) {
        if (r->running) err = "busy: turn in progress";
        else if ((agentc_streq(cmd, "set_system_prompt") && !agentc_json_get(req, "system")) ||
                 (agentc_streq(cmd, "set_active_tools") && !agentc_json_get(req, "tools")) ||
                 (agentc_streq(cmd, "refresh_mcp") && !agentc_json_get(req, "refresh")))
            err = "invalid capabilities";
        else err = apply(r, req);
    }
    AgcBuf out = {0};
    if (!err) status(r, &out);
    agentc_rpc_respond(r, req, cmd, !err, (const char *)out.p, out.len, err);
    agentc_buf_free(&out);
    return true;
}
