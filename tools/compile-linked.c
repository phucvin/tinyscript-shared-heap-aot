/* compile-linked: compiles a .ts/.js file to a --target wasm --no-link module
 * with linked=true and a specified literal_base (e.g. 0x60000000, 0x60100000).
 * Usage: compile-linked <input.ts> <output.wasm> <literal_base_hex> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <input.ts> <output.wasm> <literal_base_hex>\n", argv[0]);
        return 1;
    }
    const char *in_path = argv[1];
    const char *out_path = argv[2];
    uint32_t literal_base = (uint32_t)strtoul(argv[3], NULL, 0);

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
        .arity = 4,
        .linked = literal_base != 0,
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
           in_path, out_path, res.image.length, literal_base, literal_base != 0);
    return 0;
}
