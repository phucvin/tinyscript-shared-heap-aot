/* tinyscript-runtime.wasm: the freestanding runtime compiled for wasm32, linked by an external
 * WebAssembly engine with a module compiled for it (--target wasm, docs/wasm-host.md).
 *
 * The engine runs the program's code. Each intrinsic the module imports is exported here under its
 * name (exports.inc, written by tools/wasm-runtime/generate.c from the intrinsic table); it pushes
 * its operands on the executor's value stack, runs the intrinsic as the run loop does
 * (ta_step_intrinsic) and returns its result. A JavaScript value thrown by an intrinsic leaves as
 * the exception tag tinyscript.exception, which the module's try_table catches. */
#include "builtin.h"
#include "runtime.h"

/* -- Memory ----------------------------------------------------------------------------------- */

/* What the compiler may call for a copy or a fill it lowers to a call. */
void *memcpy(void *destination, const void *source, size_t count);
void *memmove(void *destination, const void *source, size_t count);
void *memset(void *destination, int value, size_t count);
int memcmp(const void *left, const void *right, size_t count);

void *memcpy(void *destination, const void *source, size_t count)
{
    __builtin_memmove(destination, source, count); /* bulk memory: overlap-safe. */
    return destination;
}

void *memmove(void *destination, const void *source, size_t count)
{
    __builtin_memmove(destination, source, count);
    return destination;
}

void *memset(void *destination, int value, size_t count)
{
    __builtin_memset(destination, value, count);
    return destination;
}

int memcmp(const void *left, const void *right, size_t count)
{
    const unsigned char *a = left, *b = right;
    for (size_t i = 0; i < count; ++i)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

enum { TA_HOST_PAGE = 65536, TA_HOST_CLASSES = 32, TA_HOST_SMALLEST = 4 /* 16 bytes */ };

/* Blocks by power-of-two size class, carved from memory the module grows; a released block goes
 * on its class's free list. The executor's allocator gives each release the size it allocated. */
static struct {
    uint8_t *next, *end;
    void *free[TA_HOST_CLASSES];
} ta_host_memory;

static unsigned ta_host_class(size_t size)
{
    unsigned power = TA_HOST_SMALLEST;
    while (((size_t)1 << power) < size) ++power;
    return power;
}

static void *ta_host_allocate(void *context, size_t size, size_t align)
{
    (void)context;
    (void)align; /* At most 8; every class is a multiple of 16 from a 16-aligned start. */
    unsigned power = ta_host_class(size ? size : 1);
    if (power >= TA_HOST_CLASSES) return NULL;
    void *block = ta_host_memory.free[power];
    if (block) {
        ta_host_memory.free[power] = *(void **)block;
        return block;
    }
    size_t bytes = (size_t)1 << power;
    if ((size_t)(ta_host_memory.end - ta_host_memory.next) < bytes) {
        size_t pages = (bytes + TA_HOST_PAGE - 1) / TA_HOST_PAGE;
        size_t old = __builtin_wasm_memory_grow(0, pages);
        if (old == SIZE_MAX) return NULL;
        uint8_t *start = (uint8_t *)(old * TA_HOST_PAGE);
        if (ta_host_memory.end != start) ta_host_memory.next = start; /* The tail before it stays unused. */
        ta_host_memory.end = start + pages * TA_HOST_PAGE;
    }
    block = ta_host_memory.next;
    ta_host_memory.next += bytes;
    return block;
}

static void ta_host_release(void *context, void *pointer, size_t size)
{
    (void)context;
    if (!pointer) return;
    unsigned power = ta_host_class(size ? size : 1);
    *(void **)pointer = ta_host_memory.free[power];
    ta_host_memory.free[power] = pointer;
}

static const ta_tinyscript_allocator ta_host_allocator = {NULL, ta_host_allocate, ta_host_release};

/* -- Throwing (throw.s) ----------------------------------------------------------------------- */

/* Throws tinyscript.exception with the value's bits: the module's try_table catches it, as it
 * catches its own throw. */
_Noreturn void ta_wasm_throw(uint64_t bits, uint32_t stack);
uint32_t ta_wasm_stack_pointer(void);
uint32_t ta_wasm_stack_top(void);

/* -- The session -------------------------------------------------------------------------------- */

enum {
    TA_HOST_EXECUTOR_BYTES = 384 * 1024,
    TA_HOST_TRANSPORT_BYTES = 64 * 1024,
    /* The realm's heap, fixed: a heap from the allocator settles where an allocation overflowed, at
     * the next safe point of a nested run, where the runtime cannot collect (only at an intrinsic's
     * entry, ta_host_poll, docs/wasm-host.md, collection). Pages are touched only as the heap fills
     * them. */
    TA_HOST_HEAP_BYTES = 256 * 1024 * 1024,
    TA_HOST_NO_SLOT = 0xffff,
    TA_HOST_COLLECT_BYTES = 8 * 1024 * 1024, /* The least growth of the heap that collects (ta_host_collect). */
    /* The shadow stack's region: frames hold a function's live locals and the values below its
     * calls, a fraction of what the engine's own stack (under 1 MiB in Node.js) holds for them. */
    TA_HOST_SHADOW_BYTES = 16 * 1024 * 1024,
    TA_HOST_SECONDARY_SHADOW_BYTES = 1 * 1024 * 1024,
    TA_HOST_MAX_MODULES = 16,
    TA_HOST_MAX_PINS = 64,
};

typedef struct {
    bool loaded;
    uint32_t literal_base;
    const ta_tinyscript_program *code;
    const ta_tinyscript_module *runtime_mod;
    uint8_t *image;
    size_t image_bytes;
    ta_binary64 *globals;
    size_t globals_bytes;
    uint16_t slots[TA_ALL_INTRINSICS];
    uint16_t literals[TA_LITERAL_FIELDS + 2];
    uint32_t (*call)(uint32_t slot, uint64_t *window);
    uint32_t *function_slots;
    size_t function_slots_bytes;
    uint32_t shadow_global;
    uint8_t *shadow_base;
    size_t shadow_bytes;
} ta_host_module;

static struct {
    ta_tinyscript_engine *executor;
    ta_tinyscript_session *realm;
    ta_host_module modules[TA_HOST_MAX_MODULES];
    uint32_t module_count;
    uint32_t active;
    ta_binary64 pins[TA_HOST_MAX_PINS];
    bool pin_used[TA_HOST_MAX_PINS];
    struct {
        uint32_t home, base, stack, active;
        const ta_tinyscript_program *module;
        uint32_t status;
    } nested[8];
    uint32_t nested_depth;
    uint32_t status; /* Why the last trap stopped the run (ta_wasm_host_status). */
    ta_bytes reason; /* An unsupported operation's reason, UTF-8 (ta_wasm_host_reason). */
    /* The host frame of the innermost call from the engine: its depth on the frame stack, and the
     * value stack's height beneath its operands. 0 and 0 for an export's call; a native's call of a
     * module function pushes another above the native's frame (ta_host_external_call). */
    uint32_t home, base;
    uint32_t stack; /* The C stack pointer where the engine called in, which a throw to it restores. */
    size_t collect_at; /* The heap's used bytes that make the next export's call collect first. */
    uint32_t external_depth;
    bool draining;
    uint32_t stress, stress_count;
    /* The host frame (ta_host_frame): under an intrinsic's operands, where a guest frame it starts
     * returns or a value it throws is caught. */
    ta_prepared_function frame;
    ta_instruction frame_code[4];
    uint8_t frame_locals[2];
    ta_handler frame_handler;
    ta_type frame_type;
    ta_buffer output; /* The last result's CBOR (ta_wasm_host_result). */
} ta_host;

static inline ta_host_module *ta_host_active(void) { return &ta_host.modules[ta_host.active]; }

enum { TA_HOST_RETURNED = 2, TA_HOST_CAUGHT = 3 }; /* The host frame's positions (ta_host_frame_function). */
static void ta_host_frame_function(void);
static _Noreturn void ta_host_trap(uint32_t status);

/* A block for the host to write bytes into: the module's bytes before ta_wasm_host_open. */
__attribute__((export_name("ta_wasm_host_allocate"))) void *ta_wasm_host_allocate(uint32_t size)
{
    return ta_host_allocate(NULL, size, 8);
}

__attribute__((export_name("ta_wasm_host_free"))) void ta_wasm_host_free(void *ptr, uint32_t size)
{
    ta_host_release(NULL, ptr, size);
}

__attribute__((export_name("ta_wasm_host_status"))) uint32_t ta_wasm_host_status(void)
{
    return ta_host.status;
}

/* The reason of the last trap's unsupported operation: ta_wasm_host_reason_length bytes here. */
__attribute__((export_name("ta_wasm_host_reason"))) const uint8_t *ta_wasm_host_reason(void)
{
    return ta_host.reason.data;
}

__attribute__((export_name("ta_wasm_host_reason_length"))) uint32_t ta_wasm_host_reason_length(void)
{
    return (uint32_t)ta_host.reason.length;
}

/* The executor's state while the engine runs the module's code: no frames, nothing on the stack,
 * and no collection of the executor's own, which could not see the handles the engine holds: the
 * runtime collects at an intrinsic's entry instead (ta_host_poll). */
static ta_tinyscript_engine *ta_host_state(void)
{
    ta_tinyscript_engine *state = ta_host.executor;
    state->collect_below = 0;
    return state;
}

static void ta_host_enter(ta_tinyscript_engine *state)
{
    ta_clear_frames(state);
    state->hot.value_count = 0;
    /* The host frame stays beneath every intrinsic the engine calls, until the next enter. */
    ta_frame *frame = ta_push_frame(state, ta_host.frame.frame_width);
    if (frame) *frame = (ta_frame){.function = &ta_host.frame, .position = TA_HOST_RETURNED, .value_base = 0,
                                   .locals = frame->locals, .segment_end = frame->segment_end};
    state->hot.status = TA_TINYSCRIPT_YIELD;
    state->result_type = TA_DYNAMIC;
    state->result_bits = 0;
    state->effect = (ta_tinyscript_step){0};
    state->resume_kind = TA_TINYSCRIPT_NEXT;
    state->started = true;
    state->collect_below = 0;
    /* The engine's code is not metered, so an intrinsic it calls takes as many steps as a nested run
     * may (d-native-fuel): with none, a compile would pause and finish in the next run, after its
     * caller's failure branch (ShadowRealm's evaluate turned its SyntaxError into a TypeError). */
    state->native.journal.fuel = UINT64_MAX / 2;
    ta_host.home = ta_host.base = 0;
    ta_host.stack = ta_wasm_stack_top();
}

/* Prepares the module's bytes (a --target wasm module) and opens its realm, ready for the
 * engine to instantiate the module against this instance. */
/* The shadow pointer's global plus one, from the module's custom section tinyscript.shadow (version
 * 2, the global's index); 0 when it has none. */
static uint32_t ta_host_shadow_global(ta_bytes module)
{
    ta_input input = {module, 8, false};
    while (input.position < module.length && !input.failed) {
        uint8_t id = ta_byte(&input);
        uint32_t size = ta_unsigned(&input);
        if (input.failed || size > module.length - input.position) return 0;
        size_t end = input.position + size;
        if (id == 0) {
            ta_bytes name = ta_read_name(&input);
            if (!input.failed && ta_equal(name, ta_text("tinyscript.shadow")) && ta_byte(&input) == 2) {
                uint32_t global = ta_unsigned(&input);
                return input.failed || input.position > end ? 0 : global + 1;
            }
        }
        input.position = end;
    }
    return 0;
}

static void ta_host_fill_slots(ta_host_module *m, const ta_tinyscript_program *loaded)
{
    for (uint32_t i = 0; i < TA_ALL_INTRINSICS; ++i) m->slots[i] = TA_HOST_NO_SLOT;
    for (uint32_t i = 0; i < TA_LITERAL_FIELDS + 2; ++i) m->literals[i] = TA_HOST_NO_SLOT;
    for (uint32_t slot = 0; slot < loaded->import_count; ++slot) {
        uint32_t intrinsic = loaded->imports[slot];
        if (intrinsic == TA_INTRINSIC_SHAPE_LITERAL) {
            uint32_t width = loaded->functions[slot].type->count;
            if (width < TA_LITERAL_FIELDS + 2) m->literals[width] = (uint16_t)slot;
        } else {
            m->slots[intrinsic] = (uint16_t)slot;
            if (intrinsic == TA_INTRINSIC_LINKED_FUNCTION) m->slots[TA_INTRINSIC_CLOSURE_NEW] = (uint16_t)slot;
            if (intrinsic == TA_INTRINSIC_LINKED_CALL_FRAME && loaded->functions[slot].name_offset < TA_ALL_INTRINSICS)
                m->slots[loaded->functions[slot].name_offset] = (uint16_t)slot;
        }
    }
}

__attribute__((export_name("ta_wasm_host_open"))) uint32_t ta_wasm_host_open(const uint8_t *module, uint32_t length)
{
    /* The runtime's form is about the module's size; a short buffer is retried twice as large. */
    ta_tinyscript_buffer image;
    ta_tinyscript_status status;
    uint8_t *image_buf = NULL;
    size_t image_cap = 0;
    for (size_t size = (size_t)length + 4096;; size *= 2) {
        image_buf = ta_host_allocate(NULL, size, 8);
        uint8_t *scratch = ta_host_allocate(NULL, size, 8);
        if (!image_buf || !scratch) return TA_TINYSCRIPT_LIMIT;
        image = (ta_tinyscript_buffer){image_buf, size, 0};
        ta_tinyscript_runtime_image_request conversion = {{module, length}, {scratch, size, 0}, 0};
        status = ta_tinyscript_runtime_image(&conversion, &image);
        ta_host_release(NULL, scratch, size);
        image_cap = size;
        if (status != TA_TINYSCRIPT_LIMIT || size > (size_t)length * 64) break;
        ta_host_release(NULL, image_buf, size);
    }
    if (status != TA_TINYSCRIPT_OK) return status;
    ta_tinyscript_program *prog = NULL;
    status = ta_tinyscript_program_open(&(ta_tinyscript_program_request){.image = {image.data, image.length},
        .allocator = ta_host_allocator}, &prog, NULL);
    if (status != TA_TINYSCRIPT_OK) return status;
    status = ta_tinyscript_engine_open(&(ta_tinyscript_engine_request){
        .workspace = {ta_host_allocate(NULL, TA_HOST_EXECUTOR_BYTES, 8), TA_HOST_EXECUTOR_BYTES, 0},
        .allocator = ta_host_allocator, .compile_cache_bytes = (size_t)32 << 20,
        .host_packet = {NULL, TA_HOST_TRANSPORT_BYTES, 0}, .host_scratch = {NULL, TA_HOST_TRANSPORT_BYTES, 0}},
        &ta_host.executor);
    if (status != TA_TINYSCRIPT_OK) return status;
    status = ta_tinyscript_session_open(&(ta_tinyscript_session_request){.program = prog,
        .engine = ta_host.executor, .workspace = {ta_host_allocate(NULL, TA_HOST_HEAP_BYTES, 8), TA_HOST_HEAP_BYTES, 0},
        .slot_count = 1}, &ta_host.realm);
    if (status != TA_TINYSCRIPT_OK) return status;
    if (!ta_swap_in(ta_host.realm)) return TA_TINYSCRIPT_LIMIT;
    ta_host.module_count = 1;
    ta_host.active = 0;
    ta_host_module *m0 = &ta_host.modules[0];
    memset(m0, 0, sizeof *m0);
    m0->loaded = true;
    m0->literal_base = 0;
    m0->code = prog;
    m0->runtime_mod = prog;
    m0->image = image_buf;
    m0->image_bytes = image_cap;
    m0->globals = ta_host.executor->globals;
    ta_host_fill_slots(m0, prog);
    m0->shadow_global = ta_host_shadow_global((ta_bytes){module, length});
    if (m0->shadow_global) {
        m0->shadow_base = ta_host_allocate(NULL, TA_HOST_SHADOW_BYTES, 8);
        m0->shadow_bytes = TA_HOST_SHADOW_BYTES;
        if (!m0->shadow_base) return TA_TINYSCRIPT_LIMIT;
    }
    ta_host_frame_function();
    ta_host_enter(ta_host.executor);
    return TA_TINYSCRIPT_OK;
}

/* Lazily load an additional --no-link AOT WASM module (compiled with linked=true)
 * into the existing shared realm/heap. When literal_base == 0, automatically allocates
 * a free base in [TA_LINKED_BASE, TA_LINKED_RANGE_END) and relocates `module` in place
 * from TA_LINKED_BASE before preparing and registering. Returns mod_id (1..15) or negative status. */
__attribute__((export_name("ta_wasm_host_load_module"))) int32_t ta_wasm_host_load_module(
    uint8_t *module, uint32_t length, uint32_t literal_base)
{
    if (!ta_host.executor || !ta_host.modules[0].loaded)
        return -(int32_t)TA_TINYSCRIPT_LIMIT;
    uint32_t mod_id = 0;
    for (uint32_t id = 1; id < TA_HOST_MAX_MODULES; ++id) {
        if (!ta_host.modules[id].loaded) { mod_id = id; break; }
    }
    if (!mod_id) return -(int32_t)TA_TINYSCRIPT_LIMIT;
    if (literal_base == 0) {
        uint32_t data_length = 0;
        if (!ta_wasm_relocate_literals(module, length, TA_LINKED_BASE, TA_LINKED_BASE, &data_length))
            return -(int32_t)TA_TINYSCRIPT_INVALID;
        ta_tinyscript_status bstat = ta_linked_alloc_base(ta_host.executor, data_length, &literal_base);
        if (bstat != TA_TINYSCRIPT_OK) return -(int32_t)bstat;
        if (literal_base != TA_LINKED_BASE &&
            !ta_wasm_relocate_literals(module, length, TA_LINKED_BASE, literal_base, NULL))
            return -(int32_t)TA_TINYSCRIPT_INVALID;
    }
    ta_tinyscript_buffer image;
    ta_tinyscript_status status;
    uint8_t *image_buf = NULL;
    size_t image_cap = 0;
    for (size_t size = (size_t)length + 4096;; size *= 2) {
        image_buf = ta_host_allocate(NULL, size, 8);
        uint8_t *scratch = ta_host_allocate(NULL, size, 8);
        if (!image_buf || !scratch) return -(int32_t)TA_TINYSCRIPT_LIMIT;
        image = (ta_tinyscript_buffer){image_buf, size, 0};
        ta_tinyscript_runtime_image_request conversion = {{module, length}, {scratch, size, 0}, 0};
        status = ta_tinyscript_runtime_image(&conversion, &image);
        ta_host_release(NULL, scratch, size);
        image_cap = size;
        if (status != TA_TINYSCRIPT_LIMIT || size > (size_t)length * 64) break;
        ta_host_release(NULL, image_buf, size);
    }
    if (status != TA_TINYSCRIPT_OK) {
        ta_host_release(NULL, image_buf, image_cap);
        return -(int32_t)status;
    }
    const ta_tinyscript_module *inst_mod = NULL, *code_mod = NULL;
    status = ta_linked_register_aot(ta_host.executor, (ta_bytes){image.data, image.length},
                                    literal_base, &inst_mod, &code_mod);
    if (status != TA_TINYSCRIPT_OK) {
        ta_host_release(NULL, image_buf, image_cap);
        return -(int32_t)status;
    }
    if (mod_id >= ta_host.module_count) ta_host.module_count = mod_id + 1;
    ta_host_module *m = &ta_host.modules[mod_id];
    memset(m, 0, sizeof *m);
    m->loaded = true;
    m->literal_base = literal_base;
    m->code = code_mod;
    m->runtime_mod = inst_mod;
    m->image = image_buf;
    m->image_bytes = image_cap;
    size_t gcount = code_mod->mutable_globals ? code_mod->mutable_globals : 1;
    m->globals_bytes = sizeof(ta_binary64) * gcount;
    m->globals = ta_host_allocate(NULL, m->globals_bytes, 8);
    if (!m->globals) {
        m->loaded = false;
        return -(int32_t)TA_TINYSCRIPT_LIMIT;
    }
    memset(m->globals, 0, m->globals_bytes);
    ta_host_fill_slots(m, code_mod);
    m->shadow_global = ta_host_shadow_global((ta_bytes){module, length});
    if (m->shadow_global) {
        m->shadow_base = ta_host_allocate(NULL, TA_HOST_SECONDARY_SHADOW_BYTES, 8);
        m->shadow_bytes = TA_HOST_SECONDARY_SHADOW_BYTES;
        if (!m->shadow_base) {
            m->loaded = false;
            return -(int32_t)TA_TINYSCRIPT_LIMIT;
        }
    }
    return (int32_t)mod_id;
}

__attribute__((export_name("ta_wasm_host_module_base"))) uint32_t ta_wasm_host_module_base(uint32_t mod_id)
{
    if (mod_id >= TA_HOST_MAX_MODULES || !ta_host.modules[mod_id].loaded) return 0;
    return ta_host.modules[mod_id].literal_base;
}

/* Where the module's tinyscript.globals and tinyscript.call go: entries of this instance's function
 * table (__indirect_function_table), held by these placeholders until the host sets them to the
 * module's functions (the table cannot grow). */
static void ta_host_globals_placeholder(ta_binary64 *globals)
{
    (void)globals;
    ta_host_trap(TA_TINYSCRIPT_INVALID);
}

static bool ta_host_external_call(ta_tinyscript_engine *state, uint32_t function);
static bool ta_host_external_linked_call(ta_tinyscript_engine *state, const ta_tinyscript_module *instance_module, uint32_t function);

#define TA_HOST_CALL_PH(N) \
    static uint32_t ta_host_call_ph_##N(uint32_t slot, uint64_t *window) \
    { (void)slot; (void)window; ta_host_trap(TA_TINYSCRIPT_INVALID); }
TA_HOST_CALL_PH(0)  TA_HOST_CALL_PH(1)  TA_HOST_CALL_PH(2)  TA_HOST_CALL_PH(3)
TA_HOST_CALL_PH(4)  TA_HOST_CALL_PH(5)  TA_HOST_CALL_PH(6)  TA_HOST_CALL_PH(7)
TA_HOST_CALL_PH(8)  TA_HOST_CALL_PH(9)  TA_HOST_CALL_PH(10) TA_HOST_CALL_PH(11)
TA_HOST_CALL_PH(12) TA_HOST_CALL_PH(13) TA_HOST_CALL_PH(14) TA_HOST_CALL_PH(15)
#undef TA_HOST_CALL_PH

static uint32_t (*const ta_host_call_placeholders[TA_HOST_MAX_MODULES])(uint32_t, uint64_t *) = {
    ta_host_call_ph_0,  ta_host_call_ph_1,  ta_host_call_ph_2,  ta_host_call_ph_3,
    ta_host_call_ph_4,  ta_host_call_ph_5,  ta_host_call_ph_6,  ta_host_call_ph_7,
    ta_host_call_ph_8,  ta_host_call_ph_9,  ta_host_call_ph_10, ta_host_call_ph_11,
    ta_host_call_ph_12, ta_host_call_ph_13, ta_host_call_ph_14, ta_host_call_ph_15,
};

/* Where the host puts the module's tinyscript.call, when the module has one. */
__attribute__((export_name("ta_wasm_host_call_slot"))) uint32_t ta_wasm_host_call_slot(void)
{
    return (uint32_t)(uintptr_t)ta_host_call_placeholders[0];
}

__attribute__((export_name("ta_wasm_host_call_slot_for"))) uint32_t ta_wasm_host_call_slot_for(uint32_t mod_id)
{
    if (mod_id >= TA_HOST_MAX_MODULES) ta_host_trap(TA_TINYSCRIPT_INVALID);
    return (uint32_t)(uintptr_t)ta_host_call_placeholders[mod_id];
}

/* Where the host puts the module's tinyscript.globals. */
__attribute__((export_name("ta_wasm_host_globals_slot"))) uint32_t ta_wasm_host_globals_slot(void)
{
    return (uint32_t)(uintptr_t)&ta_host_globals_placeholder;
}

__attribute__((export_name("ta_wasm_host_bind_module"))) uint32_t ta_wasm_host_bind_module(uint32_t mod_id)
{
    if (mod_id >= TA_HOST_MAX_MODULES || !ta_host.modules[mod_id].loaded) return TA_TINYSCRIPT_INVALID;
    ta_host_module *m = &ta_host.modules[mod_id];
    const ta_tinyscript_program *module = m->code;
    if (!m->globals) return TA_TINYSCRIPT_INVALID;
    /* Through the table entry, which holds the module's function now: never a direct call. */
    void (*volatile give)(ta_binary64 *globals) = ta_host_globals_placeholder;
    give(m->globals);
    m->call = ta_host_call_placeholders[mod_id];
    if (module->table_count && module->tables[0].length) {
        m->function_slots_bytes = sizeof(uint32_t) * module->function_count;
        m->function_slots = ta_host_allocate(NULL, m->function_slots_bytes, 8);
        if (!m->function_slots) return TA_TINYSCRIPT_LIMIT;
        for (uint32_t f = 0; f < module->function_count; ++f) m->function_slots[f] = TA_HOST_NO_SLOT;
        const ta_funcref_table *table = &module->tables[0];
        for (uint32_t slot = 0; slot < table->length; ++slot)
            if (table->slots[slot] && table->slots[slot] <= module->function_count) m->function_slots[table->slots[slot] - 1] = slot;
        ta_host.executor->external_call = ta_host_external_call;
        ta_host.executor->external_linked_call = ta_host_external_linked_call;
    }
    if (mod_id == 0) {
        ta_host.collect_at = ta_host.executor->hot.managed.used + TA_HOST_COLLECT_BYTES;
        ta_host.executor->drain_heap_limit = ta_host.collect_at;
    }
    return TA_TINYSCRIPT_OK;
}

__attribute__((export_name("ta_wasm_host_bind"))) uint32_t ta_wasm_host_bind(void)
{
    return ta_wasm_host_bind_module(0);
}

/* A collection with the heap's gap for scratch; the next is due once the heap grew past twice
 * what it kept (and at least TA_HOST_COLLECT_BYTES). */
static void ta_host_collect_paused(ta_tinyscript_engine *state)
{
    size_t gap = state->hot.managed.capacity - state->hot.managed.used;
    ta_tinyscript_collection result;
    ta_collect_paused(state, (ta_buffer){state->hot.managed.data + state->hot.managed.used, gap, 0}, &result);
    size_t kept = state->hot.managed.used;
    ta_host.collect_at = kept + (kept > TA_HOST_COLLECT_BYTES ? kept : TA_HOST_COLLECT_BYTES);
    state->drain_heap_limit = ta_host.collect_at;
}

/* The module's mutable globals that may hold a handle (an i64 lane's value, an i32 lane's handle as
 * a number), pushed as roots: the collector roots the globals of only an image with an explicit ABI.
 * False when the stack is full. */
static bool ta_host_push_globals(ta_tinyscript_engine *state)
{
    for (uint32_t p = 0; p < TA_HOST_MAX_PINS; ++p) {
        if (ta_host.pin_used[p] && !ta_push_slot(state, ta_host.pins[p])) return false;
    }
    for (uint32_t id = 0; id < ta_host.module_count; ++id) {
        const ta_host_module *m = &ta_host.modules[id];
        if (!m->loaded || !m->code || !m->globals) continue;
        const ta_tinyscript_program *module = m->code;
        for (uint32_t g = 0; g < module->global_count; ++g) {
            const ta_global *global = &module->globals[g];
            /* The shadow pointer and the globals' address are the module's own, not values. */
            if (!global->slot || (global->type != TA_I64 && global->type != TA_BOOLEAN) || (m->shadow_global && g + 2 > m->shadow_global)) continue;
            if (!ta_push_slot(state, m->globals[global->slot - 1])) return false;
        }
    }
    return true;
}

/* Collects between two calls of exports, once the heap grew past twice what the last collection kept
 * (and at least TA_HOST_COLLECT_BYTES): the engine then holds handles only in the module's globals,
 * which go on the stack as roots. A collection moves payloads but keeps each value's handle, so the
 * globals stay as they are. */
static void ta_host_collect(ta_tinyscript_engine *state)
{
    if (state->hot.managed.used < ta_host.collect_at || !state->globals) return;
    ta_clear_frames(state);
    state->hot.value_count = 0;
    if (ta_host_push_globals(state)) ta_host_collect_paused(state);
    state->hot.value_count = 0;
}

/* The shadow pointer's slot in a module's globals: an i32, which the module's code reads and
 * writes as such (not as a number), in the slot's low four bytes. */
static uint32_t *ta_host_shadow_slot_for(const ta_host_module *m)
{
    return (uint32_t *)(void *)&m->globals[m->code->globals[m->shadow_global - 1].slot - 1];
}

/* Reset every loaded module's shadow stack to its base before a top-level export call. */
static void ta_host_shadow_reset(ta_tinyscript_engine *state)
{
    (void)state;
    for (uint32_t id = 0; id < ta_host.module_count; ++id) {
        const ta_host_module *m = &ta_host.modules[id];
        if (m->loaded && m->shadow_global && m->globals && m->shadow_base)
            *ta_host_shadow_slot_for(m) = (uint32_t)(uintptr_t)m->shadow_base;
    }
}

/* Unload a lazily loaded module (mod_id > 0), freeing its slot, globals, shadow stack, and
 * unpinning its linked instance so GC can reclaim its literal_base range once unreferenced. */
__attribute__((export_name("ta_wasm_host_unload_module"))) uint32_t ta_wasm_host_unload_module(uint32_t mod_id)
{
    if (mod_id == 0 || mod_id >= TA_HOST_MAX_MODULES || !ta_host.modules[mod_id].loaded)
        return TA_TINYSCRIPT_INVALID;
    if (ta_host.external_depth > 0 && ta_host.active == mod_id) return TA_TINYSCRIPT_INVALID;
    ta_tinyscript_engine *state = ta_host_state();
    if (ta_host.active == mod_id) {
        ta_host.active = 0;
        state->module = ta_host.modules[0].runtime_mod;
    }
    ta_host_module *m = &ta_host.modules[mod_id];
    ta_linked_unpin_aot(state, m->runtime_mod);
    if (m->globals) ta_host_release(NULL, m->globals, m->globals_bytes);
    if (m->shadow_base) ta_host_release(NULL, m->shadow_base, m->shadow_bytes);
    if (m->function_slots) ta_host_release(NULL, m->function_slots, m->function_slots_bytes);
    if (m->image) ta_host_release(NULL, m->image, m->image_bytes);
    memset(m, 0, sizeof *m);
    /* Run GC between calls to drop and reclaim the linked entry & literal_base range if unreferenced. */
    ta_clear_frames(state);
    state->hot.value_count = 0;
    if (ta_host_push_globals(state)) ta_host_collect_paused(state);
    state->hot.value_count = 0;
    ta_linked_reclaim_aot(state);
    ta_host_enter(state);
    return TA_TINYSCRIPT_OK;
}

__attribute__((export_name("ta_wasm_host_gc"))) void ta_wasm_host_gc(void)
{
    ta_tinyscript_engine *state = ta_host_state();
    ta_clear_frames(state);
    state->hot.value_count = 0;
    if (ta_host_push_globals(state)) ta_host_collect_paused(state);
    state->hot.value_count = 0;
    ta_linked_reclaim_aot(state);
    ta_host_enter(state);
}

/* Collects at an intrinsic's entry, its operands on the run loop's stack, once the heap has grown to
 * the next collection's size: every loaded module's frames below have written their references to
 * their shadow stacks up to their pointers, and all modules' globals are roots too. */
static __attribute__((noinline, cold)) void ta_host_poll_collect(ta_tinyscript_engine *state)
{
    const ta_host_module *active = ta_host_active();
    if (!active->shadow_global) return;
    bool stressed = ta_host.stress && ++ta_host.stress_count % ta_host.stress == 0;
    if (state->hot.managed.used < ta_host.collect_at && !stressed) return;
    uint32_t count = state->hot.value_count;
    if (!ta_host_push_globals(state)) {
        state->hot.value_count = count;
        return;
    }
    /* Root active module's shadow stack via host_roots, and push any other loaded modules' active
     * shadow stack words onto the value stack as additional roots. */
    for (uint32_t id = 0; id < ta_host.module_count; ++id) {
        const ta_host_module *m = &ta_host.modules[id];
        if (!m->loaded || !m->shadow_global || !m->globals || !m->shadow_base) continue;
        uintptr_t base = (uintptr_t)m->shadow_base, top = *ta_host_shadow_slot_for(m);
        if (top < base || top > base + m->shadow_bytes) continue;
        size_t n = (top - base) / 8;
        if (id == ta_host.active) {
            state->host_roots = (const uint64_t *)(const void *)m->shadow_base;
            state->host_root_count = n;
        } else {
            const uint64_t *words = (const uint64_t *)(const void *)m->shadow_base;
            for (size_t i = 0; i < n; ++i) {
                if (!ta_push_slot(state, (ta_binary64){.bits = words[i]})) {
                    state->host_roots = NULL;
                    state->host_root_count = 0;
                    state->hot.value_count = count;
                    return;
                }
            }
        }
    }
    ta_host_collect_paused(state);
    state->host_roots = NULL;
    state->host_root_count = 0;
    state->hot.value_count = count;
}

/* The test of every intrinsic's entry, the collection itself out of line. */
static inline void ta_host_poll(ta_tinyscript_engine *state)
{
    if (__builtin_expect(state->hot.managed.used >= ta_host.collect_at || ta_host.stress, 0)) ta_host_poll_collect(state);
}

/* Collect at every count-th intrinsic call (0: only as the heap grows), to test the shadow stack. */
__attribute__((export_name("ta_wasm_host_stress"))) void ta_wasm_host_stress(uint32_t count)
{
    ta_host.stress = count;
    ta_host.stress_count = 0;
}

/* Ready for the engine's call of an export on module mod_id: the run before it left nothing behind. */
__attribute__((export_name("ta_wasm_host_enter_module"))) void ta_wasm_host_enter_module(uint32_t mod_id)
{
    if (mod_id >= TA_HOST_MAX_MODULES || !ta_host.modules[mod_id].loaded) ta_host_trap(TA_TINYSCRIPT_INVALID);
    ta_tinyscript_engine *state = ta_host_state();
    ta_host.active = mod_id;
    state->module = ta_host.modules[mod_id].runtime_mod;
    ta_host.draining = false; /* After a trap out of a drain or a callback, no run is left inside. */
    ta_host.external_depth = 0;
    ta_host_collect(state);
    ta_host_shadow_reset(state);
    ta_host_enter(state);
}

/* Ready for the engine's call of an export on module 0. */
__attribute__((export_name("ta_wasm_host_enter"))) void ta_wasm_host_enter(void)
{
    ta_wasm_host_enter_module(0);
}

/* Save current host/executor call frame so a nested module export (e.g. tinyscript.start during
 * a synchronous tinyscript:host request("module.load", ...)) can run safely on mod_id. */
__attribute__((export_name("ta_wasm_host_begin_nested"))) uint32_t ta_wasm_host_begin_nested(uint32_t mod_id)
{
    if (mod_id >= TA_HOST_MAX_MODULES || !ta_host.modules[mod_id].loaded || ta_host.nested_depth >= 8)
        return TA_TINYSCRIPT_INVALID;
    ta_tinyscript_engine *state = ta_host_state();
    ta_frame *frame = ta_push_frame(state, ta_host.frame.frame_width);
    if (!frame) return TA_TINYSCRIPT_LIMIT;
    uint32_t d = ta_host.nested_depth++;
    ta_host.nested[d].home = ta_host.home;
    ta_host.nested[d].base = ta_host.base;
    ta_host.nested[d].stack = ta_host.stack;
    ta_host.nested[d].active = ta_host.active;
    ta_host.nested[d].module = state->module;
    ta_host.nested[d].status = state->hot.status;
    *frame = (ta_frame){.function = &ta_host.frame, .position = TA_HOST_RETURNED, .value_base = state->hot.value_count,
                        .locals = frame->locals, .segment_end = frame->segment_end};
    ta_host.home = state->frame_count - 1;
    ta_host.base = state->hot.value_count;
    ta_host.stack = ta_wasm_stack_pointer();
    ta_host.active = mod_id;
    state->module = ta_host.modules[mod_id].runtime_mod;
    state->hot.status = TA_TINYSCRIPT_YIELD;
    const ta_host_module *m = &ta_host.modules[mod_id];
    if (m->shadow_global && m->globals && m->shadow_base)
        *ta_host_shadow_slot_for(m) = (uint32_t)(uintptr_t)m->shadow_base;
    return TA_TINYSCRIPT_OK;
}

__attribute__((export_name("ta_wasm_host_end_nested"))) void ta_wasm_host_end_nested(void)
{
    if (!ta_host.nested_depth) return;
    ta_tinyscript_engine *state = ta_host_state();
    uint32_t d = --ta_host.nested_depth;
    ta_cut_frames(state, ta_host.home);
    state->hot.value_count = ta_host.base;
    ta_host.home = ta_host.nested[d].home;
    ta_host.base = ta_host.nested[d].base;
    ta_host.stack = ta_host.nested[d].stack;
    ta_host.active = ta_host.nested[d].active;
    state->module = ta_host.nested[d].module;
    state->hot.status = ta_host.nested[d].status;
}

/* -- Intrinsics ----------------------------------------------------------------------------------- */

typedef struct {
    uint32_t intrinsic, width; /* width: the import's parameter count, for a literal's slot. */
    const ta_binary64 *operands;
    uint32_t count;
    bool returns; /* The intrinsic leaves a result. */
    uint32_t function; /* run_interpreted/N's: the function to start in place of an intrinsic, plus one. */
} ta_host_call;

static _Noreturn void ta_host_trap(uint32_t status)
{
    ta_host.status = status;
    __builtin_trap();
}

/* Back to the innermost host frame, before a throw to the engine: an export's call starts over
 * (ta_host_enter); a native's call of a module function keeps the frames beneath its host frame,
 * whose run goes on once the throw reaches tinyscript.call (ta_host_external_call). */
static void ta_host_unwind(ta_tinyscript_engine *state)
{
    if (ta_host.home == 0) {
        ta_host_enter(state);
        return;
    }
    ta_cut_frames(state, ta_host.home + 1);
    ta_frame_at(state, ta_host.home)->position = TA_HOST_RETURNED;
    state->hot.value_count = ta_host.base;
    state->hot.status = TA_TINYSCRIPT_YIELD;
}

/* A run the intrinsic stopped: a thrown value leaves as tinyscript.exception; anything else traps,
 * with its status for the host. */
static _Noreturn void ta_host_stopped(ta_tinyscript_engine *state)
{
    uint32_t status = state->hot.status;
    ta_host.reason = status == TA_TINYSCRIPT_UNSUPPORTED ? state->effect.message : (ta_bytes){0};
    if (status == TA_TINYSCRIPT_THROWN) {
        uint64_t bits = state->result_bits;
        ta_host_unwind(state);
        ta_wasm_throw(bits, ta_host.stack);
    }
    ta_host_trap(status);
}

/* The host frame's code, as the linked bridge's (linked.c): a catch-all around instruction 2, where a
 * returning frame goes on; instruction 3 is its catch's target. Each traps, which ends the nested run
 * with the frame on top. */

static void ta_host_frame_function(void)
{
    ta_host.frame_type = (ta_type){.count = 0, .result = TA_DYNAMIC};
    ta_host.frame_code[0] = (ta_instruction){.opcode = TA_OP_TRY_TABLE, .block_end = 3};
    ta_host.frame_code[1] = (ta_instruction){.opcode = TA_OP_UNREACHABLE};
    ta_host.frame_code[2] = (ta_instruction){.opcode = TA_OP_UNREACHABLE};
    ta_host.frame_code[3] = (ta_instruction){.opcode = TA_OP_UNREACHABLE};
    ta_host.frame_handler = (ta_handler){.opening = 0, .tag = TA_NO_TARGET, .target = TA_HOST_CAUGHT, .base = 0};
    ta_host.frame = (ta_prepared_function){.type = &ta_host.frame_type, .handlers = &ta_host.frame_handler,
        .handler_count = 1, .instructions = ta_host.frame_code, .count = 4,
        .local_count = 2, .root_count = 2, .frame_width = 2, .local_types = ta_host.frame_locals};
    ta_host.frame_locals[0] = ta_host.frame_locals[1] = TA_I64;
}

/* A host request or notification the run stopped at, for the host to answer (tinyscript_host.service,
 * which the host gives the runtime's instance): the frame's bytes, and room for the reply's. */
typedef struct {
    const uint8_t *message;
    uint32_t length;
    uint8_t *reply;
    uint32_t capacity;
    uint32_t reply_length; /* The host's reply frame, or 0 for a notification. */
} ta_host_service;

__attribute__((import_module("tinyscript_host"), import_name("service"))) void ta_host_serve(ta_host_service *service);

enum { TA_HOST_REPLY_BYTES = 64 * 1024 };

/* Answers the request or notification the run stopped at; the next run goes on from it. */
static void ta_host_answer(ta_tinyscript_engine *state)
{
    static uint8_t reply[TA_HOST_REPLY_BYTES];
    uint32_t status = state->hot.status;
    ta_host_service service = {state->effect.message.data, (uint32_t)state->effect.message.length, reply, sizeof reply, 0};
    ta_host_serve(&service);
    if (status == TA_TINYSCRIPT_NOTIFY) return;
    if (service.reply_length > sizeof reply ||
        ta_tinyscript_reply(ta_host.realm, (ta_bytes){reply, service.reply_length}) != TA_TINYSCRIPT_OK)
        ta_host_trap(TA_TINYSCRIPT_INVALID);
    state->collect_below = 0;
}

/* The error an intrinsic left pending, thrown as the run loop throws it (ta_dispatch_error,
 * src/interpreter.c): a value a native threw as it is, any other kind as a new error of the kind. A
 * native that paused within its steps is left to the next run, and a promise job taken goes on there. */
static bool ta_host_raise(ta_tinyscript_engine *state)
{
    unsigned kind = state->hot.pending_error;
    if (kind == TA_ERROR_PAUSED) return false;
    state->hot.pending_error = 0;
    if (kind == TA_ERROR_JOB_TAKE) return ta_promise_next(state, true);
    if (kind == TA_ERROR_THROW_VALUE) {
        ta_binary64 thrown = state->hot.values[--state->hot.value_count];
        state->hot.status = TA_TINYSCRIPT_YIELD;
        return ta_throw_value(state, thrown);
    }
    if (!ta_ascii_value(state, ta_text(state->hot.error_message))) return false;
    ta_binary64 message = state->hot.values[--state->hot.value_count];
    if (!ta_push(state, kind) || !ta_push_slot(state, message) || !ta_push_slot(state, ta_pack_value(TA_VOID, 0)) ||
        !ta_error_operation(state, TA_INTRINSIC_ERROR_NEW)) return false;
    ta_binary64 value = ta_pack_value(TA_RECORD, ta_pop(state));
    state->hot.status = TA_TINYSCRIPT_YIELD;
    return ta_throw_value(state, value);
}

/* An intrinsic's call from the engine: the host frame, then its operands, then the intrinsic. A
 * guest frame it starts (a getter, a coercion, a callback a driver calls) runs on the runtime's own
 * run loop until it returns to the host frame (docs/wasm-host.md, nested runs), and so does what
 * follows a host request the host answered. The host frame is left at TA_HOST_RETURNED when the
 * intrinsic returned without a run, one past it after a run returned to it; at TA_HOST_CAUGHT, or
 * one past it, when a value was thrown. */
static ta_binary64 ta_host_settle(const ta_host_call *call, bool ok);
static ta_binary64 ta_host_interpret(const ta_host_call *call);

static ta_binary64 ta_host_run(const ta_host_call *call)
{
    ta_tinyscript_engine *state = ta_host.executor;
    const ta_host_module *m = ta_host_active();
    state->collect_below = 0;
    if (call->function) return ta_host_interpret(call);
    uint32_t slot = call->intrinsic == TA_INTRINSIC_SHAPE_LITERAL ?
        (call->width < TA_LITERAL_FIELDS + 2 ? m->literals[call->width] : TA_HOST_NO_SLOT) : m->slots[call->intrinsic];
    if (slot == TA_HOST_NO_SLOT) ta_host_trap(TA_TINYSCRIPT_INVALID);
    for (uint32_t i = 0; i < call->count; ++i)
        if (!ta_push_slot(state, call->operands[i])) ta_host_stopped(state);
    ta_host_poll(state);
    bool ok = ta_step_intrinsic(state, slot);
    ta_frame *home = ta_frame_at(state, ta_host.home);
    if (__builtin_expect(ok && state->frame_count == ta_host.home + 1 && home->position == TA_HOST_RETURNED, 1)) {
        ta_binary64 result = call->returns ? state->hot.values[state->hot.value_count - 1] : (ta_binary64){0};
        state->hot.value_count = ta_host.base;
        return result;
    }
    return ta_host_settle(call, ok);
}

/* shape_literal/N: the literal's record, made from its descriptor and field values without the run
 * loop's import lookup and dispatch (ta_step_intrinsic); a limit or trap settles as ta_host_run's. */
static ta_binary64 ta_host_literal(const ta_host_call *call)
{
    ta_tinyscript_engine *state = ta_host.executor;
    state->collect_below = 0;
    for (uint32_t i = 0; i < call->count; ++i)
        if (!ta_push_slot(state, call->operands[i])) ta_host_stopped(state);
    ta_host_poll(state);
    bool ok = ta_construct_literal(state, call->count - 1);
    if (__builtin_expect(ok && state->frame_count == ta_host.home + 1, 1)) {
        ta_binary64 result = state->hot.values[state->hot.value_count - 1];
        state->hot.value_count = ta_host.base;
        return result;
    }
    return ta_host_settle(call, ok);
}

/* What an intrinsic left (a guest frame it started, a thrown value, a host request), run on the
 * runtime's run loop until it returns to the host frame. */
static ta_binary64 ta_host_settle(const ta_host_call *call, bool ok)
{
    ta_tinyscript_engine *state = ta_host.executor;
    uint32_t depth = ta_host.home;
    if (!ok && state->hot.pending_error) ok = ta_host_raise(state);
    bool ran = false;
    uint32_t position;
    for (;;) {
        if (state->frame_count <= depth) ta_host_trap(200 + state->hot.status);
        bool at_home = state->frame_count == depth + 1;
        ta_frame *home = ta_frame_at(state, depth);
        if (!ok && at_home && ran && state->hot.status == TA_TINYSCRIPT_TRAP) {
            state->hot.status = TA_TINYSCRIPT_YIELD;
            ok = true;
        }
        if (ok && at_home) {
            position = home->position - (ran ? 1u : 0u);
            if (position == TA_HOST_RETURNED || position == TA_HOST_CAUGHT) break;
        }
        /* A run ends YIELD when a native paused within its steps: the next run finishes it. */
        if (!ok && state->hot.status != TA_TINYSCRIPT_YIELD) {
            if (state->hot.status != TA_TINYSCRIPT_NOTIFY && state->hot.status != TA_TINYSCRIPT_EFFECT) ta_host_stopped(state);
            ta_host_answer(state);
        }
        ta_tinyscript_step outcome;
        ta_executor_run(state, UINT64_MAX / 2, &outcome);
        ran = true;
        ok = false;
    }
    ta_frame_at(state, depth)->position = TA_HOST_RETURNED;
    if (position == TA_HOST_CAUGHT) {
        uint64_t thrown = state->thrown.bits;
        ta_host_unwind(state);
        ta_wasm_throw(thrown, ta_host.stack);
    }
    ta_binary64 result = call->returns ? state->hot.values[state->hot.value_count - 1] : (ta_binary64){0};
    state->hot.value_count = ta_host.base;
    return result;
}

/* A native's call of one of the module's functions (state->external_call: a callback a driver
 * calls, call and apply): the engine runs it, through the module's tinyscript.call, in
 * place of the run loop's frame. Another host frame goes above the native's, so that the
 * intrinsics the function calls run and settle above it (ta_host_run), and a value thrown out of
 * them unwinds only to it (ta_host_unwind). The result, or what the function threw, comes back over
 * the window's receiver: a throw goes on as a native's pending throw. */
static bool ta_host_external_call_in(ta_tinyscript_engine *state, uint32_t mod_id, uint32_t function)
{
    const ta_host_module *m = &ta_host.modules[mod_id];
    if (!m->function_slots || !m->call || function >= m->code->function_count) return false;
    uint32_t slot = m->function_slots[function];
    uint32_t width = m->code->functions[function].type->count;
    if (slot == TA_HOST_NO_SLOT || state->hot.value_count < width) return false;
    uint32_t window = state->hot.value_count - width, home = ta_host.home, base = ta_host.base, stack = ta_host.stack;
    uint32_t prev_active = ta_host.active;
    ta_frame *frame = ta_push_frame(state, ta_host.frame.frame_width);
    if (!frame) return true; /* With the RangeError pending. */
    *frame = (ta_frame){.function = &ta_host.frame, .position = TA_HOST_RETURNED, .value_base = state->hot.value_count,
                        .locals = frame->locals, .segment_end = frame->segment_end};
    ta_host.home = state->frame_count - 1;
    ta_host.base = state->hot.value_count;
    /* A drain's job has no frame of the module below it. */
    if (ta_host.draining && ta_host.external_depth == 0) ta_host_shadow_reset(state);
    ta_host.stack = ta_wasm_stack_pointer();
    ++ta_host.external_depth;
    /* Switch active module and session.module to target module's, restoring caller on return. */
    const ta_tinyscript_program *caller = state->module;
    ta_host.active = mod_id;
    state->module = m->runtime_mod;
    uint32_t thrown = m->call(slot, &state->hot.values[window].bits);
    ta_host.active = prev_active;
    state->module = caller;
    --ta_host.external_depth;
    ta_cut_frames(state, ta_host.home);
    state->hot.value_count = ta_host.base;
    ta_host.home = home;
    ta_host.base = base;
    ta_host.stack = stack;
    state->hot.status = TA_TINYSCRIPT_YIELD;
    if (!ta_push_slot(state, state->hot.values[window])) return true;
    if (thrown) state->hot.pending_error = TA_ERROR_THROW_VALUE;
    return true;
}

static bool ta_host_external_call(ta_tinyscript_engine *state, uint32_t function)
{
    return ta_host_external_call_in(state, 0, function);
}

static bool ta_host_external_linked_call(ta_tinyscript_engine *state, const ta_tinyscript_module *instance_module, uint32_t function)
{
    for (uint32_t id = 1; id < ta_host.module_count; ++id) {
        if (ta_host.modules[id].loaded && ta_host.modules[id].runtime_mod == instance_module)
            return ta_host_external_call_in(state, id, function);
    }
    return false;
}

/* run_interpreted/N(function, arguments): a suspending function of the module (a generator, an async
 * function), started on the runtime's run loop from its register code, which a suspension can save
 * and resume (docs/wasm-host.md, suspension). Its result, in the run loop's lane, is the call's. */
static ta_binary64 ta_host_interpret(const ta_host_call *call)
{
    ta_tinyscript_engine *state = ta_host.executor;
    const ta_tinyscript_program *module = ta_host_active()->code;
    uint32_t index = call->function - 1;
    if (index < module->import_count || index >= module->function_count || call->count != module->functions[index].type->count)
        ta_host_trap(TA_TINYSCRIPT_INVALID);
    const ta_prepared_function *function = &module->functions[index];
    if (!function->bc) {
        static const char reason[] = "a suspending function without register code (tinyscript.bc) cannot run on an external host";
        ta_host.reason = (ta_bytes){(const uint8_t *)reason, sizeof reason - 1};
        ta_host_trap(TA_TINYSCRIPT_UNSUPPORTED);
    }
    for (uint32_t i = 0; i < call->count; ++i)
        if (!ta_push_slot(state, call->operands[i])) ta_host_stopped(state);
    return ta_host_settle(&(ta_host_call){.returns = function->type->result != TA_VOID},
                          ta_start_frame(state, function) || ta_runtime_error(state, TA_TINYSCRIPT_LIMIT));
}

/* The value an export returned, which the host keeps across the drains after it (a promise it waits
 * on): the realm's slot roots it, until the next value kept. */
__attribute__((export_name("ta_wasm_host_keep"))) void ta_wasm_host_keep(int64_t bits)
{
    ta_host_state()->slots[0].bits = (uint64_t)bits;
}

/* Pin a host-held JS value handle across GC cycles until ta_wasm_host_unpin(pin_id). */
__attribute__((export_name("ta_wasm_host_pin"))) int32_t ta_wasm_host_pin(int64_t bits)
{
    for (uint32_t p = 0; p < TA_HOST_MAX_PINS; ++p) {
        if (!ta_host.pin_used[p]) {
            ta_host.pin_used[p] = true;
            ta_host.pins[p].bits = (uint64_t)bits;
            return (int32_t)p;
        }
    }
    return -1;
}

__attribute__((export_name("ta_wasm_host_unpin"))) void ta_wasm_host_unpin(int32_t pin_id)
{
    if (pin_id >= 0 && (uint32_t)pin_id < TA_HOST_MAX_PINS) {
        ta_host.pin_used[pin_id] = false;
        ta_host.pins[pin_id].bits = 0;
    }
}

/* After an export's call returned to the host: the promise jobs it queued, run as the run loop runs
 * them when an export's frame ends (ta_promise_drain), with the jobs driver as the only frame. A
 * job's uncaught throw is the call's, as it is for tinyscript run. Once the heap has grown to
 * the next collection's size (drain_heap_limit), the driver ends with the rest of the jobs queued:
 * then no frame of the module is on the stack, so the heap collects there as it does between two
 * calls of exports (ta_host_collect), and the driver starts again. */
__attribute__((export_name("ta_wasm_host_drain"))) void ta_wasm_host_drain(void)
{
    ta_tinyscript_engine *state = ta_host_state();
    ta_host.draining = true;
    ta_host.external_depth = 0;
    while (state->promise_jobs) {
        ta_host_collect(state);
        /* A collection that could not run leaves the jobs to run on without one. */
        if (state->drain_heap_limit && state->hot.managed.used >= state->drain_heap_limit) state->drain_heap_limit = 0;
        ta_clear_frames(state);
        state->hot.value_count = 0;
        state->result_type = TA_DYNAMIC;
        state->hot.status = TA_TINYSCRIPT_YIELD;
        if (!ta_promise_drain(state, &(ta_promise_outcome){.value = ta_pack_value(TA_VOID, 0)})) ta_host_stopped(state);
        for (;;) {
            ta_tinyscript_step outcome;
            ta_executor_run(state, UINT64_MAX / 2, &outcome);
            uint32_t status = state->hot.status;
            if (status == TA_TINYSCRIPT_DONE) break;
            if (status == TA_TINYSCRIPT_NOTIFY || status == TA_TINYSCRIPT_EFFECT) ta_host_answer(state);
            else if (status != TA_TINYSCRIPT_YIELD) ta_host_stopped(state);
        }
    }
    ta_host.draining = false;
    ta_host_enter(state);
}

/* The operand of each lane: i64 lanes are a value's bits; f64 and i32 lanes are numbers. */
static ta_binary64 ta_host_i64(int64_t value) { return (ta_binary64){.bits = (uint64_t)value}; }
static ta_binary64 ta_host_f64(double value) { return (ta_binary64){.number = value}; }
static ta_binary64 ta_host_i32(int32_t value) { return (ta_binary64){.number = value}; }
static int64_t ta_host_to_i64(ta_binary64 value) { return (int64_t)value.bits; }
static double ta_host_to_f64(ta_binary64 value) { return value.number; }
/* An i32 result may be a number of either sign's range (a RegExp's descriptor sets bit 31): its low
 * 32 bits, as the register code's ta_integer_bits would mean but without the saturating conversion. */
static int32_t ta_host_to_i32(ta_binary64 value) { return (int32_t)(uint32_t)(int64_t)value.number; }

#include "wasm-runtime-exports.inc"

/* -- Direct intrinsics ---------------------------------------------------------------------------- */

/* The hottest intrinsics, each with a fast path that needs no run loop: no operand stack, no
 * dispatch, no frame. Anything else falls back to the general form (generate.c's ta_direct). */

__attribute__((export_name("number_remainder"))) double ta_direct_number_remainder(double dividend, double divisor)
{
    return ta_number_remainder(dividend, divisor);
}

__attribute__((export_name("value_number"))) int64_t ta_direct_value_number(double number)
{
    return (int64_t)ta_pack_value(TA_NUMBER, number).bits;
}

/* value ?? fallback. */
__attribute__((export_name("value_default"))) int64_t ta_direct_value_default(int64_t value, int64_t fallback)
{
    return (uint64_t)value == ta_tag_prefix(TA_VOID) || (uint64_t)value == ta_tag_prefix(TA_NULL) ? fallback : value;
}

__attribute__((export_name("value_add"))) int64_t ta_direct_value_add(int64_t left, int64_t right)
{
    ta_binary64 a = {.bits = (uint64_t)left}, b = {.bits = (uint64_t)right};
    if (ta_tag_kind(a.bits) == TA_NUMBER && ta_tag_kind(b.bits) == TA_NUMBER)
        return (int64_t)ta_pack_value(TA_NUMBER, a.number + b.number).bits;
    return ta_general_value_add(left, right);
}

__attribute__((export_name("value_relational"))) int32_t ta_direct_value_relational(int64_t left, int64_t right, int32_t operation)
{
    ta_binary64 a = {.bits = (uint64_t)left}, b = {.bits = (uint64_t)right};
    if (ta_tag_kind(a.bits) != TA_NUMBER || ta_tag_kind(b.bits) != TA_NUMBER) return ta_general_value_relational(left, right, operation);
    switch (operation) {
        case TA_OP_F64_LT: return a.number < b.number;
        case TA_OP_F64_LE: return a.number <= b.number;
        case TA_OP_F64_GT: return a.number > b.number;
        case TA_OP_F64_GE: return a.number >= b.number;
        default: return ta_general_value_relational(left, right, operation);
    }
}

/* A cell holding an initialized binding (an uninitialized one throws, in the general form). */
static ta_object *ta_direct_cell(int32_t cell)
{
    ta_object *object = ta_cell_at(ta_host.executor, cell);
    return object && object->value.cell != ta_tag_prefix(0) ? object : NULL;
}

__attribute__((export_name("cell_read"))) int64_t ta_direct_cell_read(int32_t cell)
{
    const ta_object *object = ta_direct_cell(cell);
    return object ? (int64_t)object->value.cell : ta_general_cell_read(cell);
}

__attribute__((export_name("cell_write"))) void ta_direct_cell_write(int32_t cell, int64_t value)
{
    ta_object *object = ta_direct_cell(cell);
    if (object) object->value.cell = (uint64_t)value;
    else ta_general_cell_write(cell, value);
}

__attribute__((export_name("closure_cell"))) int32_t ta_direct_closure_cell(int64_t function, int32_t index)
{
    ta_binary64 value = {.bits = (uint64_t)function};
    const ta_closure *closure = ta_tag_kind(value.bits) == TA_FUNCTION ? ta_closure_at(ta_host.executor, ta_unpack_scalar(value)) : NULL;
    if (closure && index >= 0 && (uint32_t)index < closure->count) return (int32_t)closure->cells[index];
    return ta_general_closure_cell(function, index);
}

/* A global's own value while no program has written the global object (the general form reads a
 * patched one, or traps on an id the image cannot name). */
__attribute__((export_name("read_intrinsic_binding"))) int64_t ta_direct_read_intrinsic_binding(int32_t id)
{
    if (id > 0 && id < TA_NATIVE_COUNT && !ta_hot_view(ta_host.executor)->builtins_patched)
        return (int64_t)ta_pack_value(TA_NATIVE, id).bits;
    return ta_general_read_intrinsic_binding(id);
}

/* Number(x), Boolean(x), String(x) or BigInt(x) of a value of that type is the value. */
__attribute__((export_name("call_unary"))) int64_t ta_direct_call_unary(int64_t target, int64_t argument)
{
    if (ta_identity_conversion((ta_binary64){.bits = (uint64_t)target}, (ta_binary64){.bits = (uint64_t)argument})) return argument;
    return ta_general_call_unary(target, argument);
}

/* A dense, ordinary array's inherited field (lines.push, lines.map): the run loop's cache of them
 * (array_fields, valid until a prototype changes: field_epoch), read and filled as the bytecode
 * fills it, with a built-in found while no getter or Proxy can answer. */
static __attribute__((noinline)) int64_t ta_host_array_field(int64_t receiver, int32_t name)
{
    ta_tinyscript_engine *state = ta_host.executor;
    uint32_t slot = ta_array_cache_index(name);
    ta_hot_state *hot = ta_hot(state);
    if (hot->array_fields[slot].epoch == hot->field_epoch && hot->array_fields[slot].name == name &&
        hot->array_fields[slot].value != UINT64_MAX)
        return (int64_t)hot->array_fields[slot].value;
    int64_t result = ta_general_value_read_field(receiver, name);
    hot = ta_hot(state);
    if (ta_tag_kind((uint64_t)result) == TA_NATIVE && !hot->has_proxies && !ta_has_guest_accessors(state)) {
        hot->array_fields[slot].epoch = hot->field_epoch;
        hot->array_fields[slot].name = name;
        hot->array_fields[slot].value = (uint64_t)result;
    }
    return result;
}

/* A record's own or inherited data field (an accessor, or any other receiver, takes the general
 * form, which runs the getter or converts the receiver). */
__attribute__((export_name("value_read_field"))) int64_t ta_direct_value_read_field(int64_t receiver, int32_t name)
{
    ta_binary64 value = {.bits = (uint64_t)receiver};
    if (ta_tag_kind(value.bits) == TA_RECORD) {
        ta_field_read read = {.name = name, .object = (uint32_t)value.bits};
        if (ta_read_field(ta_host.executor, &read) && ta_tag_kind(read.value) != TA_ACCESSOR) return (int64_t)read.value;
    } else if (ta_tag_kind(value.bits) == TA_ARRAY) {
        const ta_array *array = ta_array_at(ta_host.executor, ta_unpack_scalar(value));
        /* An array's length is a data property no definition can replace. */
        if (array && name == TA_FIELD_LENGTH) return (int64_t)ta_pack_value(TA_NUMBER, (double)array->length).bits;
    }
    return ta_general_value_read_field(receiver, name);
}

/* An array's element while no getter is defined anywhere (ta_array_element reads holes through the
 * prototypes, which then hold data only). */
__attribute__((export_name("array_read"))) int64_t ta_direct_array_read(int32_t reference, double index)
{
    ta_tinyscript_engine *state = ta_host.executor;
    const ta_array *array = state->hot.has_guest_accessors ? NULL : ta_array_at(state, reference);
    return array ? (int64_t)ta_array_element(state, array, index) : ta_general_array_read(reference, index);
}

/* An element of a dense array at an index it holds, or one past its end within its capacity, while
 * no getter, setter or read-only index is defined anywhere (the register code's ARRAY_WRITE); any
 * other write takes the general form. */
__attribute__((export_name("array_write"))) int64_t ta_direct_array_write(int32_t reference, double index, int64_t value)
{
    return ta_general_array_write(reference, index, value);
}

/* A field at the slot the compiler expected for the record's shape (the general form looks it up
 * by name, or converts another receiver). */
__attribute__((export_name("shape_read"))) int64_t ta_direct_shape_read(int64_t receiver, int32_t name, int32_t slot)
{
    ta_binary64 value = {.bits = (uint64_t)receiver};
    if (ta_tag_kind(value.bits) == TA_RECORD) {
        const ta_record *record = ta_record_at(ta_host.executor, (uint32_t)value.bits);
        const uint64_t *field = record ? ta_guarded_own_slot(record, (uint32_t)slot, name) : NULL;
        if (field) return (int64_t)*field;
    }
    return ta_general_shape_read(receiver, name, slot);
}

/* receiver[name] = value on an ordinary record that nothing can intercept (ta_record_write_plain); any other
 * write takes the general form. */
__attribute__((export_name("property_write"))) int64_t ta_direct_property_write(int64_t receiver, int64_t name, int64_t value)
{
    ta_tinyscript_engine *state = ta_host.executor;
    state->collect_below = 0;
    ta_record_write write = {{.bits = (uint64_t)receiver}, {.bits = (uint64_t)name}, {.bits = (uint64_t)value}, false};
    bool ok = ta_record_write_plain(state, &write);
    if (__builtin_expect(ok && write.done, 1)) return value;
    if (ok) return ta_general_property_write(receiver, name, value);
    const ta_binary64 operands[] = {write.receiver, write.name, write.value};
    return ta_host_to_i64(ta_host_settle(&(ta_host_call){TA_INTRINSIC_PROPERTY_WRITE, 0, operands, 3, true, 0}, false));
}

/* A RegExp's automaton: none, always. The search protocol's DFA would read the descriptor and its
 * tables at image addresses, which name the prepared module's data, not this instance's memory
 * that the module shares, so the protocol dispatches the built-in exec instead, which runs here.
 * Any other receiver takes the general form, which throws the TypeError. */
__attribute__((export_name("regexp_descriptor"))) int32_t ta_direct_regexp_descriptor(int64_t receiver)
{
    ta_binary64 value = {.bits = (uint64_t)receiver};
    const ta_object *entry = ta_tag_kind(value.bits) == TA_RECORD ?
        ta_object_at(ta_host.executor, ta_unpack_scalar(value), TA_OBJECT_RECORD) : NULL;
    if (entry && entry->kind == TA_OBJECT_RECORD && entry->value.ordinary.regexp) return 0;
    return ta_general_regexp_descriptor(receiver);
}

/* A RegExp for a descriptor, which the runtime reads as an unsigned number: one made at run time
 * sets bit 31, which the general form's signed i32 lane would turn negative. */
__attribute__((export_name("regexp_new"))) int32_t ta_direct_regexp_new(int32_t descriptor)
{
    const ta_binary64 operands[] = {{.number = (uint32_t)descriptor}};
    return ta_host_to_i32(ta_host_run(&(ta_host_call){TA_INTRINSIC_REGEXP_NEW, 0, operands, 1, true, 0}));
}

/* A value's truth: a number's, a boolean's, undefined's and null's, and an object's (always true,
 * once its handle names one). A string or a bigint takes the general form. */
__attribute__((export_name("value_truth"))) int32_t ta_direct_value_truth(int64_t value)
{
    ta_binary64 word = {.bits = (uint64_t)value};
    uint8_t kind = ta_tag_kind(word.bits);
    if (kind == TA_NUMBER) return word.number != 0 && word.number == word.number;
    double scalar = ta_unpack_scalar(word);
    if (kind == TA_BOOLEAN && (scalar == 0 || scalar == 1)) return scalar != 0;
    if ((kind == TA_VOID || kind == TA_NULL) && scalar == 0) return 0;
    if (kind != TA_STRING && kind != TA_BIGINT && ta_identity_valid(ta_host.executor, kind, scalar)) return 1;
    return ta_general_value_truth(value);
}

/* Strict equality of two values of different types, of two numbers, booleans, undefineds or nulls,
 * and of two strings (by their units); any other pair takes the general form. */
__attribute__((export_name("value_equal"))) int32_t ta_direct_value_equal(int64_t left, int64_t right)
{
    ta_binary64 a = {.bits = (uint64_t)left}, b = {.bits = (uint64_t)right};
    uint8_t kind = ta_tag_kind(a.bits);
    if (kind != ta_tag_kind(b.bits)) return 0;
    if (kind == TA_NUMBER) return a.number == b.number;
    if (kind == TA_BOOLEAN || kind == TA_VOID || kind == TA_NULL) {
        double x = ta_unpack_scalar(a), y = ta_unpack_scalar(b);
        if (kind == TA_BOOLEAN ? (x == 0 || x == 1) && (y == 0 || y == 1) : x == 0 && y == 0) return x == y;
    }
    if (kind == TA_STRING) {
        ta_string_view x, y;
        if (ta_string_view_at(ta_host.executor, ta_unpack_scalar(a), &x) && ta_string_view_at(ta_host.executor, ta_unpack_scalar(b), &y))
            return ta_equal(x.units, y.units);
    }
    return ta_general_value_equal(left, right);
}

/* typeof: its name's string, by the value's type. */
__attribute__((export_name("value_typeof"))) int32_t ta_direct_value_typeof(int64_t value)
{
    unsigned name = ta_type_name(ta_tag_kind((uint64_t)value));
    return name == TA_NAME_COUNT ? ta_general_value_typeof(value) : TA_NAME_REFERENCE + (int32_t)name;
}

/* A new cell holding value: its handle, made as the general form makes it, with the value on the run
 * loop's stack while a collection may run (ta_host_poll). */
__attribute__((export_name("cell_new"))) int32_t ta_direct_cell_new(int64_t value)
{
    ta_tinyscript_engine *state = ta_host.executor;
    uint32_t count = state->hot.value_count;
    if (!ta_push_slot(state, (ta_binary64){.bits = (uint64_t)value})) {
        state->hot.value_count = count;
        return ta_general_cell_new(value);
    }
    ta_host_poll(state);
    uint64_t held = ta_pop_slot(state).bits;
    if (ta_store_object(state, (ta_object){.kind = TA_OBJECT_CELL, .value.cell = held}))
        return ta_host_to_i32((ta_binary64){.number = ta_pop(state)});
    state->hot.value_count = count;
    state->hot.status = TA_TINYSCRIPT_YIELD;
    return ta_general_cell_new(value);
}

/* A let or const binding's first write, to its uninitialized cell. */
__attribute__((export_name("cell_init"))) void ta_direct_cell_init(int32_t cell, int64_t value)
{
    ta_object *object = ta_cell_at(ta_host.executor, cell);
    if (object && object->value.cell == ta_tag_prefix(0)) object->value.cell = (uint64_t)value;
    else ta_general_cell_init(cell, value);
}

/* A module binding's TDZ flag, set: nothing to do (unset, the general form throws). */
__attribute__((export_name("module_initialized"))) void ta_direct_module_initialized(int32_t flag)
{
    if (!flag) ta_general_module_initialized(flag);
}

__attribute__((export_name("string_equal"))) int32_t ta_direct_string_equal(int32_t left, int32_t right)
{
    ta_string_view x, y;
    if (ta_string_view_at(ta_host.executor, left, &x) && ta_string_view_at(ta_host.executor, right, &y))
        return left == right || ta_equal(x.units, y.units);
    return ta_general_string_equal(left, right);
}

/* The table slot of a program's function: what a call through the dispatch then calls. A built-in's
 * is the native dispatcher's, slot 1. */
__attribute__((export_name("dispatch_slot"))) int32_t ta_direct_dispatch_slot(int64_t callee)
{
    ta_binary64 value = {.bits = (uint64_t)callee};
    uint8_t kind = ta_tag_kind(value.bits);
    if (kind == TA_FUNCTION) {
        uint32_t target = ta_function_target(ta_host.executor, ta_unpack_scalar(value));
        if (target) return (int32_t)target;
    } else if (kind == TA_NATIVE && (uint32_t)value.bits > 0 && (uint32_t)value.bits < TA_NATIVE_COUNT) {
        return 1;
    }
    return ta_general_dispatch_slot(callee);
}

/* instanceof's @@hasInstance of a built-in constructor while the realm's built-ins are as they
 * began: none of its own, and Function.prototype's, which no program can replace, is the ordinary
 * one, so the answer is undefined (OrdinaryHasInstance). */
__attribute__((export_name("instance_method"))) int64_t ta_direct_instance_method(int64_t constructor)
{
    ta_binary64 value = {.bits = (uint64_t)constructor};
    uint32_t id = (uint32_t)value.bits;
    if (ta_tag_kind(value.bits) == TA_NATIVE && id > 0 && id < TA_NATIVE_COUNT && ta_constructor_slots[id] &&
        !ta_hot_view(ta_host.executor)->builtins_patched)
        return (int64_t)ta_pack_value(TA_VOID, 0).bits;
    return ta_general_instance_method(constructor);
}

/* OrdinaryHasInstance of a value that is no object: false, once the constructor is callable. */
__attribute__((export_name("ordinary_instance"))) int32_t ta_direct_ordinary_instance(int64_t candidate, int64_t constructor)
{
    uint8_t kind = ta_tag_kind((uint64_t)constructor);
    if ((kind == TA_NATIVE || kind == TA_FUNCTION) && !ta_object_type(ta_tag_kind((uint64_t)candidate))) return 0;
    return ta_general_ordinary_instance(candidate, constructor);
}

/* -- Results -------------------------------------------------------------------------------------- */

/* A value the module returned, as CBOR (the host reads it at ta_wasm_host_result_bytes, for
 * ta_wasm_host_result_length bytes); a status otherwise. */
__attribute__((export_name("ta_wasm_host_result"))) uint32_t ta_wasm_host_result(int64_t bits)
{
    ta_tinyscript_engine *state = ta_host_state();
    state->result_bits = (uint64_t)bits;
    state->result_type = TA_DYNAMIC;
    state->effect = (ta_tinyscript_step){.has_result = 1};
    state->hot.status = TA_TINYSCRIPT_DONE;
    ta_tinyscript_status status;
    size_t size = 4096;
    do {
        ta_host_release(NULL, ta_host.output.data, ta_host.output.capacity);
        ta_host.output = (ta_buffer){ta_host_allocate(NULL, size, 8), size, 0};
        status = ta_host.output.data ? ta_tinyscript_read_result_cbor(ta_host.realm, &ta_host.output) : TA_TINYSCRIPT_LIMIT;
        if (status == TA_TINYSCRIPT_LIMIT && ta_host.output.length > size) size = ta_host.output.length;
        else size *= 2;
    } while (status == TA_TINYSCRIPT_LIMIT && size <= ((size_t)1 << 30));
    ta_host_enter(state);
    return status;
}

__attribute__((export_name("ta_wasm_host_result_bytes"))) const uint8_t *ta_wasm_host_result_bytes(void)
{
    return ta_host.output.data;
}

__attribute__((export_name("ta_wasm_host_result_length"))) uint32_t ta_wasm_host_result_length(void)
{
    return (uint32_t)ta_host.output.length;
}

/* The type of an export's result (TA_DYNAMIC, TA_NUMBER, TA_STRING, ...), from which the host boxes
 * what the engine returns (ta_wasm_host_box); TA_VOID for no result or no such export. */
__attribute__((export_name("ta_wasm_host_export_result"))) uint32_t ta_wasm_host_export_result(const uint8_t *name, uint32_t length)
{
    const ta_prepared_function *function = ta_find_export(ta_host_active()->code, (ta_bytes){name, length});
    if (!function) return TA_VOID;
    return function->source_signature ? function->source_signature[0] : function->type->result;
}

/* A result in an f64 or i32 lane of the given type, as a value. */
__attribute__((export_name("ta_wasm_host_box"))) int64_t ta_wasm_host_box(uint32_t type, double number)
{
    if (type == TA_F32) type = TA_NUMBER;
    return (int64_t)ta_pack_value((uint8_t)type, number).bits;
}

/* A thrown value as the text an uncaught exception reports (String(value): "TypeError: message"),
 * as ta_wasm_host_result gives a value; a status when its conversion would run guest code or fails. */
__attribute__((export_name("ta_wasm_host_describe"))) uint32_t ta_wasm_host_describe(int64_t bits)
{
    ta_tinyscript_engine *state = ta_host_state();
    uint32_t depth = state->frame_count, base = state->hot.value_count;
    if (!ta_value_string(state, (ta_binary64){.bits = (uint64_t)bits}) || state->frame_count != depth) {
        ta_host_enter(state);
        return TA_TINYSCRIPT_UNSUPPORTED;
    }
    ta_binary64 text = state->hot.values[--state->hot.value_count];
    state->hot.value_count = base;
    return ta_wasm_host_result((int64_t)text.bits);
}

/* -- Host protocol between calls -------------------------------------------------------------------- */

/* An async request's reply ([2, id, value] or [3, id, error]), which the host gives once its work
 * finished, between two calls of exports: the job that settles the request's promise is queued, and
 * runs at the host's next ta_wasm_host_drain. A status: INVALID for an id not in flight. */
__attribute__((export_name("ta_wasm_host_reply"))) uint32_t ta_wasm_host_reply(const uint8_t *frame, uint32_t length)
{
    ta_tinyscript_engine *state = ta_host_state();
    ta_tinyscript_status status = ta_tinyscript_reply(ta_host.realm, (ta_bytes){frame, length});
    ta_host_enter(state);
    return status;
}

static ta_binary64 ta_host_settlement;

/* The state of a promise an export returned (TA_TINYSCRIPT_PROMISE_PENDING, FULFILLED or REJECTED),
 * or 3 for a value that is no promise. A fulfilled promise's value and a rejected one's reason are at
 * ta_wasm_host_settled_value, as bits the host reads as it reads a result. */
__attribute__((export_name("ta_wasm_host_settled"))) uint32_t ta_wasm_host_settled(int64_t bits)
{
    ta_promise_settlement settlement;
    if (!ta_promise_settled_state(ta_host_state(), (ta_binary64){.bits = (uint64_t)bits}, &settlement)) return 3;
    ta_host_settlement = settlement.result;
    return settlement.state;
}

__attribute__((export_name("ta_wasm_host_settled_value"))) int64_t ta_wasm_host_settled_value(void)
{
    return (int64_t)ta_host_settlement.bits;
}

/* -- Interpreted programs ------------------------------------------------------------------------- */

/* An image of register code (--target default or bytecode) run on this runtime's interpreter, the
 * host driving its loop as tinyscript run does: ta_wasm_run_open starts the program (its top level,
 * then main), ta_wasm_run_step runs it to its next stop, and the host answers what it stopped at
 * (ta_wasm_run_message) with ta_wasm_run_reply, or a pending async request's reply once its work
 * finished, then steps again; after DONE, ta_wasm_run_jobs runs the jobs a late reply queued. */
static struct {
    ta_tinyscript_session *invocation;
    ta_tinyscript_step outcome;
} ta_run;

static const size_t TA_RUN_HEAP_CAP = (size_t)2 << 30;
static const uint64_t TA_RUN_SLICE = UINT64_C(1000000000);

__attribute__((export_name("ta_wasm_run_open"))) uint32_t ta_wasm_run_open(const uint8_t *image, uint32_t length)
{
    ta_tinyscript_program *program = NULL;
    ta_tinyscript_status status = ta_tinyscript_program_open(&(ta_tinyscript_program_request){
        .image = {image, length}, .allocator = ta_host_allocator}, &program, NULL);
    if (status != TA_TINYSCRIPT_OK) return status;
    ta_tinyscript_engine *executor = NULL;
    status = ta_tinyscript_engine_open(&(ta_tinyscript_engine_request){
        .workspace = {ta_host_allocate(NULL, TA_HOST_EXECUTOR_BYTES, 8), TA_HOST_EXECUTOR_BYTES, 0},
        .allocator = ta_host_allocator, .compile_cache_bytes = (size_t)32 << 20,
        .host_packet = {NULL, TA_HOST_TRANSPORT_BYTES, 0}, .host_scratch = {NULL, TA_HOST_TRANSPORT_BYTES, 0}},
        &executor);
    if (status != TA_TINYSCRIPT_OK) return status;
    status = ta_tinyscript_session_open(&(ta_tinyscript_session_request){.program = program, .engine = executor,
        .workspace = {NULL, TA_RUN_HEAP_CAP, 0}}, &ta_run.invocation);
    if (status != TA_TINYSCRIPT_OK) return status;
    /* The top level, then main; a program without main runs its top level alone. */
    status = ta_tinyscript_call(ta_run.invocation, &(ta_tinyscript_call_request){.name = {(const uint8_t *)"main", 4}});
    return status == TA_TINYSCRIPT_INVALID ? ta_tinyscript_call(ta_run.invocation, &(ta_tinyscript_call_request){0}) : status;
}

__attribute__((export_name("ta_wasm_run_step"))) uint32_t ta_wasm_run_step(void)
{
    return ta_tinyscript_run(ta_run.invocation, TA_RUN_SLICE, &ta_run.outcome);
}

/* The frame the run stopped at (EFFECT or NOTIFY), or an unsupported operation's reason. */
__attribute__((export_name("ta_wasm_run_message"))) const uint8_t *ta_wasm_run_message(void)
{
    return ta_run.outcome.message.data;
}

__attribute__((export_name("ta_wasm_run_message_length"))) uint32_t ta_wasm_run_message_length(void)
{
    return (uint32_t)ta_run.outcome.message.length;
}

__attribute__((export_name("ta_wasm_run_has_result"))) uint32_t ta_wasm_run_has_result(void)
{
    return ta_run.outcome.has_result;
}

__attribute__((export_name("ta_wasm_run_reply"))) uint32_t ta_wasm_run_reply(const uint8_t *frame, uint32_t length)
{
    return ta_tinyscript_reply(ta_run.invocation, (ta_bytes){frame, length});
}

__attribute__((export_name("ta_wasm_run_jobs"))) uint32_t ta_wasm_run_jobs(void)
{
    return ta_tinyscript_run_jobs(ta_run.invocation);
}

/* A DONE run's result as CBOR, at ta_wasm_host_result_bytes as ta_wasm_host_result writes it. */
__attribute__((export_name("ta_wasm_run_result"))) uint32_t ta_wasm_run_result(void)
{
    ta_tinyscript_status status;
    size_t size = 4096;
    do {
        ta_host_release(NULL, ta_host.output.data, ta_host.output.capacity);
        ta_host.output = (ta_buffer){ta_host_allocate(NULL, size, 8), size, 0};
        status = ta_host.output.data ? ta_tinyscript_read_result_cbor(ta_run.invocation, &ta_host.output) : TA_TINYSCRIPT_LIMIT;
        if (status == TA_TINYSCRIPT_LIMIT && ta_host.output.length > size) size = ta_host.output.length;
        else size *= 2;
    } while (status == TA_TINYSCRIPT_LIMIT && size <= ((size_t)1 << 30));
    return status;
}

/* A THROWN run's exception at ta_wasm_host_result_bytes: the name's length in bytes (4 bytes, little
 * endian), the name and the message, both UTF-16LE (empty for a thrown primitive). */
__attribute__((export_name("ta_wasm_run_exception"))) uint32_t ta_wasm_run_exception(void)
{
    ta_tinyscript_exception exception;
    ta_buffer storage = {0};
    ta_tinyscript_status status = ta_tinyscript_read_exception(ta_run.invocation, &storage, &exception);
    if (status == TA_TINYSCRIPT_LIMIT) {
        storage = (ta_buffer){ta_host_allocate(NULL, storage.length, 8), storage.length, 0};
        status = storage.data ? ta_tinyscript_read_exception(ta_run.invocation, &storage, &exception) : TA_TINYSCRIPT_LIMIT;
    }
    if (status != TA_TINYSCRIPT_OK) return status;
    size_t size = 4 + exception.name.length + exception.message.length;
    ta_host_release(NULL, ta_host.output.data, ta_host.output.capacity);
    ta_host.output = (ta_buffer){ta_host_allocate(NULL, size, 8), size, size};
    if (!ta_host.output.data) return TA_TINYSCRIPT_LIMIT;
    uint32_t name = (uint32_t)exception.name.length;
    for (uint32_t i = 0; i < 4; ++i) ta_host.output.data[i] = (uint8_t)(name >> (8 * i));
    __builtin_memmove(ta_host.output.data + 4, exception.name.data, exception.name.length);
    __builtin_memmove(ta_host.output.data + 4 + name, exception.message.data, exception.message.length);
    ta_host_release(NULL, storage.data, storage.capacity);
    return TA_TINYSCRIPT_OK;
}

/* A string field of a thrown object (its name or message, found on it or its prototypes) as UTF-16LE;
 * empty for a primitive or a field that is no string. */
static ta_bytes ta_host_error_field(const ta_tinyscript_engine *state, ta_binary64 thrown, int32_t field)
{
    ta_key key = ta_fixed_key(field);
    ta_binary64 value;
    ta_string_view view;
    if (ta_tag_kind(thrown.bits) != TA_RECORD || !ta_chain_lookup(state, (ta_key_query){thrown, &key}, &value.bits)) return (ta_bytes){0};
    if (ta_tag_kind(value.bits) == TA_ACCESSOR) ta_exception_field(state, thrown, &value); /* A DOMException's. */
    if (ta_tag_kind(value.bits) != TA_STRING || !ta_string_view_at(state, ta_unpack_scalar(value), &view)) return (ta_bytes){0};
    return view.units;
}

/* A thrown value's name and message at ta_wasm_host_result_bytes, as ta_wasm_run_exception writes
 * them, without running guest code: for a host to report a value ta_wasm_host_describe cannot. */
__attribute__((export_name("ta_wasm_host_error"))) uint32_t ta_wasm_host_error(int64_t bits)
{
    const ta_tinyscript_engine *state = ta_host_state();
    ta_binary64 thrown = {.bits = (uint64_t)bits};
    ta_bytes name = ta_host_error_field(state, thrown, TA_FIELD_NAME), message = ta_host_error_field(state, thrown, TA_FIELD_MESSAGE);
    size_t size = 4 + name.length + message.length;
    ta_host_release(NULL, ta_host.output.data, ta_host.output.capacity);
    ta_host.output = (ta_buffer){ta_host_allocate(NULL, size, 8), size, size};
    if (!ta_host.output.data) return TA_TINYSCRIPT_LIMIT;
    for (uint32_t i = 0; i < 4; ++i) ta_host.output.data[i] = (uint8_t)(name.length >> (8 * i));
    __builtin_memmove(ta_host.output.data + 4, name.data, name.length);
    __builtin_memmove(ta_host.output.data + 4 + name.length, message.data, message.length);
    return TA_TINYSCRIPT_OK;
}
