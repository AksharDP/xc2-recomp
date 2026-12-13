// Reconstruct perspective interpolation from original clip-space vertices and the actual host viewport.
// Behaviour reference: Eden shader_recompiler/ir_opt/position_varying_pass.cpp BarycentricVaryingPass,
// PR 4575, head 22263170810a93c1df30a10bab15d068fc55a189 (Amicuchu, John).
// Independently implemented at the SPIR-V boundary: Ryujinx's separately translated stages stay unchanged.
// SPV_KHR_fragment_shader_barycentric supplies raw vertex values, not the host's interpolated weights. A GPU without it
// (Intel's Windows driver) gets the same values from a generated geometry stage instead (vk_varying_rewrite_geometry):
// that stage sees the triangle's three vertices before clipping and hands each vertex's values to every fragment as
// flat arrays, which the fragment stage reads where it would read the per-vertex inputs.
#include "vk_varying.h"
#include <stdlib.h>
#include <string.h>

enum { EXT = 10, IMPORT = 11, EXTINST = 12, ENTRY = 15, MODE = 16, CAP = 17,
       BOOL = 20, INT = 21, FLOAT = 22, VECTOR = 23, ARRAY = 28, STRUCT = 30, POINTER = 32, CONSTANT = 43,
       FUNCTION = 54, VARIABLE = 59, LOAD = 61, STORE = 62, ACCESS = 65, INACCESS = 66,
       DECORATE = 71, MEMBER = 72, EXTRACT = 81, CONSTRUCT = 80, FADD = 129, FSUB = 131,
       FMUL = 133, FDIV = 136, LAND = 167, SELECT = 169, FORDEQUAL = 180, LABEL = 248, RETURN = 253,
       FABS = 4, FMAX = 40, FMA = 50, INTERPOLATE_FIRST = 76, INTERPOLATE_LAST = 78,   // GLSL.std.450
       INPUT = 1, OUTPUT = 3, PRIVATE = 6, UNIFORM = 2,
       BUILTIN = 11, NOPERSPECTIVE = 13, FLAT = 14, CENTROID = 16, SAMPLE = 17,
       LOCATION = 30, COMPONENT = 31, OFFSET = 35, BLOCK = 2, SET = 34, BINDING = 33,
       POSITION = 0, FRAGCOORD = 15, VIEWPORTINDEX = 10, PERVERTEX = 5285, BARYCENTRIC = 5284,
       CLIPDISTANCE = 3, CULLDISTANCE = 4, LAYER = 9, FRONTFACING = 17, SAMPLEID = 18, SAMPLEPOSITION = 19,
       SAMPLEMASK = 20, HELPERINVOCATION = 23 };
// Id.interp: the interpolation decorations of an interface variable, which a geometry stage repeats on its outputs.
enum { I_FLAT = 1, I_NOPERSPECTIVE = 2, I_CENTROID = 4, I_SAMPLE = 8, I_COMPONENT = 16, I_PERVERTEX = 32 };

typedef struct { uint32_t *p; size_t n, cap; int failed; } Words;
static int reserve(Words *b, size_t n) {
    if (b->failed) return 0;
    size_t max_words = SIZE_MAX / sizeof *b->p;
    if (n > max_words - b->n) {
        b->failed = 1;
        return 0;
    }
    size_t needed = b->n + n;
    if (needed > b->cap) {
        size_t capacity = max_words;
        if (needed <= (max_words - 64) / 2) capacity = needed * 2 + 64;
        uint32_t *words = realloc(b->p, capacity * sizeof *words);
        if (!words) {
            b->failed = 1;
            return 0;
        }
        b->p = words;
        b->cap = capacity;
    }
    return 1;
}
static void append(Words *b, const uint32_t *w, size_t n) {
    if (!n || !reserve(b, n)) return;
    memcpy(b->p + b->n, w, n * sizeof *w);
    b->n += n;
}
static void inst(Words *b, unsigned op, const uint32_t *args, size_t n) {
    // A declaration scan must only see complete instructions, including after an allocation failure.
    if (n >= 65535 || !reserve(b, n + 1)) {
        b->failed = 1;
        return;
    }
    b->p[b->n] = (uint32_t)((n + 1) << 16) | op;
    if (n) memcpy(b->p + b->n + 1, args, n * sizeof *args);
    b->n += n + 1;
}
#define E(b, op, ...) do { const uint32_t args_[] = {__VA_ARGS__}; inst((b), (op), args_, sizeof args_ / sizeof *args_); } while (0)
static void string_inst(Words *b, unsigned op, const char *s) {
    size_t n = (strlen(s) + 4) / 4;
    uint32_t data[32] = {0};
    if (n > 32) { b->failed = 1; return; }
    memcpy(data, s, strlen(s));
    inst(b, op, data, n);
}

typedef struct {
    unsigned op, storage, count, flags, interp;
    uint32_t type, element, loc, builtin, member, root, descriptor_set, binding;
    uint32_t clip_members;   // a struct: bit i, member i is ClipDistance or CullDistance (members 0-31)
    size_t at;
} Id;
typedef struct {
    const uint32_t *w; size_t n, first_function;
    uint32_t bound, next, entry, float_t, vec4, uint_t, bool_t, glsl;
    int member_location;   // an interface block member carries its own Location
    Id *id;
    Words annotations, declarations;
} Module;

static int parse(Module *m, const uint32_t *w, size_t n, unsigned stage) {
    memset(m, 0, sizeof *m);
    if (n < 5 || w[0] != 0x07230203 || !w[3] || w[3] > (1u << 20)) return 0;
    m->w = w, m->n = n, m->bound = m->next = w[3];
    m->id = calloc(m->bound, sizeof *m->id);
    if (!m->id) return -1;
    for (uint32_t i = 0; i < m->bound; i++)
        m->id[i].loc = m->id[i].builtin = m->id[i].descriptor_set = m->id[i].binding = UINT32_MAX;
    unsigned entries = 0;
    for (size_t at = 5; at < n;) {
        const uint32_t *p = w + at;
        unsigned len = p[0] >> 16, op = p[0] & 65535;
        if (!len || len > n - at) return 0;
        if (((op == POINTER || op == VECTOR || op == ARRAY || op == INT || op == VARIABLE || op == CONSTANT) && len < 4) ||
            ((op == ACCESS || op == INACCESS || op == FUNCTION) && len < 5) || (op == FLOAT && len < 3)) return 0;
        uint32_t result = 0;
        if (op >= BOOL && op <= POINTER && len >= 2) result = p[1];
        else if ((op == VARIABLE || op == ACCESS || op == INACCESS || op == CONSTANT) && len >= 4) result = p[2];
        if (result) {
            if (result >= m->bound) return 0;
            Id *d = &m->id[result];
            d->op = op, d->at = at;
            if (op == POINTER) d->storage = p[2], d->element = p[3];
            if (op == FLOAT && p[2] == 32) m->float_t = result;
            if (op == INT && len == 4 && p[2] == 32 && p[3] == 0) m->uint_t = result;
            if (op == VECTOR || op == ARRAY) d->element = p[2], d->count = p[3];
            if (op == VARIABLE) d->type = p[1], d->storage = p[3];
            if (op == ACCESS || op == INACCESS) d->type = p[1], d->root = p[3];
            if (d->type >= m->bound || d->element >= m->bound || d->root >= m->bound) return 0;
        }
        if (op == ENTRY) {
            if (len < 4 || p[1] != stage || p[2] >= m->bound || !memchr(p + 3, 0, (len - 3) * 4) || ++entries != 1) return 0;
            m->entry = p[2];
        }
        if (op == MODE && len >= 3 && p[2] == 11) return 0; // transform feedback
        if (op == IMPORT && len > 2 && memchr(p + 2, 0, (len - 2) * 4) && !strcmp((const char *)(p + 2), "GLSL.std.450")) m->glsl = p[1];
        if (op == DECORATE && len >= 3 && p[1] < m->bound) {
            Id *d = &m->id[p[1]];
            if (p[2] == LOCATION && len == 4) d->loc = p[3];
            if (p[2] == BUILTIN && len == 4) d->builtin = p[3];
            if (p[2] == SET && len == 4) d->descriptor_set = p[3];
            if (p[2] == BINDING && len == 4) d->binding = p[3];
            if (p[2] == NOPERSPECTIVE || p[2] == FLAT || p[2] == CENTROID || p[2] == SAMPLE || p[2] == COMPONENT || p[2] == PERVERTEX)
                d->flags = 1;
            d->interp |= p[2] == FLAT ? I_FLAT : p[2] == NOPERSPECTIVE ? I_NOPERSPECTIVE : p[2] == CENTROID ? I_CENTROID :
                         p[2] == SAMPLE ? I_SAMPLE : p[2] == COMPONENT ? I_COMPONENT : p[2] == PERVERTEX ? I_PERVERTEX : 0;
        }
        if (op == MEMBER && len >= 5 && p[1] < m->bound && p[3] == BUILTIN && p[4] == POSITION)
            m->id[p[1]].builtin = POSITION, m->id[p[1]].member = p[2];
        if (op == MEMBER && len >= 5 && p[1] < m->bound && p[2] < 32 && p[3] == BUILTIN && (p[4] == CLIPDISTANCE || p[4] == CULLDISTANCE))
            m->id[p[1]].clip_members |= 1u << p[2];
        // A Location on a block member is not seen by plan's location mask, so a new varying could overlap it.
        if (op == MEMBER && len >= 5 && p[3] == LOCATION) m->member_location = 1;
        if (op == BOOL && len == 2 && p[1] < m->bound) m->bool_t = p[1];
        if (op == FUNCTION && !m->first_function) m->first_function = at;
        at += len;
    }
    if (!entries || !m->first_function || !m->float_t) return 0;
    for (uint32_t i = 1; i < m->bound; i++)
        if (m->id[i].op == VECTOR && m->id[i].element == m->float_t && m->id[i].count == 4) m->vec4 = i;
    return m->vec4 != 0;
}
static uint32_t fresh(Module *m) { return m->next++; }
static uint32_t pointer(Module *m, uint32_t storage, uint32_t type) {
    for (uint32_t i = 1; i < m->bound; i++)
        if (m->id[i].op == POINTER && m->id[i].storage == storage && m->id[i].element == type) return i;
    for (size_t at = 0; at < m->declarations.n; at += m->declarations.p[at] >> 16) {
        const uint32_t *s = m->declarations.p + at;
        if ((s[0] & 65535) == POINTER && s[2] == storage && s[3] == type) return s[1];
    }
    uint32_t id = fresh(m);
    E(&m->declarations, POINTER, id, storage, type);
    return id;
}
static uint32_t constant(Module *m, uint32_t type, uint32_t bits) {
    uint32_t id = fresh(m);
    E(&m->declarations, CONSTANT, type, id, bits);
    return id;
}
static uint32_t value_type(const Module *m, uint32_t var) {
    uint32_t t = m->id[var].type;
    return t < m->bound && m->id[t].op == POINTER ? m->id[t].element : 0;
}
static unsigned components(const Module *m, uint32_t t) {
    if (t == m->float_t) return 1;
    return t < m->bound && m->id[t].op == VECTOR && m->id[t].element == m->float_t ? m->id[t].count : 0;
}
static int simple_type(const Module *m, uint32_t t) {
    if (!t || t >= m->bound) return 0;
    const Id *d = &m->id[t];
    if (d->op == VECTOR) return d->count <= 4 && simple_type(m, d->element);
    return (d->op == INT || d->op == FLOAT) && m->w[d->at + 2] == 32;
}
static uint32_t load(Module *m, Words *b, uint32_t type, uint32_t ptr) {
    uint32_t id = fresh(m); E(b, LOAD, type, id, ptr); return id;
}
static uint32_t extract(Module *m, Words *b, uint32_t vec, unsigned c) {
    uint32_t id = fresh(m); E(b, EXTRACT, m->float_t, id, vec, c); return id;
}
static uint32_t binary(Module *m, Words *b, unsigned op, uint32_t a, uint32_t c) {
    uint32_t id = fresh(m); E(b, op, m->float_t, id, a, c);
    E(&m->annotations, DECORATE, id, 42); // NoContraction: retain explicit rounding boundaries
    return id;
}
static uint32_t emit_fma(Module *m, Words *b, uint32_t a, uint32_t c, uint32_t d) {
    uint32_t id = fresh(m); E(b, EXTINST, m->float_t, id, m->glsl, FMA, a, c, d); return id;
}
static uint32_t emit_math1(Module *m, Words *b, unsigned op, uint32_t a) {
    uint32_t id = fresh(m); E(b, EXTINST, m->float_t, id, m->glsl, op, a); return id;
}
static uint32_t emit_math2(Module *m, Words *b, unsigned op, uint32_t a, uint32_t c) {
    uint32_t id = fresh(m); E(b, EXTINST, m->float_t, id, m->glsl, op, a, c); return id;
}
static uint32_t emit_bool(Module *m, Words *b, unsigned op, uint32_t a, uint32_t c) {
    uint32_t id = fresh(m); E(b, op, m->bool_t, id, a, c); return id;
}
static uint32_t indexed_load(Module *m, Words *b, uint32_t ptr_type, uint32_t type, uint32_t var, uint32_t index) {
    uint32_t p = fresh(m); E(b, ACCESS, ptr_type, p, var, index); return load(m, b, type, p);
}

// base: geometry mode, the first of the three locations of the flat array the fragment stage reads the values from.
typedef struct { uint32_t old, type, array_var, private_ptr, input_ptr, base; unsigned count; } Varying;
// A fragment input the repair leaves alone. In geometry mode the geometry stage passes it through from the vertex
// stage: kind 0 float, 1 signed and 2 unsigned 32-bit integer, count its components, interp its decorations.
typedef struct { uint32_t loc; unsigned kind, count, interp; } Passed;
typedef struct {
    Module v, f;
    Varying vary[32]; unsigned n;
    uint32_t location, position_var, position_member, position_out, position_in, coord, viewport;
    uint32_t viewport_struct, viewport_member;
    uint32_t *root, *private_ptr;
    Words fbody;
    uint32_t v_index, v_output_ptr;
    int geometry;                          // the per-vertex values come from a geometry stage, as flat arrays
    uint32_t position_base;                // geometry mode: the clip positions' flat array, three locations from here
    Passed pass[32]; unsigned npass;
} Pair;

// InterpolateAtCentroid/Sample/Offset need an Input pointer: an input they read keeps its original path, since
// the rewrite would turn its variable into a Private copy.
static int interpolated_explicitly(const Module *m, uint32_t var) {
    if (!m->glsl) return 0;
    for (size_t at = m->first_function; at < m->n; at += m->w[at] >> 16) {
        const uint32_t *s = m->w + at;
        if ((s[0] & 65535) != EXTINST || (s[0] >> 16) < 6 || s[3] != m->glsl ||
            s[4] < INTERPOLATE_FIRST || s[4] > INTERPOLATE_LAST) continue;
        uint32_t ptr = s[5];
        for (unsigned depth = 0; ptr < m->bound && ptr != var && m->id[ptr].root && depth < 64; depth++) ptr = m->id[ptr].root;
        if (ptr == var) return 1;
    }
    return 0;
}

// 1 when ptr is var or an access chain rooted at var.
static int rooted_at(const Module *m, uint32_t ptr, uint32_t var) {
    for (unsigned depth = 0; ptr < m->bound && ptr != var && m->id[ptr].root && depth < 64; depth++) ptr = m->id[ptr].root;
    return ptr == var;
}

// The rewrite turns a repaired input into a Private variable and retypes only the OpAccessChain and
// OpInBoundsAccessChain results rooted at it. Any other instruction that takes the pointer (a pointer OpCopyObject,
// OpPtrAccessChain, OpCopyMemory, OpSelect, OpPhi, an OpFunctionCall argument) would keep its Input pointer type
// and fail validation, so an input used that way keeps its original path.
static int pointer_escapes(const Module *m, uint32_t var) {
    for (size_t at = m->first_function; at < m->n; at += m->w[at] >> 16) {
        const uint32_t *s = m->w + at;
        unsigned op = s[0] & 65535, len = s[0] >> 16, from = 0, to = 0, step = 1;
        if (op == 83 && len >= 4) from = 3, to = 4;                          // OpCopyObject: operand
        else if ((op == 67 || op == 70) && len >= 4) from = 3, to = 4;       // OpPtrAccessChain, OpInBoundsPtrAccessChain: base
        else if ((op == 63 || op == 64) && len >= 3) from = 1, to = 3;       // OpCopyMemory(Sized): target, source
        else if (op == SELECT && len >= 6) from = 4, to = 6;                 // OpSelect: the two objects
        else if (op == 245 && len >= 5) from = 3, to = len, step = 2;        // OpPhi: (value, parent) pairs
        else if (op == 57 && len >= 4) from = 4, to = len;                   // OpFunctionCall: arguments
        for (unsigned i = from; i < to; i += step)
            if (rooted_at(m, s[i], var)) return 1;
    }
    return 0;
}

// The 32-bit components a variable of type t takes; TOO_MANY for a type this pass does not size.
enum { TOO_MANY = 1u << 16 };
static unsigned type_components(const Module *m, uint32_t t, unsigned depth) {
    if (!t || t >= m->bound || depth > 8) return TOO_MANY;
    const Id *d = &m->id[t];
    const uint32_t *s = m->w + d->at;
    unsigned long long n = TOO_MANY;
    if (d->op == BOOL) n = 1;
    else if (d->op == INT || d->op == FLOAT) n = s[2] == 64 ? 2 : 1;
    else if (d->op == VECTOR) n = (unsigned long long)d->count * type_components(m, d->element, depth + 1);
    else if (d->op == ARRAY && d->count < m->bound && m->id[d->count].op == CONSTANT)
        n = (unsigned long long)m->w[m->id[d->count].at + 3] * type_components(m, d->element, depth + 1);
    else if (d->op == STRUCT) {
        n = 0;
        for (unsigned i = 2; i < s[0] >> 16; i++) n += type_components(m, s[i], depth + 1);
    }
    return n < TOO_MANY ? (unsigned)n : TOO_MANY;
}
// Components of the stage's interface variables without a Location: built-ins and the gl_PerVertex block.
static unsigned builtin_components(const Module *m, unsigned storage) {
    unsigned long long n = 0;
    for (uint32_t i = 1; i < m->bound; i++)
        if (m->id[i].op == VARIABLE && m->id[i].storage == storage && m->id[i].loc >= 32)
            n += type_components(m, value_type(m, i), 0);
    return n < TOO_MANY ? (unsigned)n : TOO_MANY;
}

static int plan(Pair *p, unsigned vertex_components, unsigned fragment_components) {
    Module *v = &p->v, *f = &p->f;
    uint32_t used = 0;
    unsigned locations = (vertex_components < fragment_components ? vertex_components : fragment_components) / 4;
    if (v->member_location || f->member_location) return 0;
    if (!locations || locations > 32) locations = 32;
    for (uint32_t i = 1; i < v->bound; i++) {
        Id *d = &v->id[i];
        if (d->op != VARIABLE || d->storage != OUTPUT) continue;
        if (d->builtin == VIEWPORTINDEX) return 0;
        if (d->loc < 32) {
            if (!simple_type(v, value_type(v, i))) return 0; // arrays/matrices occupy multiple locations
            used |= 1u << d->loc;
        }
        uint32_t t = value_type(v, i);
        if (d->builtin == POSITION && t == v->vec4) p->position_var = i, p->position_member = UINT32_MAX;
        else if (t < v->bound && v->id[t].op == STRUCT && v->id[t].builtin == POSITION) {
            const uint32_t *s = v->w + v->id[t].at;
            unsigned member = v->id[t].member;
            if (member + 2 >= s[0] >> 16 || s[member + 2] != v->vec4) return 0;
            p->position_var = i, p->position_member = member;
        }
    }
    for (uint32_t i = 1; i < f->bound; i++) {
        Id *d = &f->id[i];
        if (d->op != VARIABLE || d->storage != INPUT) continue;
        if (d->builtin == FRAGCOORD && value_type(f, i) == f->vec4) p->coord = i;
        if (d->loc >= 32) continue;
        unsigned count = components(f, value_type(f, i));
        if (!simple_type(f, value_type(f, i))) return 0;
        used |= 1u << d->loc;
        if (!count || count > 4 || d->flags || interpolated_explicitly(f, i) || pointer_escapes(f, i)) continue;
        // Both stages must actually declare the location, with the same float type width.
        int found = 0;
        for (uint32_t j = 1; j < v->bound; j++)
            if (v->id[j].op == VARIABLE && v->id[j].storage == OUTPUT && v->id[j].loc == d->loc &&
                !v->id[j].flags && components(v, value_type(v, j)) == count) found = 1;
        if (found) p->vary[p->n++] = (Varying){.old = i, .type = value_type(f, i), .count = count};
    }
    if (!p->n || !p->position_var) return 0;
    for (p->location = 0; p->location < locations; p->location++)
        if (!(used >> p->location & 1)) break;
    if (p->location == locations) return 0;
    // Built-ins count against the same limits as the locations (Vulkan, "Location Assignment"). Each location in use
    // in either stage counts whole, as the vertex stage gets any the fragment stage reads and it lacks; the repair
    // adds one vec4 to each stage, and FragCoord to the fragment stage when it reads none.
    unsigned user = 4;
    for (uint32_t m = used; m; m &= m - 1) user += 4;
    unsigned vertex = builtin_components(v, OUTPUT), fragment = builtin_components(f, INPUT) + (p->coord ? 0 : 4);
    if (vertex >= TOO_MANY || fragment >= TOO_MANY ||
        user + vertex > vertex_components || user + fragment > fragment_components) return 0;
    // Ryujinx already declares the support UBO at binding 0. Extend that block instead of declaring a second,
    // differently typed UBO alias of the same binding: the shader has one consistent resource definition.
    for (uint32_t i = 1; i < f->bound; i++) {
        Id *d = &f->id[i];
        if (d->op != VARIABLE || d->storage != UNIFORM || d->descriptor_set || d->binding) continue;
        uint32_t t = value_type(f, i);
        if (!t || f->id[t].op != STRUCT || p->viewport) return 0;
        p->viewport = i, p->viewport_struct = t;
        p->viewport_member = (f->w[f->id[t].at] >> 16) - 2;
    }
    return 1;
}

// The shape of a 32-bit scalar or vector type: kind 0 float, 1 signed and 2 unsigned integer. 0 for anything else.
static int shape(const Module *m, uint32_t t, unsigned *kind, unsigned *count) {
    if (!t || t >= m->bound) return 0;
    const Id *d = &m->id[t];
    *count = 1;
    if (d->op == VECTOR) {
        if (d->count < 2 || d->count > 4) return 0;
        *count = d->count, t = d->element;
        if (!t || t >= m->bound) return 0;
        d = &m->id[t];
    }
    const uint32_t *s = m->w + d->at;
    if (d->op == FLOAT && s[2] == 32) return *kind = 0, 1;
    if (d->op == INT && s[2] == 32) return *kind = s[3] ? 1 : 2, 1;
    return 0;
}

// 1 when the vertex stage stores to a clip or cull distance, the layer or the viewport index: a geometry stage that
// drops them would change what is clipped or where it is drawn. A store to the whole gl_PerVertex block counts, and so
// does any use of such an output's pointer that the access-chain walk below cannot follow (pointer_escapes: a copied
// pointer, OpCopyMemory into it, a select, a phi or a call argument).
static int writes_clip_state(const Module *v) {
    for (uint32_t i = 1; i < v->bound; i++) {
        const Id *d = &v->id[i];
        if (d->op != VARIABLE || d->storage != OUTPUT) continue;
        uint32_t t = value_type(v, i);
        int clip = d->builtin == CLIPDISTANCE || d->builtin == CULLDISTANCE || d->builtin == LAYER ||
                   d->builtin == VIEWPORTINDEX || (t < v->bound && v->id[t].op == STRUCT && v->id[t].clip_members);
        if (clip && pointer_escapes(v, i)) return 1;
    }
    for (size_t at = v->first_function; at < v->n; at += v->w[at] >> 16) {
        const uint32_t *s = v->w + at;
        if ((s[0] & 65535) != STORE || (s[0] >> 16) < 3) continue;
        uint32_t q = s[1], first = 0;
        for (unsigned depth = 0; q < v->bound && (v->id[q].op == ACCESS || v->id[q].op == INACCESS) && depth < 64; depth++) {
            first = q;
            q = v->id[q].root;
        }
        if (q >= v->bound || v->id[q].op != VARIABLE || v->id[q].storage != OUTPUT) continue;
        uint32_t b = v->id[q].builtin;
        if (b == CLIPDISTANCE || b == CULLDISTANCE || b == LAYER || b == VIEWPORTINDEX) return 1;
        uint32_t t = value_type(v, q);
        if (t >= v->bound || v->id[t].op != STRUCT || !v->id[t].clip_members) continue;
        if (!first || (v->w[v->id[first].at] >> 16) < 5) return 1;
        uint32_t index = v->w[v->id[first].at + 4];
        if (index >= v->bound || v->id[index].op != CONSTANT) return 1;
        uint32_t member = v->w[v->id[index].at + 3];
        if (member >= 32 || v->id[t].clip_members >> member & 1) return 1;
    }
    return 0;
}

// Geometry mode, after plan: the fragment stage must read nothing a pass-through geometry stage cannot hand it, and
// every array the repair adds needs three free locations. Each repaired input and the clip position get a flat array
// of three; the inputs the repair leaves alone keep their locations and are passed through from the vertex stage.
static int plan_geometry(Pair *p, unsigned fragment_components, unsigned geometry_in, unsigned geometry_out,
                         unsigned geometry_total) {
    Module *v = &p->v, *f = &p->f;
    if (writes_clip_state(v)) return 0;
    uint32_t used = 0;
    p->npass = 0;
    for (uint32_t i = 1; i < f->bound; i++) {
        Id *d = &f->id[i];
        if (d->op != VARIABLE || d->storage != INPUT) continue;
        if (d->loc >= 32) {
            // Built-ins the rasterizer makes are fine; one the geometry stage would have to write (primitive id,
            // layer, viewport index, clip distances, point coordinates) or an input block without a location is not.
            uint32_t b = d->builtin;
            if (b != FRAGCOORD && b != FRONTFACING && b != SAMPLEID && b != SAMPLEPOSITION && b != SAMPLEMASK &&
                b != HELPERINVOCATION) return 0;
            continue;
        }
        int repaired = 0;
        for (unsigned k = 0; k < p->n; k++) repaired |= p->vary[k].old == i;
        if (repaired) continue;
        unsigned kind, count, vkind, vcount;
        // A flat input takes the provoking vertex's value. Vulkan lets a geometry stage receive a triangle's vertices
        // rotated (winding kept), so the pass-through stage cannot tell which vertex provoked the original triangle:
        // a pair with a flat input the repair leaves alone keeps its original path. Integer inputs are always flat.
        if (d->interp & (I_COMPONENT | I_PERVERTEX | I_FLAT) || !shape(f, value_type(f, i), &kind, &count) || kind ||
            used >> d->loc & 1)
            return 0;
        int found = 0;
        for (uint32_t j = 1; j < v->bound; j++) {
            const Id *o = &v->id[j];
            if (o->op == VARIABLE && o->storage == OUTPUT && o->loc == d->loc && !(o->interp & I_COMPONENT) &&
                shape(v, value_type(v, j), &vkind, &vcount) && vkind == kind && vcount == count) found = 1;
        }
        if (!found) return 0;
        used |= 1u << d->loc;
        p->pass[p->npass++] = (Passed){.loc = d->loc, .kind = kind, .count = count,
                                       .interp = d->interp & (I_FLAT | I_NOPERSPECTIVE | I_CENTROID | I_SAMPLE)};
    }
    unsigned limit = fragment_components < geometry_out ? fragment_components : geometry_out;
    unsigned locations = limit / 4 < 32 ? limit / 4 : 32;
    // Location indices have their own limit, a quarter of the stage's components: the geometry stage reads the clip
    // position at the spare location, each repaired input at its own and each passed input at its own, and writes
    // each passed input back at that location.
    unsigned in_locations = geometry_in / 4;
    if (p->location >= in_locations) return 0;
    for (unsigned k = 0; k < p->n; k++)
        if (f->id[p->vary[k].old].loc >= in_locations) return 0;
    for (unsigned k = 0; k < p->npass; k++)
        if (p->pass[k].loc >= in_locations || p->pass[k].loc >= locations) return 0;
    uint32_t *base[33];
    for (unsigned k = 0; k < p->n; k++) base[k] = &p->vary[k].base;
    base[p->n] = &p->position_base;
    for (unsigned k = 0, l = 0; k <= p->n; k++) {
        while (l + 3 <= locations && (used >> l & 7)) l++;
        if (l + 3 > locations) return 0;
        *base[k] = l, used |= 7u << l, l += 3;
    }
    unsigned arrays = 12 * (p->n + 1), passed = 4 * p->npass;
    unsigned fragment = builtin_components(f, INPUT) + (p->coord ? 0 : 4) + passed + arrays;
    unsigned out = 4 + passed + arrays, in = 4 + 4 * p->n + passed;
    return fragment <= fragment_components && out <= geometry_out && 3 * out <= geometry_total && in <= geometry_in;
}

static void declare(Pair *p) {
    Module *v = &p->v, *f = &p->f;
    if (!v->uint_t) { v->uint_t = fresh(v); E(&v->declarations, INT, v->uint_t, 32, 0); }
    if (!f->uint_t) { f->uint_t = fresh(f); E(&f->declarations, INT, f->uint_t, 32, 0); }
    if (!f->bool_t) { f->bool_t = fresh(f); E(&f->declarations, BOOL, f->bool_t); }
    p->v_output_ptr = pointer(v, OUTPUT, v->vec4);
    p->position_out = fresh(v);
    E(&v->declarations, VARIABLE, p->v_output_ptr, p->position_out, OUTPUT);
    E(&v->annotations, DECORATE, p->position_out, LOCATION, p->location);
    if (p->position_member != UINT32_MAX) p->v_index = constant(v, v->uint_t, p->position_member);

    uint32_t length = constant(f, f->uint_t, 3), array = fresh(f);
    E(&f->declarations, ARRAY, array, f->vec4, length);
    uint32_t ptr = pointer(f, INPUT, array);
    p->position_in = fresh(f);
    E(&f->declarations, VARIABLE, ptr, p->position_in, INPUT);
    // Barycentric mode reads the vertices' own outputs; geometry mode reads flat arrays the geometry stage fills.
    unsigned per_vertex = p->geometry ? FLAT : PERVERTEX;
    E(&f->annotations, DECORATE, p->position_in, LOCATION, p->geometry ? p->position_base : p->location);
    E(&f->annotations, DECORATE, p->position_in, per_vertex);
    if (!p->coord) {
        ptr = pointer(f, INPUT, f->vec4); p->coord = fresh(f);
        E(&f->declarations, VARIABLE, ptr, p->coord, INPUT);
        E(&f->annotations, DECORATE, p->coord, BUILTIN, FRAGCOORD);
    }
    if (p->viewport_struct) {
        E(&f->annotations, MEMBER, p->viewport_struct, p->viewport_member, OFFSET, VK_VARYING_VIEWPORT_OFFSET);
    } else {
        uint32_t block = fresh(f);
        E(&f->declarations, STRUCT, block, f->vec4);
        E(&f->annotations, DECORATE, block, BLOCK);
        E(&f->annotations, MEMBER, block, 0, OFFSET, VK_VARYING_VIEWPORT_OFFSET);
        ptr = pointer(f, UNIFORM, block); p->viewport = fresh(f);
        E(&f->declarations, VARIABLE, ptr, p->viewport, UNIFORM);
        E(&f->annotations, DECORATE, p->viewport, SET, 0);
        E(&f->annotations, DECORATE, p->viewport, BINDING, 0);
    }

    for (unsigned i = 0; i < p->n; i++) {
        Varying *a = &p->vary[i];
        array = fresh(f); E(&f->declarations, ARRAY, array, a->type, length);
        ptr = pointer(f, INPUT, array);
        a->array_var = fresh(f);
        E(&f->declarations, VARIABLE, ptr, a->array_var, INPUT);
        E(&f->annotations, DECORATE, a->array_var, LOCATION, p->geometry ? a->base : f->id[a->old].loc);
        E(&f->annotations, DECORATE, a->array_var, per_vertex);
        a->private_ptr = pointer(f, PRIVATE, a->type);
        a->input_ptr = pointer(f, INPUT, a->type);
        p->root[a->old] = a->old;
        p->private_ptr[a->old] = a->private_ptr;
    }
    // The generated Private variables retain the original ids; every original load/access chain keeps its meaning.
    for (uint32_t i = 1; i < f->bound; i++) {
        Id *d = &f->id[i];
        if (d->op != ACCESS && d->op != INACCESS) continue;
        // Walk the base chain rather than relying on result-id order.
        uint32_t root = d->root;
        for (unsigned depth = 0; root < f->bound && !p->root[root] && f->id[root].root && depth < 64; depth++) root = f->id[root].root;
        if (root < f->bound && p->root[root]) {
            p->root[i] = p->root[root];
            p->private_ptr[i] = pointer(f, PRIVATE, f->id[d->type].element);
        }
    }
}

static void fragment_body(Pair *p) {
    Module *f = &p->f; Words *b = &p->fbody;
    uint32_t index[3];
    for (unsigned i = 0; i < 3; i++) index[i] = constant(f, f->uint_t, i);
    uint32_t input_ptr = pointer(f, INPUT, f->vec4), uniform_ptr = pointer(f, UNIFORM, f->vec4);
    uint32_t coord = load(f, b, f->vec4, p->coord);
    uint32_t vp_index = p->viewport_member ? constant(f, f->uint_t, p->viewport_member) : index[0];
    uint32_t vp = indexed_load(f, b, uniform_ptr, f->vec4, p->viewport, vp_index);
    uint32_t two = constant(f, f->float_t, 0x40000000), minus_one = constant(f, f->float_t, 0xbf800000);
    uint32_t q[2];
    for (unsigned c = 0; c < 2; c++) {
        uint32_t pixel = extract(f, b, coord, c), origin = extract(f, b, vp, c), extent = extract(f, b, vp, c + 2);
        uint32_t relative = binary(f, b, FDIV, binary(f, b, FSUB, pixel, origin), extent);
        q[c] = emit_fma(f, b, relative, two, minus_one);
    }
    uint32_t vec[3], w[3], abs_w[3];
    for (unsigned i = 0; i < 3; i++) {
        vec[i] = indexed_load(f, b, input_ptr, f->vec4, p->position_in, index[i]);
        w[i] = extract(f, b, vec[i], 3);
        abs_w[i] = emit_math1(f, b, FABS, w[i]);
    }
    // One scale for all three vertices leaves the weights unchanged (it cancels in edge / sum) but keeps the
    // determinant's products in range: scaled by the largest |w|, the relative coordinates stay near the size of the
    // projected triangle whatever the clip-space scale, where unscaled they square it and can overflow or underflow.
    uint32_t one = constant(f, f->float_t, 0x3f800000);
    uint32_t largest = emit_math2(f, b, FMAX, abs_w[0], emit_math2(f, b, FMAX, abs_w[1], abs_w[2]));
    uint32_t inverse = binary(f, b, FDIV, one, largest);
    uint32_t relative[3][2];
    for (unsigned i = 0; i < 3; i++) {
        for (unsigned c = 0; c < 2; c++) {
            uint32_t negative_q = binary(f, b, FMUL, q[c], minus_one);
            relative[i][c] = binary(f, b, FMUL, emit_fma(f, b, negative_q, w[i], extract(f, b, vec[i], c)), inverse);
        }
    }
    uint32_t edge[3];
    for (unsigned i = 0; i < 3; i++) {
        uint32_t *a = relative[(i + 1) % 3], *d = relative[(i + 2) % 3];
        // Shift the homogeneous coordinates to the fragment before taking the determinant. Expanding the cross
        // product around the viewport origin subtracts large nearly equal terms for small/thin triangles, causing
        // wildly wrong weights (including negative ones) on close-up details. FMA keeps the local subtraction precise.
        uint32_t negative = binary(f, b, FMUL, binary(f, b, FMUL, a[1], d[0]), minus_one);
        edge[i] = emit_fma(f, b, a[0], d[1], negative);
    }
    uint32_t sum = binary(f, b, FADD, edge[0], binary(f, b, FADD, edge[1], edge[2]));
    uint32_t weights[3];
    for (unsigned i = 0; i < 3; i++) weights[i] = binary(f, b, FDIV, edge[i], sum);
    for (unsigned i = 0; i < p->n; i++) {
        Varying *a = &p->vary[i]; uint32_t values[3], out[4] = {0};
        for (unsigned j = 0; j < 3; j++) values[j] = indexed_load(f, b, a->input_ptr, a->type, a->array_var, index[j]);
        for (unsigned c = 0; c < a->count; c++) {
            uint32_t x[3];
            for (unsigned j = 0; j < 3; j++) x[j] = a->count == 1 ? values[j] : extract(f, b, values[j], c);
            // A weighted sum: a vertex of weight 0 contributes nothing, however large its value, so a fragment on an
            // edge gets the edge's own values. Rounded weights need not sum to 1, so a constant attribute takes its
            // value directly.
            uint32_t sum_c = emit_fma(f, b, weights[0], x[0], emit_fma(f, b, weights[1], x[1], binary(f, b, FMUL, weights[2], x[2])));
            uint32_t same = emit_bool(f, b, LAND, emit_bool(f, b, FORDEQUAL, x[0], x[1]), emit_bool(f, b, FORDEQUAL, x[1], x[2]));
            out[c] = fresh(f); E(b, SELECT, f->float_t, out[c], same, x[0], sum_c);
        }
        uint32_t result = out[0];
        if (a->count > 1) {
            result = fresh(f); uint32_t args[6] = {a->type, result, out[0], out[1], out[2], out[3]};
            inst(b, CONSTRUCT, args, a->count + 2);
        }
        E(b, STORE, a->old, result);
    }
}

static int listed(const Words *args, size_t from, uint32_t id) {
    for (size_t i = from; i < args->n; i++)
        if (args->p[i] == id) return 1;
    return 0;
}

static int rewrite(Pair *p, Module *m, int fragment, Words *out) {
    const uint32_t *w = m->w;
    append(out, w, 5);
    size_t at = 5;
    while (at < m->n && (w[at] & 65535) == CAP) { unsigned n = w[at] >> 16; append(out, w + at, n); at += n; }
    if (fragment && !p->geometry) E(out, CAP, BARYCENTRIC);
    while (at < m->n && (w[at] & 65535) == EXT) { unsigned n = w[at] >> 16; append(out, w + at, n); at += n; }
    if (fragment && !p->geometry) string_inst(out, EXT, "SPV_KHR_fragment_shader_barycentric");
    if (fragment && !m->glsl) {
        m->glsl = fresh(m);
        const char *s = "GLSL.std.450"; uint32_t args[5] = {m->glsl, 0, 0, 0, 0};
        // Twelve text bytes need a fourth word for the NUL terminator, in addition to the result id.
        memcpy(args + 1, s, strlen(s)); inst(out, IMPORT, args, sizeof args / sizeof *args);
    }
    // Generate function instructions first, so all their types/constants and decorations precede OpFunction.
    if (fragment) fragment_body(p);
    Words globals = {0};
    int annotations = 0, declarations = 0, in_entry = 0, entry_label = 0, initialized = 0;
    for (; at < m->n;) {
        const uint32_t *s = w + at; unsigned n = s[0] >> 16, op = s[0] & 65535;
        if (!annotations && op >= 19 && op <= 39) {
            append(out, m->annotations.p, m->annotations.n); annotations = 1;
        }
        if (op == FUNCTION && !declarations) {
            append(out, m->declarations.p, m->declarations.n);
            append(out, globals.p, globals.n); declarations = 1;
        }
        if (op == ENTRY) {
            size_t prefix = 3;
            while (prefix < n && !memchr(s + prefix++, 0, 4)) {}
            Words args = {0}; append(&args, s + 1, prefix - 1);
            for (size_t i = prefix; i < n; i++) {
                if (fragment && s[i] < m->bound && p->root[s[i]] && w[1] < 0x00010400) continue;
                append(&args, s + i, 1);
            }
            if (fragment) {
                append(&args, &p->position_in, 1);
                for (unsigned i = 0; i < p->n; i++) append(&args, &p->vary[i].array_var, 1);
                // A declared but unused FragCoord or support UBO may be missing from the list; the repair reads both.
                // Inputs are listed in every version, other globals from SPIR-V 1.4.
                if (!listed(&args, prefix - 1, p->coord)) append(&args, &p->coord, 1);
                if (w[1] >= 0x00010400 && !listed(&args, prefix - 1, p->viewport)) append(&args, &p->viewport, 1);
            } else append(&args, &p->position_out, 1);
            inst(out, ENTRY, args.p, args.n); if (args.failed) out->failed = 1; free(args.p);
        } else if (fragment && op == STRUCT && s[1] == p->viewport_struct) {
            Words args = {0}; append(&args, s + 1, n - 1); append(&args, &m->vec4, 1);
            inst(out, STRUCT, args.p, args.n); if (args.failed) out->failed = 1; free(args.p);
        } else if (fragment && op == DECORATE && n >= 3 && s[1] < m->bound && p->root[s[1]] &&
                   (s[2] == LOCATION || s[2] == NOPERSPECTIVE || s[2] == FLAT || s[2] == CENTROID || s[2] == SAMPLE || s[2] == COMPONENT)) {
            // Location and interpolation belong to the new per-vertex input, not its Private copy.
        } else {
            if (op == FUNCTION) in_entry = s[2] == m->entry;
            if (in_entry && op == LABEL) entry_label = 1;
            else if (fragment && in_entry && entry_label && !initialized && op != VARIABLE && op != 8 && op != 317) {
                append(out, p->fbody.p, p->fbody.n); initialized = 1;
            }
            if (fragment && (op == VARIABLE || op == ACCESS || op == INACCESS) && n >= 4 && s[2] < m->bound && p->root[s[2]]) {
                Words args = {0}; append(&args, s + 1, n - 1);
                if (args.failed) { free(globals.p); free(args.p); return 0; }
                args.p[0] = p->private_ptr[s[2]];
                if (op == VARIABLE) args.p[2] = PRIVATE;
                inst(op == VARIABLE && !declarations ? &globals : out, op, args.p, args.n); free(args.p);
            } else {
                if (!fragment && in_entry && op == RETURN) {
                    uint32_t ptr = p->position_var;
                    if (p->position_member != UINT32_MAX) {
                        ptr = fresh(m); E(out, ACCESS, p->v_output_ptr, ptr, p->position_var, p->v_index);
                    }
                    uint32_t pos = load(m, out, m->vec4, ptr);
                    E(out, STORE, p->position_out, pos);
                }
                append(op == VARIABLE && !declarations ? &globals : out, s, n);
            }
        }
        at += n;
    }
    int failed = globals.failed; free(globals.p);
    if (failed || out->failed || m->annotations.failed || m->declarations.failed || (fragment && (!initialized || p->fbody.failed))) return 0;
    out->p[3] = m->next;
    return 1;
}

// ---- geometry mode: the pass-through geometry stage

enum { G_VOID = 19, G_FUNCTION_TYPE = 33, G_FUNCTION_END = 56, G_EMIT = 218, G_END_PRIMITIVE = 219,
       G_CAP_GEOMETRY = 2, G_CAP_SAMPLE_RATE = 35, G_MODEL = 14, G_STAGE = 3, G_TRIANGLES = 22, G_INVOCATIONS = 0, G_STRIP = 29, G_VERTICES = 26 };

typedef struct {
    Words ann, types, vars, body;
    uint32_t next, scalar[3], vec[3][5], arr[3][5], three;
    uint32_t ptr[64][3]; unsigned nptr;   // storage class, type, pointer id
} Gs;
static uint32_t g_type(Gs *g, unsigned kind, unsigned count) {
    if (count == 1) return g->scalar[kind];
    if (!g->vec[kind][count]) { g->vec[kind][count] = g->next++; E(&g->types, VECTOR, g->vec[kind][count], g->scalar[kind], count); }
    return g->vec[kind][count];
}
static uint32_t g_array(Gs *g, unsigned kind, unsigned count) {
    if (!g->arr[kind][count]) {
        uint32_t element = g_type(g, kind, count);
        g->arr[kind][count] = g->next++;
        E(&g->types, ARRAY, g->arr[kind][count], element, g->three);
    }
    return g->arr[kind][count];
}
static uint32_t g_pointer(Gs *g, uint32_t storage, uint32_t type) {
    for (unsigned i = 0; i < g->nptr; i++)
        if (g->ptr[i][0] == storage && g->ptr[i][1] == type) return g->ptr[i][2];
    uint32_t id = g->next++;
    E(&g->types, POINTER, id, storage, type);
    if (g->nptr < 64) g->ptr[g->nptr][0] = storage, g->ptr[g->nptr][1] = type, g->ptr[g->nptr++][2] = id;
    return id;
}
static uint32_t g_variable(Gs *g, Words *iface, uint32_t storage, uint32_t type, uint32_t location) {
    uint32_t id = g->next++;
    E(&g->vars, VARIABLE, g_pointer(g, storage, type), id, storage);
    if (location != UINT32_MAX) E(&g->ann, DECORATE, id, LOCATION, location);
    append(iface, &id, 1);
    return id;
}
static void g_interp(Gs *g, uint32_t id, unsigned interp) {
    if (interp & I_FLAT) E(&g->ann, DECORATE, id, FLAT);
    if (interp & I_NOPERSPECTIVE) E(&g->ann, DECORATE, id, NOPERSPECTIVE);
    if (interp & I_CENTROID) E(&g->ann, DECORATE, id, CENTROID);
    if (interp & I_SAMPLE) E(&g->ann, DECORATE, id, SAMPLE);
}

// Triangles in, the same triangle out, vertex by vertex in the input order (winding and provoking vertex unchanged).
// Each vertex gets its position and the inputs the repair leaves alone; every vertex also gets, as flat arrays, the
// three vertices' clip positions and repaired values. The stage reads the clip position the rewritten vertex stage
// writes at its spare location, not gl_in, so it declares no gl_PerVertex input block to match the vertex stage's.
static int geometry_stage(const Pair *p, Words *out) {
    Gs g = {.next = 1};
    Words iface = {0};
    uint32_t main_fn = g.next++, void_t = g.next++, fn_t = g.next++;
    g.scalar[0] = g.next++, g.scalar[1] = g.next++, g.scalar[2] = g.next++, g.three = g.next++;
    E(&g.types, G_VOID, void_t);
    E(&g.types, G_FUNCTION_TYPE, fn_t, void_t);
    E(&g.types, FLOAT, g.scalar[0], 32);
    E(&g.types, INT, g.scalar[1], 32, 1);
    E(&g.types, INT, g.scalar[2], 32, 0);
    E(&g.types, CONSTANT, g.scalar[2], g.three, 3);
    uint32_t vec4 = g_type(&g, 0, 4), positions = g_array(&g, 0, 4);
    uint32_t position = g_variable(&g, &iface, OUTPUT, vec4, UINT32_MAX);
    E(&g.ann, DECORATE, position, BUILTIN, POSITION);
    uint32_t position_in = g_variable(&g, &iface, INPUT, positions, p->location);
    uint32_t position_out = g_variable(&g, &iface, OUTPUT, positions, p->position_base);
    g_interp(&g, position_out, I_FLAT);
    uint32_t vin[32], vout[32], vtype[32], pin[32], pout[32], ptype[32];
    for (unsigned k = 0; k < p->n; k++) {
        const Varying *a = &p->vary[k];
        vtype[k] = g_array(&g, 0, a->count);
        vin[k] = g_variable(&g, &iface, INPUT, vtype[k], p->f.id[a->old].loc);
        vout[k] = g_variable(&g, &iface, OUTPUT, vtype[k], a->base);
        g_interp(&g, vout[k], I_FLAT);
    }
    for (unsigned k = 0; k < p->npass; k++) {
        const Passed *a = &p->pass[k];
        ptype[k] = g_type(&g, a->kind, a->count);
        pin[k] = g_variable(&g, &iface, INPUT, g_array(&g, a->kind, a->count), a->loc);
        pout[k] = g_variable(&g, &iface, OUTPUT, ptype[k], a->loc);
        g_interp(&g, pout[k], a->interp);
    }
    Words *b = &g.body;
    E(b, FUNCTION, void_t, main_fn, 0, fn_t);
    E(b, LABEL, g.next++);
    uint32_t all_positions = g.next++, values[32], passed[32];
    E(b, LOAD, positions, all_positions, position_in);
    for (unsigned k = 0; k < p->n; k++) {
        values[k] = g.next++;
        E(b, LOAD, vtype[k], values[k], vin[k]);
    }
    for (unsigned k = 0; k < p->npass; k++) {
        passed[k] = g.next++;
        E(b, LOAD, g_array(&g, p->pass[k].kind, p->pass[k].count), passed[k], pin[k]);
    }
    for (unsigned i = 0; i < 3; i++) {
        uint32_t x = g.next++;
        E(b, EXTRACT, vec4, x, all_positions, i);
        E(b, STORE, position, x);
        E(b, STORE, position_out, all_positions);
        for (unsigned k = 0; k < p->n; k++) E(b, STORE, vout[k], values[k]);
        for (unsigned k = 0; k < p->npass; k++) {
            uint32_t y = g.next++;
            E(b, EXTRACT, ptype[k], y, passed[k], i);
            E(b, STORE, pout[k], y);
        }
        E(b, G_EMIT);
    }
    E(b, G_END_PRIMITIVE);
    E(b, RETURN);
    E(b, G_FUNCTION_END);

    uint32_t header[5] = {0x07230203, 0x00010000, 0, 0, 0};
    append(out, header, 5);
    E(out, CAP, 1);   // Shader
    E(out, CAP, G_CAP_GEOMETRY);
    // A passed input decorated Sample keeps the decoration on its output, which needs SampleRateShading. The device
    // has it: the fragment stage already declares that input.
    int sample = 0;
    for (unsigned k = 0; k < p->npass; k++) sample |= (p->pass[k].interp & I_SAMPLE) != 0;
    if (sample) E(out, CAP, G_CAP_SAMPLE_RATE);
    E(out, G_MODEL, 0, 1);   // Logical, GLSL450
    Words entry = {0};
    uint32_t head[2] = {G_STAGE, main_fn}, name[2] = {0, 0};
    memcpy(name, "main", 4);
    append(&entry, head, 2), append(&entry, name, 2), append(&entry, iface.p, iface.n);
    if (!entry.failed) inst(out, ENTRY, entry.p, entry.n);
    E(out, MODE, main_fn, G_TRIANGLES);
    E(out, MODE, main_fn, G_INVOCATIONS, 1);
    E(out, MODE, main_fn, G_STRIP);
    E(out, MODE, main_fn, G_VERTICES, 3);
    append(out, g.ann.p, g.ann.n), append(out, g.types.p, g.types.n), append(out, g.vars.p, g.vars.n);
    append(out, g.body.p, g.body.n);
    int ok = !entry.failed && !iface.failed && !g.ann.failed && !g.types.failed && !g.vars.failed && !g.body.failed &&
             !out->failed && g.nptr < 64;
    if (ok) out->p[3] = g.next;
    free(entry.p), free(iface.p), free(g.ann.p), free(g.types.p), free(g.vars.p), free(g.body.p);
    return ok;
}

static int rewrite_pair(const uint32_t *vs, size_t vn, const uint32_t *fs, size_t fn, const unsigned limits[6],
                        int geometry, uint32_t **vout, size_t *vwords, uint32_t **gout, size_t *gwords,
                        uint32_t **fout, size_t *fwords) {
    *vout = *fout = NULL; *vwords = *fwords = 0;
    if (gout) *gout = NULL, *gwords = 0;
    Pair p = {.geometry = geometry}; Words v = {0}, f = {0}, gs = {0}; int result = 0, parsed;
    if ((parsed = parse(&p.v, vs, vn, 0)) <= 0 || (parsed = parse(&p.f, fs, fn, 4)) <= 0) {
        result = parsed < 0 ? -1 : 0;
        goto done;
    }
    if (!plan(&p, limits[0], limits[1])) goto done;
    if (geometry && !plan_geometry(&p, limits[1], limits[2], limits[3], limits[4])) goto done;
    // From here on the pair is transformable: a failure is an allocation failure, which a later call may not hit.
    result = -1;
    p.root = calloc(p.f.bound, sizeof *p.root), p.private_ptr = calloc(p.f.bound, sizeof *p.private_ptr);
    if (!p.root || !p.private_ptr) goto done;
    declare(&p);
    if (!rewrite(&p, &p.v, 0, &v) || !rewrite(&p, &p.f, 1, &f)) goto done;
    if (geometry && !geometry_stage(&p, &gs)) goto done;
    *vout = v.p, *vwords = v.n, *fout = f.p, *fwords = f.n;
    if (geometry) *gout = gs.p, *gwords = gs.n, gs.p = NULL;
    v.p = f.p = NULL; result = (int)p.n;
done:
    free(p.v.id), free(p.f.id), free(p.root), free(p.private_ptr), free(v.p), free(f.p), free(gs.p);
    free(p.v.annotations.p), free(p.v.declarations.p), free(p.f.annotations.p), free(p.f.declarations.p);
    free(p.fbody.p);
    return result;
}

int vk_varying_rewrite(const uint32_t *vs, size_t vn, const uint32_t *fs, size_t fn,
                       unsigned vertex_components, unsigned fragment_components,
                       uint32_t **vout, size_t *vwords, uint32_t **fout, size_t *fwords) {
    const unsigned limits[6] = {vertex_components, fragment_components};
    return rewrite_pair(vs, vn, fs, fn, limits, 0, vout, vwords, NULL, NULL, fout, fwords);
}

int vk_varying_rewrite_geometry(const uint32_t *vs, size_t vn, const uint32_t *fs, size_t fn, const VkVaryingLimits *l,
                                uint32_t **vout, size_t *vwords, uint32_t **gout, size_t *gwords,
                                uint32_t **fout, size_t *fwords) {
    const unsigned limits[6] = {l->vertex_out, l->fragment_in, l->geometry_in, l->geometry_out, l->geometry_total};
    return rewrite_pair(vs, vn, fs, fn, limits, 1, vout, vwords, gout, gwords, fout, fwords);
}
