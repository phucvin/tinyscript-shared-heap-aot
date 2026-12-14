/* compile-linked: compiles a .ts/.js file to a --target wasm --no-link module.
 *
 * Usage:
 *   compile-linked [options] <input.ts> -o <output.wasm>
 *   compile-linked <input.ts> <output.wasm> [literal_base_hex]   (legacy positional form)
 *
 * Options:
 *   --linked                       Compile as a lazy shared-realm module (default base 0x60000000,
 *                                  auto-relocated at load time by ta_wasm_host_load_module).
 *   --primary                      Compile as primary (module 0) image (linked=false, base=0).
 *   --literal-base <hex>           Explicit literal_base (implies --linked when non-zero).
 *   --module-name <name>           Publish this module's exports onto globalThis.__modules[<name>]
 *                                  so other separately compiled modules can ES-import it.
 *   --external <name>[=<lib.ts>]   Treat imports from "./<name>" as external shared-realm imports
 *                                  (repeatable). If =<lib.ts> is given, exports are read from <lib.ts>
 *                                  (supporting `import * as ...`); otherwise imported names are
 *                                  extracted from <input.ts>.
 *   --release, --strip             Strip optional AOT metadata (tinyscript.sources, positions,
 *                                  bc-positions, and non-suspending tinyscript.bc entries).
 *   -o, --output <path>            Output .wasm path.
 *   --arity <n>                    Call arity (default 4).
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

enum { MAX_EXTERNALS = 16, MAX_NAMES = 64, MAX_NAME_LEN = 128 };

typedef struct {
    char names[MAX_NAMES][MAX_NAME_LEN];
    int count;
} name_list;

static void add_name(name_list *list, const char *start, size_t len)
{
    if (len == 0 || len >= MAX_NAME_LEN || list->count >= MAX_NAMES) return;
    for (int i = 0; i < list->count; ++i) {
        if (strlen(list->names[i]) == len && memcmp(list->names[i], start, len) == 0) return;
    }
    memcpy(list->names[list->count], start, len);
    list->names[list->count][len] = '\0';
    list->count++;
}

static bool is_ident_start(int c) { return isalpha(c) || c == '_' || c == '$'; }
static bool is_ident_char(int c) { return isalnum(c) || c == '_' || c == '$'; }

static const char *skip_ws_comments(const char *p)
{
    while (*p) {
        if (isspace((unsigned char)*p)) { ++p; continue; }
        if (p[0] == '/' && p[1] == '/') {
            p += 2;
            while (*p && *p != '\n') ++p;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) ++p;
            if (*p) p += 2;
            continue;
        }
        break;
    }
    return p;
}

static const char *match_kw(const char *p, const char *kw)
{
    size_t n = strlen(kw);
    if (strncmp(p, kw, n) == 0 && !is_ident_char((unsigned char)p[n])) return p + n;
    return NULL;
}

/* Extract top-level exported identifier names from a TypeScript/JS source. */
static void scan_exports(const char *src, name_list *out)
{
    const char *p = src;
    while (*p) {
        p = skip_ws_comments(p);
        if (!*p) break;
        const char *after = match_kw(p, "export");
        if (after) {
            const char *q = skip_ws_comments(after);
            const char *r;
            if ((r = match_kw(q, "async")) != NULL) q = skip_ws_comments(r);
            if ((r = match_kw(q, "function")) != NULL ||
                (r = match_kw(q, "class")) != NULL ||
                (r = match_kw(q, "const")) != NULL ||
                (r = match_kw(q, "let")) != NULL ||
                (r = match_kw(q, "var")) != NULL) {
                q = skip_ws_comments(r);
                if (is_ident_start((unsigned char)*q)) {
                    const char *id = q;
                    while (is_ident_char((unsigned char)*q)) ++q;
                    add_name(out, id, (size_t)(q - id));
                }
            } else if (*q == '{') {
                ++q;
                while (*q && *q != '}') {
                    q = skip_ws_comments(q);
                    if (is_ident_start((unsigned char)*q)) {
                        const char *id = q;
                        while (is_ident_char((unsigned char)*q)) ++q;
                        size_t id_len = (size_t)(q - id);
                        q = skip_ws_comments(q);
                        const char *as_kw = match_kw(q, "as");
                        if (as_kw) {
                            q = skip_ws_comments(as_kw);
                            id = q;
                            while (is_ident_char((unsigned char)*q)) ++q;
                            id_len = (size_t)(q - id);
                        }
                        add_name(out, id, id_len);
                    }
                    while (*q && *q != ',' && *q != '}') ++q;
                    if (*q == ',') ++q;
                }
            }
            p = after;
            continue;
        }
        /* Skip string literals or advance by token/char. */
        if (*p == '"' || *p == '\'' || *p == '`') {
            char quote = *p++;
            while (*p && *p != quote) {
                if (*p == '\\' && p[1]) p += 2;
                else ++p;
            }
            if (*p) ++p;
        } else if (is_ident_start((unsigned char)*p)) {
            while (is_ident_char((unsigned char)*p)) ++p;
        } else {
            ++p;
        }
    }
}

static bool specifier_matches_ext(const char *spec, size_t len, const char *ext_name)
{
    size_t elen = strlen(ext_name);
    if (len == elen && memcmp(spec, ext_name, elen) == 0) return true;
    if (len == elen + 2 && memcmp(spec, "./", 2) == 0 && memcmp(spec + 2, ext_name, elen) == 0) return true;
    if (len == elen + 5 && memcmp(spec, "./", 2) == 0 && memcmp(spec + 2, ext_name, elen) == 0 &&
        (memcmp(spec + 2 + elen, ".ts", 3) == 0 || memcmp(spec + 2 + elen, ".js", 3) == 0)) return true;
    return false;
}

/* Extract named imports for a given external module from the importer's source. */
static void scan_imports_for(const char *src, const char *ext_name, name_list *out)
{
    const char *p = src;
    while (*p) {
        p = skip_ws_comments(p);
        if (!*p) break;
        const char *after = match_kw(p, "import");
        if (after) {
            const char *q = skip_ws_comments(after);
            const char *brace_start = NULL, *brace_end = NULL;
            if (*q == '{') {
                brace_start = q + 1;
                while (*q && *q != '}') ++q;
                brace_end = q;
                if (*q == '}') ++q;
                q = skip_ws_comments(q);
                const char *from_kw = match_kw(q, "from");
                if (from_kw) {
                    q = skip_ws_comments(from_kw);
                    if (*q == '"' || *q == '\'') {
                        char quote = *q++;
                        const char *s = q;
                        while (*q && *q != quote) ++q;
                        if (specifier_matches_ext(s, (size_t)(q - s), ext_name)) {
                            const char *it = brace_start;
                            while (it < brace_end) {
                                it = skip_ws_comments(it);
                                if (it < brace_end && is_ident_start((unsigned char)*it)) {
                                    const char *id = it;
                                    while (it < brace_end && is_ident_char((unsigned char)*it)) ++it;
                                    add_name(out, id, (size_t)(it - id));
                                }
                                while (it < brace_end && *it != ',') ++it;
                                if (it < brace_end && *it == ',') ++it;
                            }
                        }
                    }
                }
            }
            p = after;
            continue;
        }
        if (*p == '"' || *p == '\'' || *p == '`') {
            char quote = *p++;
            while (*p && *p != quote) {
                if (*p == '\\' && p[1]) p += 2;
                else ++p;
            }
            if (*p) ++p;
        } else if (is_ident_start((unsigned char)*p)) {
            while (is_ident_char((unsigned char)*p)) ++p;
        } else {
            ++p;
        }
    }
}

/* Rewrite `import * as <alias> from "<ext>"` to `import { __ns as <alias> } from "<ext>"`
 * so namespace imports resolve directly to globalThis.__modules[<ext>] without emitting
 * a primary-only tinyscript.namespace descriptor in linked modules. */
static uint8_t *rewrite_namespace_imports(uint8_t *src, size_t *len_io, const char *ext_name)
{
    const char *s = (const char *)src;
    size_t cap = *len_io + 256;
    char *out = malloc(cap);
    if (!out) return src;
    size_t olen = 0;
    const char *p = s;
    while (*p) {
        const char *after = match_kw(p, "import");
        if (after && (p == s || !is_ident_char((unsigned char)p[-1]))) {
            const char *q = skip_ws_comments(after);
            if (*q == '*') {
                q = skip_ws_comments(q + 1);
                const char *as_kw = match_kw(q, "as");
                if (as_kw) {
                    q = skip_ws_comments(as_kw);
                    if (is_ident_start((unsigned char)*q)) {
                        const char *alias = q;
                        while (is_ident_char((unsigned char)*q)) ++q;
                        size_t alias_len = (size_t)(q - alias);
                        q = skip_ws_comments(q);
                        const char *from_kw = match_kw(q, "from");
                        if (from_kw) {
                            q = skip_ws_comments(from_kw);
                            if (*q == '"' || *q == '\'') {
                                char quote = *q++;
                                const char *spec = q;
                                while (*q && *q != quote) ++q;
                                if (*q == quote && specifier_matches_ext(spec, (size_t)(q - spec), ext_name)) {
                                    const char *end = q + 1;
                                    size_t need = 64 + alias_len + (size_t)(q - spec);
                                    if (olen + need >= cap) {
                                        cap = (olen + need) * 2;
                                        out = realloc(out, cap);
                                    }
                                    olen += (size_t)sprintf(out + olen, "import { __ns as %.*s } from \"%.*s\"",
                                                            (int)alias_len, alias, (int)(q - spec), spec);
                                    p = end;
                                    continue;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (olen + 2 >= cap) {
            cap *= 2;
            out = realloc(out, cap);
        }
        out[olen++] = *p++;
    }
    out[olen] = '\0';
    free(src);
    *len_io = olen;
    return (uint8_t *)out;
}

static uint8_t *read_whole_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        perror("fread");
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[sz] = 0;
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s [--linked | --primary] [--literal-base <hex>] [--module-name <name>]\n"
            "     [--external <name>[=<lib.ts>]]... [--release|--strip] [--arity <n>] <input.ts> -o <output.wasm>\n"
            "  %s <input.ts> <output.wasm> [literal_base_hex]\n",
            prog, prog);
}

/* -- WASM release stripper (drops sources, positions, and non-suspending tinyscript.bc) ------- */

static uint32_t rd_leb(const uint8_t *buf, size_t len, size_t *at)
{
    uint32_t v = 0, shift = 0;
    while (*at < len) {
        uint8_t b = buf[(*at)++];
        v |= (uint32_t)(b & 127u) << shift;
        if (!(b & 128u)) break;
        shift += 7;
    }
    return v;
}

static void wr_leb(uint8_t *dst, size_t *at, uint32_t v)
{
    do {
        uint8_t b = (uint8_t)(v & 127u);
        v >>= 7;
        if (v) b |= 128u;
        dst[(*at)++] = b;
    } while (v);
}

static size_t strip_wasm_release(const uint8_t *in, size_t in_len, uint8_t *out)
{
    if (in_len < 8) { memcpy(out, in, in_len); return in_len; }

    /* Pass 1: count imported functions, detect accessor/getter imports, and collect tinyscript.interpreted. */
    uint32_t import_funcs = 0;
    uint32_t interp_funcs[256];
    uint32_t interp_count = 0;
    bool has_accessor = false;
    size_t at = 8;
    while (at < in_len) {
        uint8_t id = in[at++];
        uint32_t sz = rd_leb(in, in_len, &at);
        size_t end = at + sz;
        if (id == 2) {
            uint32_t cnt = rd_leb(in, end, &at);
            for (uint32_t i = 0; i < cnt && at < end; ++i) {
                uint32_t ml = rd_leb(in, end, &at); at += ml;
                uint32_t nl = rd_leb(in, end, &at);
                const char *iname = (const char *)(in + at);
                at += nl;
                if (nl >= 8 && memcmp(iname, "accessor", 8) == 0) has_accessor = true;
                if (nl >= 15 && memcmp(iname, "define_accessor", 15) == 0) has_accessor = true;
                if (nl >= 13 && memcmp(iname, "property_init", 13) == 0) has_accessor = true;
                uint8_t kind = in[at++];
                if (kind == 0) { (void)rd_leb(in, end, &at); ++import_funcs; }
                else if (kind == 2) {
                    uint32_t flags = rd_leb(in, end, &at);
                    (void)rd_leb(in, end, &at);
                    if (flags & 1u) (void)rd_leb(in, end, &at);
                } else if (kind == 4) {
                    ++at; (void)rd_leb(in, end, &at);
                }
            }
        } else if (id == 0) {
            uint32_t nlen = rd_leb(in, end, &at);
            const char *name = (const char *)(in + at);
            at += nlen;
            if (nlen == 22 && memcmp(name, "tinyscript.interpreted", 22) == 0 && at < end && in[at++] == 1) {
                uint32_t slots = rd_leb(in, end, &at);
                for (uint32_t i = 0; i < slots && at < end; ++i) {
                    (void)rd_leb(in, end, &at);
                    (void)rd_leb(in, end, &at);
                }
                uint32_t fcnt = rd_leb(in, end, &at);
                for (uint32_t i = 0; i < fcnt && at < end; ++i) {
                    uint32_t fi = rd_leb(in, end, &at);
                    if (interp_count < 256) interp_funcs[interp_count++] = fi;
                }
            }
        }
        at = end;
    }

    /* Pass 2: copy sections, dropping sources/positions and filtering tinyscript.bc. */
    memcpy(out, in, 8);
    size_t out_at = 8;
    at = 8;
    while (at < in_len) {
        size_t sec_start = at;
        uint8_t id = in[at++];
        uint32_t sz = rd_leb(in, in_len, &at);
        size_t body_start = at;
        size_t end = body_start + sz;
        if (id == 0) {
            uint32_t nlen = rd_leb(in, end, &at);
            const char *name = (const char *)(in + at);
            at += nlen;
            if ((nlen == 18 && memcmp(name, "tinyscript.sources", 18) == 0) ||
                (nlen == 20 && memcmp(name, "tinyscript.positions", 20) == 0) ||
                (nlen == 23 && memcmp(name, "tinyscript.bc-positions", 23) == 0)) {
                at = end;
                continue;
            }
            if (nlen == 13 && memcmp(name, "tinyscript.bc", 13) == 0 && interp_count == 0 && !has_accessor) {
                /* Module has no suspending (async/generator) or accessor functions: drop tinyscript.bc. */
                at = end;
                continue;
            }
        }
        memcpy(out + out_at, in + sec_start, end - sec_start);
        out_at += end - sec_start;
        at = end;
    }
    return out_at;
}

int main(int argc, char **argv)
{
    const char *in_path = NULL;
    const char *out_path = NULL;
    const char *module_name = NULL;
    const char *externals[MAX_EXTERNALS] = {0};
    int ext_count = 0;
    uint32_t literal_base = 0;
    bool linked = false;
    bool linked_set = false;
    bool base_set = false;
    bool release_strip = false;
    uint32_t arity = 4;

    const char *pos[3] = {0};
    int pos_count = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--linked") == 0) {
            linked = true;
            linked_set = true;
        } else if (strcmp(argv[i], "--primary") == 0) {
            linked = false;
            linked_set = true;
            literal_base = 0;
        } else if (strcmp(argv[i], "--literal-base") == 0 && i + 1 < argc) {
            literal_base = (uint32_t)strtoul(argv[++i], NULL, 0);
            base_set = true;
            if (literal_base != 0) { linked = true; linked_set = true; }
        } else if (strcmp(argv[i], "--module-name") == 0 && i + 1 < argc) {
            module_name = argv[++i];
        } else if (strcmp(argv[i], "--external") == 0 && i + 1 < argc) {
            if (ext_count < MAX_EXTERNALS) externals[ext_count++] = argv[++i];
        } else if (strcmp(argv[i], "--release") == 0 || strcmp(argv[i], "--strip") == 0) {
            release_strip = true;
        } else if (strcmp(argv[i], "--arity") == 0 && i + 1 < argc) {
            arity = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        } else if (pos_count < 3) {
            pos[pos_count++] = argv[i];
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    if (pos_count >= 1) in_path = pos[0];
    if (!out_path && pos_count >= 2) out_path = pos[1];
    if (!base_set && pos_count >= 3) {
        literal_base = (uint32_t)strtoul(pos[2], NULL, 0);
        base_set = true;
        linked = literal_base != 0;
        linked_set = true;
    }
    if (linked && !base_set) literal_base = 0x60000000u; /* TA_LINKED_BASE */
    if (!linked_set && !base_set) {
        linked = false;
        literal_base = 0;
    }

    if (!in_path || !out_path) {
        usage(argv[0]);
        return 1;
    }

    size_t sz = 0;
    uint8_t *src = read_whole_file(in_path, &sz);
    if (!src) return 1;

    /* If --module-name is set, append a registration footer onto globalThis.__modules. */
    if (module_name) {
        name_list exps = {0};
        scan_exports((const char *)src, &exps);
        size_t extra_cap = 512 + (size_t)exps.count * 256;
        uint8_t *combined = malloc(sz + extra_cap);
        if (!combined) return 1;
        memcpy(combined, src, sz);
        free(src);
        char *w = (char *)combined + sz;
        w += sprintf(w, "\n;(() => {\n  const __g: any = globalThis;\n  if (!__g.__modules) __g.__modules = {};\n  __g.__modules[\"%s\"] = {\n", module_name);
        for (int i = 0; i < exps.count; ++i) {
            w += sprintf(w, "    %s: %s,\n", exps.names[i], exps.names[i]);
        }
        w += sprintf(w, "  };\n})();\n");
        src = combined;
        sz = (size_t)(w - (char *)combined);
    }

    /* Rewrite `import * as <alias> from "./<ext>"` for each --external before building sources. */
    for (int e = 0; e < ext_count; ++e) {
        const char *spec = externals[e];
        const char *eq = strchr(spec, '=');
        char ext_name[MAX_NAME_LEN];
        if (eq) {
            size_t nlen = (size_t)(eq - spec);
            if (nlen >= sizeof ext_name) nlen = sizeof ext_name - 1;
            memcpy(ext_name, spec, nlen);
            ext_name[nlen] = '\0';
        } else {
            snprintf(ext_name, sizeof ext_name, "%s", spec);
        }
        src = rewrite_namespace_imports(src, &sz, ext_name);
    }

    /* Build multi-source table: entry source + synthetic stubs for any --external modules. */
    ta_tinyscript_source sources[1 + MAX_EXTERNALS];
    sources[0] = (ta_tinyscript_source){
        .name = {(const uint8_t *)in_path, strlen(in_path)},
        .text = {src, sz},
    };
    uint32_t source_count = 1;

    /* Compute directory prefix of in_path so "./<name>" resolves to "<dir>/<name>.ts". */
    const char *last_slash = strrchr(in_path, '/');
    size_t dir_len = last_slash ? (size_t)(last_slash - in_path + 1) : 0;

    for (int e = 0; e < ext_count; ++e) {
        const char *spec = externals[e];
        const char *eq = strchr(spec, '=');
        char ext_name[MAX_NAME_LEN];
        const char *lib_path = NULL;
        if (eq) {
            size_t nlen = (size_t)(eq - spec);
            if (nlen >= sizeof ext_name) nlen = sizeof ext_name - 1;
            memcpy(ext_name, spec, nlen);
            ext_name[nlen] = '\0';
            lib_path = eq + 1;
        } else {
            snprintf(ext_name, sizeof ext_name, "%s", spec);
        }

        name_list names = {0};
        if (lib_path) {
            size_t lsz = 0;
            uint8_t *lsrc = read_whole_file(lib_path, &lsz);
            if (!lsrc) return 1;
            scan_exports((const char *)lsrc, &names);
            free(lsrc);
        } else {
            scan_imports_for((const char *)src, ext_name, &names);
        }

        char *vpath = malloc(dir_len + strlen(ext_name) + 8);
        if (!vpath) return 1;
        memcpy(vpath, in_path, dir_len);
        sprintf(vpath + dir_len, "%s.ts", ext_name);

        size_t stub_cap = 512 + (size_t)names.count * 128;
        char *stub = malloc(stub_cap);
        if (!stub) return 1;
        char *w = stub;
        w += sprintf(w,
                     "import { request } from \"tinyscript:host\";\n"
                     "const __g: any = globalThis;\n"
                     "if (!__g.__modules || !__g.__modules[\"%s\"]) {\n"
                     "  request(\"module.load\", [\"%s\"]);\n"
                     "}\n"
                     "const __m: any = __g.__modules[\"%s\"];\n"
                     "export const __ns: any = __m;\n",
                     ext_name, ext_name, ext_name);
        for (int i = 0; i < names.count; ++i) {
            if (strcmp(names.names[i], "__ns") == 0) continue;
            w += sprintf(w, "export const %s: any = __m.%s;\n", names.names[i], names.names[i]);
        }

        sources[source_count++] = (ta_tinyscript_source){
            .name = {(const uint8_t *)vpath, strlen(vpath)},
            .text = {(const uint8_t *)stub, (size_t)(w - stub)},
        };
    }

    size_t work_cap = 32u << 20;
    size_t out_cap = 4u << 20;
    uint8_t *work = malloc(work_cap);
    uint8_t *out = malloc(out_cap);
    if (!work || !out) return 1;

    ta_tinyscript_compile_request req = {
        .sources = sources,
        .source_count = source_count,
        .entry_source = 0,
        .target = TA_TINYSCRIPT_TARGET_WASM,
        .workspace = {work, work_cap, 0},
    };
    ta_tinyscript_compile_result res = {
        .image = {out, out_cap, 0},
    };
    ta_compile_call call = {
        .request = &req,
        .result = &res,
        .literal_base = literal_base,
        .arity = arity,
        .linked = linked,
    };
    ta_tinyscript_status status = ta_compile_resolved(&call);
    if (status != TA_TINYSCRIPT_OK) {
        fprintf(stderr, "compile failed: status=%u msg=%s\n", (unsigned)status,
                res.diagnostic.message ? res.diagnostic.message : "(none)");
        return 1;
    }

    const uint8_t *final_data = res.image.data;
    size_t final_len = res.image.length;
    uint8_t *stripped = NULL;
    if (release_strip) {
        stripped = malloc(res.image.length);
        if (!stripped) return 1;
        final_len = strip_wasm_release(res.image.data, res.image.length, stripped);
        final_data = stripped;
    }

    FILE *of = fopen(out_path, "wb");
    if (!of) { perror(out_path); return 1; }
    fwrite(final_data, 1, final_len, of);
    fclose(of);
    printf("Compiled %s -> %s (%zu bytes%s, literal_base=0x%x, linked=%d%s%s)\n",
           in_path, out_path, final_len, release_strip ? " stripped" : "",
           literal_base, linked ? 1 : 0,
           module_name ? ", module=" : "", module_name ? module_name : "");
    free(stripped);
    return 0;
}
