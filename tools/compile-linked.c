/* compile-linked: compiles a .ts/.js file to a --target wasm --no-link module.
 *
 * Usage:
 *   compile-linked [options] <input.ts> -o <output.wasm>
 *   compile-linked <input.ts> <output.wasm> [literal_base_hex]   (legacy positional form)
 *
 * Options:
 *   --linked                 Compile as a lazy shared-realm module (default base 0x60000000,
 *                            auto-relocated at load time by ta_wasm_host_load_module).
 *   --primary                Compile as primary (module 0) image (linked=false, base=0).
 *   --literal-base <hex>     Explicit literal_base (implies --linked when non-zero).
 *   -o, --output <path>      Output .wasm path.
 *   --arity <n>              Call arity (default 4).
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s [--linked | --primary] [--literal-base <hex>] [--arity <n>] <input.ts> -o <output.wasm>\n"
            "  %s <input.ts> <output.wasm> [literal_base_hex]\n",
            prog, prog);
}

int main(int argc, char **argv)
{
    const char *in_path = NULL;
    const char *out_path = NULL;
    uint32_t literal_base = 0;
    bool linked = false;
    bool linked_set = false;
    bool base_set = false;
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
    if (linked && !base_set) literal_base = 0x60000000u; /* TA_LINKED_BASE (auto-relocated at load time) */
    if (!linked_set && !base_set) {
        /* Default to --primary when neither --linked nor --literal-base is passed. */
        linked = false;
        literal_base = 0;
    }

    if (!in_path || !out_path) {
        usage(argv[0]);
        return 1;
    }

    FILE *f = fopen(in_path, "rb");
    if (!f) { perror(in_path); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *src = malloc((size_t)sz + 1);
    if (!src) return 1;
    if (fread(src, 1, (size_t)sz, f) != (size_t)sz) { perror("fread"); return 1; }
    src[sz] = 0;
    fclose(f);

    size_t work_cap = 32u << 20;
    size_t out_cap = 4u << 20;
    uint8_t *work = malloc(work_cap);
    uint8_t *out = malloc(out_cap);
    if (!work || !out) return 1;

    ta_tinyscript_source source = {
        .name = {(const uint8_t *)in_path, strlen(in_path)},
        .text = {src, (size_t)sz},
    };
    ta_tinyscript_compile_request req = {
        .sources = &source,
        .source_count = 1,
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

    FILE *of = fopen(out_path, "wb");
    if (!of) { perror(out_path); return 1; }
    fwrite(res.image.data, 1, res.image.length, of);
    fclose(of);
    printf("Compiled %s -> %s (%zu bytes, literal_base=0x%x, linked=%d)\n",
           in_path, out_path, res.image.length, literal_base, linked ? 1 : 0);
    return 0;
}
