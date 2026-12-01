// DXBC -> MSL for mowas_2.exe's shaders (SM 5.0 vertex/pixel shaders; see dxbc_msl.h).
//
// Registers are untyped 32-bit in DXBC, so every register is a float4 in MSL and integer instructions reinterpret
// it with as_type<>. Each instruction becomes one statement: `dst.mask = expr`, where each source is swizzled to
// the destination's components. Varyings are linked by semantic (user(TEXCOORD3)), like D3D, not by register.
// Bindings: cb slot n -> [[buffer(n)]], t n -> [[texture(n)]], s n -> [[sampler(n)]]; vertex buffers come in
// through [[stage_in]] with attribute index = input register (d3d11.m builds the vertex descriptor);
// VS: [[buffer(14)]] is vpfix, [0] a clip-space scale/offset for SV_Position (d3d11.m, identity unless needed), [1].x the draw's first vertex (SV_VertexID).
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dxbc_msl.h"

// ---- output text and a scratch arena for expression strings ---------------------------------------------------
typedef struct { char *s; size_t n, cap; } Str;
static void put(Str *b, const char *fmt, ...) {
    va_list a, a2;
    va_start(a, fmt);
    va_copy(a2, a);
    int k = vsnprintf(NULL, 0, fmt, a);
    va_end(a);
    if (b->n + k + 1 > b->cap) {
        b->cap = (b->n + k + 1) * 2;
        b->s = realloc(b->s, b->cap);
    }
    vsnprintf(b->s + b->n, k + 1, fmt, a2);
    va_end(a2);
    b->n += k;
}
static char ARENA[1 << 20];
static size_t ARENA_N;
static char *fmt(const char *f, ...) {
    va_list a;
    va_start(a, f);
    size_t room = sizeof ARENA - ARENA_N;
    int k = vsnprintf(ARENA + ARENA_N, room, f, a);
    va_end(a);
    if ((size_t)k + 1 > room) { fprintf(stderr, "[dxbc] expression arena full\n"); abort(); }
    char *s = ARENA + ARENA_N;
    ARENA_N += k + 1;
    return s;
}

// ---- operands -------------------------------------------------------------------------------------------------
enum { T_TEMP, T_INPUT, T_OUTPUT, T_ITEMP, T_IMM32, T_IMM64, T_SAMPLER, T_RESOURCE, T_CB, T_ICB, T_NULL = 13 };
enum { M_MASK, M_SWZ, M_SEL1 };
typedef struct Op Op;
struct Op {
    uint32_t type, ncomp, mode, mask, dims, mod;  // mod: 1 neg, 2 abs, 3 abs+neg
    uint8_t swz[4];
    struct { uint32_t imm; Op *rel; } idx[3];
    uint32_t imm[4];
};
static Op POOL[64];
static int NPOOL;
static const char *ERR;

static const uint32_t *parse_op(const uint32_t *p, Op *o) {
    uint32_t t = *p++;
    memset(o, 0, sizeof *o);
    o->ncomp = t & 3, o->mode = (t >> 2) & 3, o->type = (t >> 12) & 0xff, o->dims = (t >> 20) & 3;
    o->mask = 0xf;
    for (int i = 0; i < 4; i++) o->swz[i] = i;
    if (o->ncomp == 2) {
        if (o->mode == M_MASK) o->mask = (t >> 4) & 0xf;
        else if (o->mode == M_SWZ) for (int i = 0; i < 4; i++) o->swz[i] = (t >> (4 + 2 * i)) & 3;
        else for (int i = 0; i < 4; i++) o->swz[i] = (t >> 4) & 3;
    } else if (o->ncomp == 1) {
        for (int i = 0; i < 4; i++) o->swz[i] = 0;
    }
    for (uint32_t e = t; e >> 31;) {
        e = *p++;
        if ((e & 0x3f) == 1) o->mod = (e >> 6) & 0xff;
    }
    for (uint32_t d = 0; d < o->dims; d++) {
        uint32_t rep = (t >> (22 + 3 * d)) & 7;
        if (rep == 0 || rep == 3) o->idx[d].imm = *p++;
        else if (rep == 1 || rep == 4) { o->idx[d].imm = p[1]; p += 2; }  // 64-bit index: low dword is enough
        if (rep >= 2) {
            if (NPOOL >= (int)(sizeof POOL / sizeof *POOL)) { ERR = "operand pool full"; return p; }
            o->idx[d].rel = &POOL[NPOOL++];
            p = parse_op(p, o->idx[d].rel);
        }
    }
    if (o->type == T_IMM32) for (uint32_t i = 0; i < (o->ncomp == 2 ? 4u : 1u); i++) o->imm[i] = *p++;
    if (o->type == T_IMM64) { ERR = "64-bit immediates"; p += o->ncomp == 2 ? 8 : 2; }
    return p;
}

static const char *const SUF = "xyzw";
static const char *tyname(char ty, int n) {
    const char *b = ty == 'i' ? "int" : ty == 'u' ? "uint" : "float";
    return n == 1 ? b : fmt("%s%d", b, n);
}
static const char *swz_str(const uint8_t *c, int n) {
    char s[5];
    for (int i = 0; i < n; i++) s[i] = SUF[c[i]];
    s[n] = 0;
    return fmt("%s", s);
}

static char *src(Op *o, int n, const int *sel, char ty);
static const char *index_expr(Op *o, int d) {
    if (!o->idx[d].rel) return fmt("%u", o->idx[d].imm);
    static const int X[4] = {0};
    char *r = src(o->idx[d].rel, 1, X, 'i');
    return o->idx[d].imm ? fmt("(%s + %u)", r, o->idx[d].imm) : r;
}
// The register an operand names, as a float4 expression.
static const char *reg(Op *o) {
    switch (o->type) {
    case T_TEMP: return fmt("r%u", o->idx[0].imm);
    case T_INPUT: return fmt("v%u", o->idx[0].imm);
    case T_OUTPUT: return fmt("o%u", o->idx[0].imm);
    case T_ITEMP: return fmt("x%u[%s]", o->idx[0].imm, index_expr(o, 1));
    case T_CB: return fmt("cb%u[%s]", o->idx[0].imm, index_expr(o, 1));
    case T_ICB: return fmt("as_type<float4>(icb[%s])", index_expr(o, 0));
    }
    ERR = "operand type";
    return "0";
}
// Source operand as an n-component expression of type ty ('f', 'i', 'u'); sel[i] is the operand component feeding
// result component i (the destination's write-mask components, or fixed ones for dot products and coordinates).
static char *src(Op *o, int n, const int *sel, char ty) {
    char *e;
    if (o->type == T_IMM32) {
        Str b = {0};
        for (int i = 0; i < n; i++) put(&b, "%s0x%xu", i ? ", " : "", o->imm[o->ncomp == 2 ? sel[i] : 0]);
        e = n == 1 ? fmt("%s", b.s) : fmt("uint%d(%s)", n, b.s);
        free(b.s);
        if (ty != 'u') e = fmt("as_type<%s>(%s)", tyname(ty, n), e);
    } else {
        uint8_t c[4];
        for (int i = 0; i < n; i++) c[i] = o->swz[sel[i]];
        const char *r = reg(o);
        e = ty == 'f' ? fmt("%s.%s", r, swz_str(c, n)) : fmt("as_type<%s>(%s).%s", tyname(ty, 4), r, swz_str(c, n));
    }
    if (o->mod & 2) e = fmt("abs(%s)", e);
    if (o->mod & 1) e = fmt("(-%s)", e);
    return e;
}

// ---- signatures (ISGN / OSGN) --------------------------------------------------------------------------------
typedef struct { char name[32]; uint32_t index, sv, type, reg, mask; } Sig;
static int parse_sig(const uint8_t *chunk, Sig *s, int max) {
    uint32_t n, off;
    memcpy(&n, chunk, 4);
    if ((int)n > max) n = max;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = chunk + 8 + 24 * i;
        memcpy(&off, e, 4);
        snprintf(s[i].name, sizeof s[i].name, "%s", (const char *)chunk + off);
        for (char *q = s[i].name; *q; q++) *q = toupper((unsigned char)*q);
        memcpy(&s[i].index, e + 4, 4), memcpy(&s[i].sv, e + 8, 4), memcpy(&s[i].type, e + 12, 4), memcpy(&s[i].reg, e + 16, 4);
        s[i].mask = e[20];
    }
    return n;
}
static int bits(uint32_t m) { return __builtin_popcount(m); }
static const char *mask_swz(uint32_t m) {
    char s[5];
    int n = 0;
    for (int i = 0; i < 4; i++) if (m >> i & 1) s[n++] = SUF[i];
    s[n] = 0;
    return fmt("%s", s);
}

// ---- translation ---------------------------------------------------------------------------------------------
enum {
    OP_ADD = 0, OP_AND = 1, OP_BREAK = 2, OP_BREAKC = 3, OP_CONTINUE = 7, OP_CONTINUEC = 8, OP_DERIV_RTX = 11,
    OP_DERIV_RTY = 12, OP_DISCARD = 13, OP_DIV = 14, OP_DP2 = 15, OP_DP3 = 16, OP_DP4 = 17, OP_ELSE = 18,
    OP_ENDIF = 21, OP_ENDLOOP = 22, OP_EQ = 24, OP_EXP = 25, OP_FRC = 26, OP_FTOI = 27, OP_FTOU = 28, OP_GE = 29,
    OP_IADD = 30, OP_IF = 31, OP_IEQ = 32, OP_IGE = 33, OP_ILT = 34, OP_IMAD = 35, OP_IMAX = 36, OP_IMIN = 37,
    OP_IMUL = 38, OP_INE = 39, OP_INEG = 40, OP_ISHL = 41, OP_ISHR = 42, OP_ITOF = 43, OP_LD = 45, OP_LD_MS = 46,
    OP_LOG = 47, OP_LOOP = 48, OP_LT = 49, OP_MAD = 50, OP_MIN = 51, OP_MAX = 52, OP_CUSTOMDATA = 53, OP_MOV = 54,
    OP_MOVC = 55, OP_MUL = 56, OP_NE = 57, OP_NOP = 58, OP_NOT = 59, OP_OR = 60, OP_RESINFO = 61, OP_RET = 62,
    OP_RETC = 63, OP_ROUND_NE = 64, OP_ROUND_NI = 65, OP_ROUND_PI = 66, OP_ROUND_Z = 67, OP_RSQ = 68, OP_SAMPLE = 69,
    OP_SAMPLE_C = 70, OP_SAMPLE_C_LZ = 71, OP_SAMPLE_L = 72, OP_SAMPLE_D = 73, OP_SAMPLE_B = 74, OP_SQRT = 75,
    OP_SINCOS = 77, OP_UDIV = 78, OP_ULT = 79, OP_UGE = 80, OP_UMAX = 83, OP_UMIN = 84, OP_USHR = 85, OP_UTOF = 86,
    OP_XOR = 87, OP_DCL_RESOURCE = 88, OP_DCL_CB = 89, OP_DCL_SAMPLER = 90, OP_DCL_INPUT = 95, OP_DCL_INPUT_SGV = 96,
    OP_DCL_INPUT_SIV = 97, OP_DCL_INPUT_PS = 98, OP_DCL_INPUT_PS_SGV = 99, OP_DCL_INPUT_PS_SIV = 100,
    OP_DCL_OUTPUT = 101, OP_DCL_OUTPUT_SGV = 102, OP_DCL_OUTPUT_SIV = 103, OP_DCL_TEMPS = 104,
    OP_DCL_INDEXABLE_TEMP = 105, OP_DCL_GLOBAL_FLAGS = 106, OP_DERIV_RTX_COARSE = 122, OP_DERIV_RTX_FINE = 123,
    OP_DERIV_RTY_COARSE = 124, OP_DERIV_RTY_FINE = 125, OP_RCP = 129, OP_UBFE = 138, OP_IBFE = 139, OP_DCL_RESOURCE_STRUCTURED = 162,
    OP_LD_STRUCTURED = 167,
};
// Declarations: their tokens are not ordinary operands.
#define IS_DCL(op) (((op) >= OP_DCL_RESOURCE && (op) <= OP_DCL_GLOBAL_FLAGS) || (op) == OP_DCL_RESOURCE_STRUCTURED)
// StructuredBuffer SRVs: device const uint * at Metal buffer SB_SLOT + k, k in t order (d3d11.m binds them); their
// NumElements at SB_COUNT_SLOT (uint per k), for D3D's out-of-range read of 0.
enum { SB_SLOT = 24, SB_MAX = 6, SB_COUNT_SLOT = 30 };
enum { RES_TEX2D = 3, RES_TEX2DMS = 4, RES_TEX2DARRAY = 8, RES_TEXCUBE = 6 };

typedef struct {
    int stage, ntemps;
    uint32_t tex_dim[128], cb_size[16], sampler_used[16], in_mask[32], in_interp[32], in_pos_reg, has_pos_in;
    uint32_t itemp_size[16], itemp_used[16], tex_cmp[128], sb_stride[128];  // sb_stride: structured t, 0 if none
    Sig isg[32], osg[32];
    int nisg, nosg;
    Str icb;
    int icb_n;
} Sh;

static const char *dst_lhs(Op *o) { return fmt("%s.%s", reg(o), mask_swz(o->mask)); }
static int dst_sel(Op *o, int *sel) {
    int n = 0;
    for (int i = 0; i < 4; i++) if (o->mask >> i & 1) sel[n++] = i;
    return n;
}
// dst = expr (of type ty, n components), with saturate for float results.
static void assign(Str *b, Op *d, int n, char ty, const char *e, int sat) {
    if (d->type == T_NULL) return;
    if (sat) e = fmt("saturate(%s)", e);
    if (ty != 'f') e = fmt("as_type<%s>(%s)", tyname('f', n), e);
    put(b, "%s = %s;\n", dst_lhs(d), e);
}
static const char *cond(Op *o, int nz) {
    static const int X[4] = {0};
    return fmt("(%s %s 0u)", src(o, 1, X, 'u'), nz ? "!=" : "==");
}

// Output assembly at `ret`: registers -> the output struct.
static void emit_ret(Str *b, Sh *s) {
    for (int i = 0; i < s->nosg; i++) {
        Sig *g = &s->osg[i];
        if (s->stage == 1) {
            // vpfix: d3d11.m's clip-space remap for a viewport that sticks out of the render target (Metal clamps it)
            if (g->sv == 1) put(b, "    out.pos = float4(o%u.xy * vpfix[0].xy + o%u.w * vpfix[0].zw, o%u.zw);\n", g->reg, g->reg, g->reg);
            else {  // the semantic's components start at .x of the varying (see the PS side in dxbc_to_msl)
                const char *m = mask_swz(g->mask);
                put(b, "    out.%s%u = %s(o%u.%s%s);\n", g->name, g->index, g->type == 3 ? "" : g->type == 1 ? "as_type<uint4>" : "as_type<int4>",
                    g->reg, m, &"www"[strlen(m) - 1]);
            }
        } else if (g->sv == 64 || !strcmp(g->name, "SV_TARGET")) {
            put(b, "    out.c%u = o%u;\n", g->index, g->reg);
        }
    }
    put(b, "    return out;\n");
}

static int translate(const uint32_t *code, uint32_t ntok, Sh *s, Str *body, char *err, int errlen) {
    const uint32_t *p = code + 2, *end = code + ntok;
    int depth = 1;
    while (p < end && !ERR) {
        uint32_t t = *p, op = t & 0x7ff, len = (t >> 24) & 0x7f;
        if (op == OP_CUSTOMDATA) {
            len = p[1];
            if (((t >> 11) & 0x1fffff) == 3) {  // immediate constant buffer
                for (uint32_t i = 2; i + 3 < len; i += 4)
                    put(&s->icb, "%s    uint4(0x%xu, 0x%xu, 0x%xu, 0x%xu)", s->icb_n++ ? ",\n" : "", p[i], p[i + 1], p[i + 2], p[i + 3]);
            }
            p += len;
            continue;
        }
        if (!len) { ERR = "zero-length instruction"; break; }
        const uint32_t *next = p + len, *q = p + 1;
        int sat = (t >> 13) & 1, nz = (t >> 18) & 1;
        for (; (q[-1] >> 31) && q < next; q++)  // extended opcode tokens; resource dim/return type are not needed
            if ((*q & 0x3f) == 1 && (*q >> 9 & 0xfff)) ERR = "texel offset (aoffimmi)";
        Op o[6];
        int no = 0;
        NPOOL = 0;
        if (!IS_DCL(op))
            while (q < next && no < 6) q = parse_op(q, &o[no++]);
        int sel[4], n = no ? dst_sel(&o[0], sel) : 0;
        static const int XYZW[4] = {0, 1, 2, 3};
        Str *b = body;
        const char *ind = fmt("%*s", 4 * depth, "");
        if (!IS_DCL(op)) put(b, "%s", ind);
#define S(i, ty) src(&o[i], n, sel, ty)
#define BIN(F, ty) assign(b, &o[0], n, ty, fmt(F, S(1, ty), S(2, ty)), sat)
#define UN(F, ty) assign(b, &o[0], n, ty, fmt(F, S(1, ty)), sat)
#define CMP(OPS, ty) assign(b, &o[0], n, 'u', fmt("select(%s(0u), %s(0xffffffffu), %s %s %s)", tyname('u', n), tyname('u', n), S(1, ty), OPS, S(2, ty)), 0)
        switch (op) {
        case OP_ADD: BIN("%s + %s", 'f'); break;
        case OP_MUL: BIN("%s * %s", 'f'); break;
        case OP_DIV: BIN("%s / %s", 'f'); break;
        case OP_MAD: assign(b, &o[0], n, 'f', fmt("%s * %s + %s", S(1, 'f'), S(2, 'f'), S(3, 'f')), sat); break;
        case OP_MIN: BIN("fmin(%s, %s)", 'f'); break;
        case OP_MAX: BIN("fmax(%s, %s)", 'f'); break;
        // Plain moves copy bits as uint: integer data in a float register is often a denormal or NaN pattern.
        case OP_MOV: if (sat || o[1].mod) UN("%s", 'f'); else UN("%s", 'u'); break;
        case OP_EXP: UN("exp2(%s)", 'f'); break;
        case OP_LOG: UN("log2(%s)", 'f'); break;
        case OP_RSQ: UN("rsqrt(%s)", 'f'); break;
        case OP_SQRT: UN("sqrt(%s)", 'f'); break;
        case OP_RCP: UN("(1.0f / %s)", 'f'); break;
        case OP_FRC: UN("fract(%s)", 'f'); break;
        case OP_ROUND_NI: UN("floor(%s)", 'f'); break;
        case OP_ROUND_PI: UN("ceil(%s)", 'f'); break;
        case OP_ROUND_Z: UN("trunc(%s)", 'f'); break;
        case OP_ROUND_NE: UN("rint(%s)", 'f'); break;
        case OP_DERIV_RTX: case OP_DERIV_RTX_COARSE: case OP_DERIV_RTX_FINE: UN("dfdx(%s)", 'f'); break;
        case OP_DERIV_RTY: case OP_DERIV_RTY_COARSE: case OP_DERIV_RTY_FINE: UN("dfdy(%s)", 'f'); break;
        case OP_DP2: case OP_DP3: case OP_DP4: {
            int k = op - OP_DP2 + 2;
            assign(b, &o[0], n, 'f', fmt("%s(dot(%s, %s))", tyname('f', n), src(&o[1], k, XYZW, 'f'), src(&o[2], k, XYZW, 'f')), sat);
            break;
        }
        case OP_SINCOS:
            if (o[0].type != T_NULL) assign(b, &o[0], n, 'f', fmt("sin(%s)", src(&o[2], n, sel, 'f')), sat);
            if (o[1].type != T_NULL) {
                int s1[4], n1 = dst_sel(&o[1], s1);
                if (o[0].type != T_NULL) put(b, "%s", ind);
                assign(b, &o[1], n1, 'f', fmt("cos(%s)", src(&o[2], n1, s1, 'f')), sat);
            }
            break;
        case OP_EQ: CMP("==", 'f'); break;
        case OP_NE: CMP("!=", 'f'); break;
        case OP_LT: CMP("<", 'f'); break;
        case OP_GE: CMP(">=", 'f'); break;
        case OP_IEQ: CMP("==", 'i'); break;
        case OP_INE: CMP("!=", 'i'); break;
        case OP_ILT: CMP("<", 'i'); break;
        case OP_IGE: CMP(">=", 'i'); break;
        case OP_ULT: CMP("<", 'u'); break;
        case OP_UGE: CMP(">=", 'u'); break;
        case OP_MOVC: {
            char ty = sat || o[2].mod || o[3].mod ? 'f' : 'u';
            assign(b, &o[0], n, ty, fmt("select(%s, %s, %s != 0u)", S(3, ty), S(2, ty), S(1, 'u')), sat);
            break;
        }
        case OP_AND: BIN("%s & %s", 'u'); break;
        case OP_OR: BIN("%s | %s", 'u'); break;
        case OP_XOR: BIN("%s ^ %s", 'u'); break;
        case OP_NOT: UN("~%s", 'u'); break;
        case OP_IADD: BIN("%s + %s", 'i'); break;
        case OP_INEG: UN("-%s", 'i'); break;
        case OP_IMAX: BIN("max(%s, %s)", 'i'); break;
        case OP_IMIN: BIN("min(%s, %s)", 'i'); break;
        case OP_UMAX: BIN("max(%s, %s)", 'u'); break;
        case OP_UMIN: BIN("min(%s, %s)", 'u'); break;
        case OP_ISHL: BIN("%s << (%s & 31u)", 'u'); break;
        case OP_USHR: BIN("%s >> (%s & 31u)", 'u'); break;
        case OP_ISHR: assign(b, &o[0], n, 'i', fmt("%s >> (%s & 31)", S(1, 'i'), S(2, 'i')), 0); break;
        case OP_UBFE: case OP_IBFE: {  // (dst, width, offset, src): bits [offset, offset + width) of src, zero/sign-extended
            // D3D: width and offset & 31; width 0 gives 0; past bit 31 it is src >> offset (MSL extract_bits is undefined there)
            char ty = op == OP_UBFE ? 'u' : 'i';
            const char *w = fmt("(%s & 31u)", S(1, 'u')), *f = fmt("(%s & 31u)", S(2, 'u')), *x = S(3, ty);
            const char *in = fmt("((%s << (32u - (%s + %s))) >> (32u - %s))", x, w, f, w), *over = fmt("(%s >> %s)", x, f);
            assign(b, &o[0], n, ty, fmt("select(select(%s, %s, %s + %s < 32u), %s(0), %s == 0u)", over, in, w, f, tyname(ty, n), w), 0);
            break;
        }
        case OP_IMAD: assign(b, &o[0], n, 'i', fmt("%s * %s + %s", S(1, 'i'), S(2, 'i'), S(3, 'i')), 0); break;
        case OP_ITOF: assign(b, &o[0], n, 'f', fmt("%s(%s)", tyname('f', n), S(1, 'i')), sat); break;
        case OP_UTOF: assign(b, &o[0], n, 'f', fmt("%s(%s)", tyname('f', n), S(1, 'u')), sat); break;
        case OP_FTOI: assign(b, &o[0], n, 'i', fmt("%s(%s)", tyname('i', n), S(1, 'f')), 0); break;
        case OP_FTOU: assign(b, &o[0], n, 'u', fmt("%s(%s)", tyname('u', n), S(1, 'f')), 0); break;
        case OP_IMUL: case OP_UDIV: {  // two destinations: (hi, lo) / (quotient, remainder)
            const char *F[2] = {op == OP_IMUL ? "mulhi(%s, %s)" : "%s / %s", op == OP_IMUL ? "%s * %s" : "%s %% %s"};
            char ty = op == OP_IMUL ? 'i' : 'u';
            for (int k = 0; k < 2; k++) {
                if (o[k].type == T_NULL) continue;
                if (k && o[0].type != T_NULL) put(b, "%s", ind);
                int s1[4], n1 = dst_sel(&o[k], s1);
                assign(b, &o[k], n1, ty, fmt(F[k], src(&o[2], n1, s1, ty), src(&o[3], n1, s1, ty)), 0);
            }
            break;
        }
        case OP_IF: put(b, "if %s {\n", cond(&o[0], nz)); depth++; break;
        case OP_ELSE: b->n -= 4; put(b, "} else {\n"); break;
        case OP_ENDIF: case OP_ENDLOOP: b->n -= 4; put(b, "}\n"); depth--; break;
        case OP_LOOP: put(b, "while (true) {\n"); depth++; break;
        case OP_BREAK: put(b, "break;\n"); break;
        case OP_BREAKC: put(b, "if %s break;\n", cond(&o[0], nz)); break;
        case OP_CONTINUE: put(b, "continue;\n"); break;
        case OP_CONTINUEC: put(b, "if %s continue;\n", cond(&o[0], nz)); break;
        case OP_DISCARD: put(b, "if %s discard_fragment();\n", cond(&o[0], nz)); break;
        case OP_RET: put(b, "{\n"); emit_ret(b, s); put(b, "%s}\n", ind); break;
        case OP_RETC: put(b, "if %s {\n", cond(&o[0], nz)); emit_ret(b, s); put(b, "%s}\n", ind); break;
        case OP_NOP: put(b, "\n"); break;
        case OP_SAMPLE: case OP_SAMPLE_C_LZ: case OP_SAMPLE_D: case OP_SAMPLE_L: case OP_SAMPLE_B: case OP_SAMPLE_C: {
            // (dst, coord, t, s, ...): sample_c/_c_lz ref; sample_d ddx, ddy; sample_l lod; sample_b bias
            uint32_t ti = o[2].idx[0].imm, si = o[3].idx[0].imm, dim = s->tex_dim[ti];
            int arr = dim == RES_TEX2DARRAY, cube = dim == RES_TEXCUBE, k = cube ? 3 : 2;
            if (dim != RES_TEX2D && !arr && !cube) { ERR = "sample of this texture type"; break; }
            const char *xy = src(&o[1], k, XYZW, 'f'), *sl = "";
            if (arr) {  // D3D rounds and clamps the slice; Metal leaves an out-of-range slice undefined
                static const int Z[1] = {2};
                sl = fmt(", uint(clamp(rint(%s), 0.0f, float(t%u.get_array_size() - 1)))", src(&o[1], 1, Z, 'f'), ti);
            }
            static const int X[1] = {0};
            const char *e, *grad = cube ? "gradientcube" : "gradient2d";
            if (op == OP_SAMPLE_C || op == OP_SAMPLE_C_LZ) s->tex_cmp[ti] = 1;
            switch (op) {
            case OP_SAMPLE: e = fmt("t%u.sample(s%u, %s%s)", ti, si, xy, sl); break;
            case OP_SAMPLE_B: e = fmt("t%u.sample(s%u, %s%s, bias(%s))", ti, si, xy, sl, src(&o[4], 1, X, 'f')); break;
            case OP_SAMPLE_L: e = fmt("t%u.sample(s%u, %s%s, level(%s))", ti, si, xy, sl, src(&o[4], 1, X, 'f')); break;
            case OP_SAMPLE_D: e = fmt("t%u.sample(s%u, %s%s, %s(%s, %s))", ti, si, xy, sl, grad, src(&o[4], k, XYZW, 'f'), src(&o[5], k, XYZW, 'f')); break;
            case OP_SAMPLE_C: e = fmt("t%u.sample_compare(s%u, %s%s, %s)", ti, si, xy, sl, src(&o[4], 1, X, 'f')); break;
            default: e = fmt("t%u.sample_compare(s%u, %s%s, %s, level(0))", ti, si, xy, sl, src(&o[4], 1, X, 'f'));
            }
            put(b, "{ float4 t = f4(%s); %s = t.%s; }\n", e, dst_lhs(&o[0]), swz_str((uint8_t[4]){o[2].swz[sel[0]], o[2].swz[sel[n > 1]],
                o[2].swz[sel[n > 2 ? 2 : 0]], o[2].swz[sel[n > 3 ? 3 : 0]]}, n));
            break;
        }
        case OP_LD_MS: {  // (dst, int address, t, sample index)
            uint32_t ti = o[2].idx[0].imm;
            if (s->tex_dim[ti] != RES_TEX2DMS) { ERR = "ld_ms of this texture type"; break; }
            static const int X[1] = {0};
            uint8_t c[4];
            for (int i = 0; i < n; i++) c[i] = o[2].swz[sel[i]];
            put(b, "{ float4 t = f4(t%u.read(uint2(%s), uint(%s))); %s = t.%s; }\n", ti, src(&o[1], 2, XYZW, 'i'), src(&o[3], 1, X, 'i'),
                dst_lhs(&o[0]), swz_str(c, n));
            break;
        }
        case OP_RESINFO: {  // (dst, mip, t): (width, height, depth/array size, mip count); return type in bits 11-12
            uint32_t ti = o[2].idx[0].imm, dim = s->tex_dim[ti], rt = (t >> 11) & 3;
            static const int X[1] = {0};
            const char *m = src(&o[1], 1, X, 'u');
            const char *e = dim == RES_TEX2DMS ? fmt("uint4(t%u.get_width(), t%u.get_height(), 0u, 1u)", ti, ti)
                : fmt("uint4(t%u.get_width(%s), t%u.get_height(%s), %s, t%u.get_num_mip_levels())", ti, m, ti, m,
                      dim == RES_TEX2DARRAY ? fmt("t%u.get_array_size()", ti) : "0u", ti);
            const char *f = rt == 2 ? "as_type<float4>(u)" : rt == 1 ? "float4(1.0f / float3(u.xyz), float(u.w))" : "float4(u)";
            uint8_t c[4];
            for (int i = 0; i < n; i++) c[i] = o[2].swz[sel[i]];
            put(b, "{ uint4 u = %s; float4 t = %s; %s = t.%s; }\n", e, f, dst_lhs(&o[0]), swz_str(c, n));
            break;
        }
        case OP_LD_STRUCTURED: {  // (dst, element index, byte offset in the element, t): the 32-bit words the mask picks
            uint32_t ti = o[3].idx[0].imm & 127;
            if (o[3].type != T_RESOURCE || !s->sb_stride[ti]) { ERR = "ld_structured of a non-structured resource"; break; }
            static const int X[1] = {0};
            int k = 0;  // declarations all come before code: k is final here
            for (uint32_t j = 0; j < ti; j++) k += s->sb_stride[j] != 0;
            Str w = {0};
            for (int i = 0; i < n; i++) put(&w, "%ssb%u[a + %uu]", i ? ", " : "", ti, o[3].swz[sel[i]]);
            // an element index past NumElements reads 0 (D3D); an offset past the stride is undefined in D3D too
            put(b, "{ uint e = %s; uint a = (e * %uu + %s) / 4u; %s = e < sbn[%d] ? as_type<%s>(%s(%s)) : %s(0); }\n",
                src(&o[1], 1, X, 'u'), s->sb_stride[ti], src(&o[2], 1, X, 'u'), dst_lhs(&o[0]), k, tyname('f', n),
                tyname('u', n), w.s, tyname('f', n));
            free(w.s);
            break;
        }
        // declarations
        case OP_DCL_RESOURCE_STRUCTURED: {  // (t, stride in bytes)
            Op r;
            const uint32_t *after = parse_op(q, &r);
            if (r.type != T_RESOURCE || !*after || *after % 4) { ERR = "structured buffer declaration"; break; }
            s->sb_stride[r.idx[0].imm & 127] = *after;
            break;
        }
        case OP_DCL_RESOURCE: {
            Op r;
            if (*parse_op(q, &r) != 0x5555) { ERR = "non-float texture"; break; }  // return type float on all 4 components
            s->tex_dim[r.idx[0].imm & 127] = (t >> 11) & 0x1f;
            break;
        }
        case OP_DCL_CB: { Op r; parse_op(q, &r); s->cb_size[r.idx[0].imm & 15] = r.idx[1].imm; break; }
        case OP_DCL_SAMPLER: { Op r; parse_op(q, &r); s->sampler_used[r.idx[0].imm & 15] = 1; break; }
        case OP_DCL_INPUT: case OP_DCL_INPUT_PS: case OP_DCL_INPUT_PS_SIV: case OP_DCL_INPUT_SIV: case OP_DCL_INPUT_SGV:
        case OP_DCL_INPUT_PS_SGV: {
            Op r;
            const uint32_t *after = parse_op(q, &r);
            uint32_t ri = r.idx[0].imm & 31;
            if (r.type != T_INPUT) { ERR = "input declaration of a special register"; break; }
            s->in_mask[ri] |= r.mask;
            if (op == OP_DCL_INPUT_PS || op == OP_DCL_INPUT_PS_SIV) s->in_interp[ri] = (t >> 11) & 0xf;
            if ((op == OP_DCL_INPUT_PS_SIV || op == OP_DCL_INPUT_SIV) && *after == 1) s->has_pos_in = 1, s->in_pos_reg = ri;
            else if (op == OP_DCL_INPUT_SGV && s->stage == 1 && (*after == 6 || *after == 8)) {}  // SV_VertexID / InstanceID
            else if (op == OP_DCL_INPUT_SIV || op == OP_DCL_INPUT_SGV || op == OP_DCL_INPUT_PS_SGV ||
                     (op == OP_DCL_INPUT_PS_SIV && *after != 1)) ERR = fmt("system-value input %u (op %u)", *after, op);
            break;
        }
        case OP_DCL_OUTPUT: case OP_DCL_OUTPUT_SIV: case OP_DCL_OUTPUT_SGV: case OP_DCL_GLOBAL_FLAGS: break;
        case OP_DCL_TEMPS: s->ntemps = q[0]; break;
        case OP_DCL_INDEXABLE_TEMP: if (q[0] < 16) s->itemp_size[q[0]] = q[1], s->itemp_used[q[0]] = 1; break;
        default: ERR = fmt("opcode %u", op);
        }
        p = next;
    }
    if (ERR) { snprintf(err, errlen, "%s", ERR); return 0; }
    return 1;
}

static const char *const INTERP[] = {"", "[[flat]]", "[[center_perspective]]", "[[centroid_perspective]]",
    "[[center_no_perspective]]", "[[centroid_no_perspective]]", "[[sample_perspective]]", "[[sample_no_perspective]]"};

// An indexable temp x<i> that the shader only fills with literal values (top level, before any read; e.g. a blur's
// weights) becomes a program-scope `constant` array: Metal would put a dynamically indexed local array in thread memory.
// Appends its declaration to decl and removes the init lines from body; 0 (nothing changed) if any other write exists.
static int const_itemp(Str *body, int i, uint32_t size, Str *decl) {
    if (size == 0 || size > 64) return 0;
    char tok[16];
    int tl = snprintf(tok, sizeof tok, "x%d[", i);
    uint32_t v[64][4] = {{0}};
    int inits = 0, read = 0;
    for (char *l = body->s; l && *l;) {
        char *e = strchr(l, '\n'), *end = e ? e : l + strlen(l);
        int uses = 0;
        for (char *p = l; (p = strstr(p, tok)) && p < end; p += tl) uses += p == body->s || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
        if (uses) {
            unsigned idx, bits;
            char comp, tail;
            int n = 0;
            char want[64];
            snprintf(want, sizeof want, "    x%d[%%u].%%c = as_type<float>(0x%%xu)%%c%%n", i);
            if (sscanf(l, want, &idx, &comp, &bits, &tail, &n) == 4 && tail == ';' && l + n + 0 <= end && uses == 1 &&
                l[n] == '\n' && idx < size && strchr("xyzw", comp) && !read) {
                float f;
                memcpy(&f, &bits, 4);
                if (!isfinite(f)) return 0;
                v[idx][strchr("xyzw", comp) - "xyzw"] = bits, inits++;
            } else {
                const char *t = l;
                while (*t == ' ') t++;
                if (!strncmp(t, tok, (size_t)tl)) return 0;  // another write (or an init after a read)
                read = 1;
            }
        }
        l = e ? e + 1 : NULL;
    }
    if (!inits) return 0;
    put(decl, "constant float4 x%d[%u] = {", i, size);
    for (uint32_t k = 0; k < size; k++) {
        put(decl, "%sfloat4(", k ? ", " : "");
        for (int c = 0; c < 4; c++) { float f; memcpy(&f, &v[k][c], 4); put(decl, "%s%af", c ? ", " : "", (double)f); }
        put(decl, ")");
    }
    put(decl, "};\n");
    char *w = body->s;  // drop the init lines
    for (char *l = body->s; *l;) {
        char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l + 1) : strlen(l);
        unsigned idx, bits;
        char comp, want[64];
        snprintf(want, sizeof want, "    x%d[%%u].%%c = as_type<float>(0x%%xu);", i);
        if (sscanf(l, want, &idx, &comp, &bits) != 3) memmove(w, l, n), w += n;
        l += n;
    }
    *w = 0, body->n = (size_t)(w - body->s);
    return 1;
}
char *dxbc_to_msl(const uint8_t *d, uint32_t len, DxbcInfo *info, char *err, int errlen) {
    ARENA_N = 0, ERR = NULL;
    if (len < 32 || memcmp(d, "DXBC", 4)) { snprintf(err, errlen, "not DXBC"); return NULL; }
    uint32_t nch;
    memcpy(&nch, d + 28, 4);
    const uint32_t *code = NULL;
    uint32_t ntok = 0;
    static Sh s;
    memset(&s, 0, sizeof s);
    for (uint32_t i = 0; i < nch; i++) {
        uint32_t off, sz;
        memcpy(&off, d + 32 + 4 * i, 4);
        if (off + 8 > len) continue;
        memcpy(&sz, d + off + 4, 4);
        const uint8_t *c = d + off + 8;
        if (!memcmp(d + off, "SHEX", 4) || !memcmp(d + off, "SHDR", 4)) code = (const uint32_t *)c, ntok = sz / 4;
        else if (!memcmp(d + off, "ISGN", 4)) s.nisg = parse_sig(c, s.isg, 32);
        else if (!memcmp(d + off, "OSGN", 4)) s.nosg = parse_sig(c, s.osg, 32);
    }
    if (!code) { snprintf(err, errlen, "no shader code"); return NULL; }
    s.stage = code[0] >> 16;
    if (s.stage > 1) { snprintf(err, errlen, "shader type %u", s.stage); return NULL; }
    if (code[1] < ntok) ntok = code[1];
    Str body = {0};
    put(&body, "");
    if (!translate(code, ntok, &s, &body, err, errlen)) { free(body.s); free(s.icb.s); return NULL; }

    Str o = {0};
    put(&o, "#include <metal_stdlib>\nusing namespace metal;\n\n");
    // A depth texture (one used with sample_c*) returns a scalar; D3D reads it as (d, 0, 0, 1).
    put(&o, "static inline float4 f4(float4 v) { return v; }\nstatic inline float4 f4(float v) { return float4(v, 0, 0, 1); }\n\n");
    if (s.icb_n) put(&o, "constant uint4 icb[%d] = {\n%s\n};\n\n", s.icb_n, s.icb.s);
    int xconst[16] = {0};
    for (int i = 0; i < 16; i++) if (s.itemp_used[i]) xconst[i] = const_itemp(&body, i, s.itemp_size[i], &o);
    // stage input / output structs
    if (s.stage == 1) {
        info->nin = 0;
        put(&o, "struct In {\n");
        for (int i = 0; i < s.nisg; i++) {
            Sig *g = &s.isg[i];
            if (!s.in_mask[g->reg & 31] || g->sv == 6 || g->sv == 8) continue;  // system values: main0 parameters
            if (g->sv) { snprintf(err, errlen, "vertex input system value %s", g->name); return NULL; }
            put(&o, "    %s a%u [[attribute(%u)]];\n", tyname(g->type == 1 ? 'u' : g->type == 2 ? 'i' : 'f', 4), g->reg, g->reg);
            if (info->nin < 32) {
                DxbcSig *x = &info->in[info->nin++];
                x->reg = g->reg, x->mask = g->mask, x->type = g->type, x->index = g->index;
                snprintf(x->name, sizeof x->name, "%s", g->name);
            }
        }
        put(&o, "};\nstruct Out {\n");
        for (int i = 0; i < s.nosg; i++) {
            Sig *g = &s.osg[i];
            if (g->sv == 1) put(&o, "    float4 pos [[position]];\n");
            else if (g->sv) { snprintf(err, errlen, "vertex output system value %u", g->sv); return NULL; }
            else put(&o, "    %s %s%u [[user(%s%u)]];\n", tyname(g->type == 1 ? 'u' : g->type == 2 ? 'i' : 'f', 4), g->name, g->index, g->name, g->index);
        }
        put(&o, "};\n");
    } else {
        put(&o, "struct In {\n");
        for (int i = 0; i < s.nisg; i++) {
            Sig *g = &s.isg[i];
            uint32_t r = g->reg & 31;
            if (!(s.in_mask[r] & g->mask)) continue;
            if (s.has_pos_in && r == s.in_pos_reg) { put(&o, "    float4 pos [[position]];\n"); continue; }
            uint32_t ip = s.in_interp[r] < 8 ? s.in_interp[r] : 0;
            if (g->type != 3) ip = 1;  // integers are never interpolated
            // Always 4 wide: Metal links a fragment input only to a vertex output of the same type, while D3D lets the PS
            // declare fewer components of a semantic than the VS writes.
            put(&o, "    %s %s%u [[user(%s%u)]] %s;\n", tyname(g->type == 1 ? 'u' : g->type == 2 ? 'i' : 'f', 4), g->name, g->index,
                g->name, g->index, INTERP[ip]);
        }
        put(&o, "};\nstruct Out {\n");
        for (int i = 0; i < s.nosg; i++) {
            Sig *g = &s.osg[i];
            if (g->sv == 64 || !strcmp(g->name, "SV_TARGET")) put(&o, "    float4 c%u [[color(%u)]];\n", g->index, g->index);
            else { snprintf(err, errlen, "pixel output %s", g->name); return NULL; }
        }
        put(&o, "};\n");
    }
    info->stage = s.stage;
    for (int i = 0; i < 14; i++) info->cb_size[i] = s.cb_size[i];

    // entry point: resources, then the register file
    put(&o, "\n%s Out main0(In in [[stage_in]]", s.stage == 1 ? "vertex" : "fragment");
    for (int i = 0; i < 16; i++) if (s.cb_size[i]) put(&o, ",\n    constant float4 *cb%d [[buffer(%d)]]", i, i);
    if (s.stage == 1) put(&o, ",\n    constant float4 *vpfix [[buffer(14)]]");
    for (int i = 0; s.stage == 1 && i < s.nisg; i++) {
        // D3D's SV_InstanceID leaves out StartInstanceLocation, Metal's instance_id doesn't.
        // SV_VertexID leaves out BaseVertexLocation / StartVertexLocation too: vpfix[1].x holds it (d3d11.m draw).
        if (s.isg[i].sv == 6 && s.in_mask[s.isg[i].reg & 31]) put(&o, ",\n    uint vid [[vertex_id]]");
        if (s.isg[i].sv == 8 && s.in_mask[s.isg[i].reg & 31]) put(&o, ",\n    uint iid [[instance_id]], uint biid [[base_instance]]");
    }
    for (int i = 0; i < 128; i++) {
        const char *ty = s.tex_dim[i] == RES_TEX2D ? "texture2d<float>" : s.tex_dim[i] == RES_TEX2DARRAY ? "texture2d_array<float>"
                       : s.tex_dim[i] == RES_TEXCUBE ? "texturecube<float>" : s.tex_dim[i] == RES_TEX2DMS ? "texture2d_ms<float>" : NULL;
        if (ty && s.tex_cmp[i]) ty = fmt("depth%s", strchr(ty, 'e') + 6);  // texture2d_array<float> -> depth2d_array<float>
        if (s.tex_dim[i] && !ty) { snprintf(err, errlen, "texture dimension %u", s.tex_dim[i]); return NULL; }
        if (ty) put(&o, ",\n    %s t%d [[texture(%d)]]", ty, i, i);
    }
    for (int i = 0, k = 0; i < 128; i++) {
        if (!s.sb_stride[i]) continue;
        if (k == SB_MAX) { snprintf(err, errlen, "more than %d structured buffers", SB_MAX); return NULL; }
        put(&o, ",\n    device const uint *sb%d [[buffer(%d)]]", i, SB_SLOT + k++);
        if (k == 1) put(&o, ",\n    constant uint *sbn [[buffer(%d)]]", SB_COUNT_SLOT);
    }
    for (int i = 0; i < 16; i++) if (s.sampler_used[i]) put(&o, ",\n    sampler s%d [[sampler(%d)]]", i, i);
    put(&o, ") {\n    Out out;\n");
    for (int i = 0; i < s.ntemps; i++) put(&o, "    float4 r%d = 0;\n", i);
    for (int i = 0; i < 16; i++) if (s.itemp_used[i] && !xconst[i]) put(&o, "    float4 x%d[%u];\n", i, s.itemp_size[i]);
    for (int i = 0; i < 32; i++) {  // input registers
        if (!s.in_mask[i]) continue;
        put(&o, "    float4 v%d = 0;\n", i);
        if (s.stage == 1) {
            for (int k = 0; k < s.nisg; k++) {
                if (s.isg[k].reg != (uint32_t)i) continue;
                if (s.isg[k].sv == 6) put(&o, "    v%d.x = as_type<float>(vid - as_type<uint>(vpfix[1].x));\n", i);
                else if (s.isg[k].sv == 8) put(&o, "    v%d.x = as_type<float>(iid - biid);\n", i);
                else put(&o, "    v%d = %s(in.a%d);\n", i, s.isg[k].type == 3 ? "" : "as_type<float4>", i);
            }
        } else if (s.has_pos_in && (uint32_t)i == s.in_pos_reg) {
            put(&o, "    v%d = float4(in.pos.xyz, 1.0f / in.pos.w);\n", i);  // D3D's SV_Position.w is clip w, Metal's 1/w
        } else {
            for (int k = 0; k < s.nisg; k++) {
                Sig *g = &s.isg[k];
                if (g->reg != (uint32_t)i || !(s.in_mask[i] & g->mask)) continue;
                const char *e = fmt("in.%s%u.%s", g->name, g->index, fmt("%.*s", bits(g->mask), "xyzw"));
                if (g->type != 3) e = fmt("as_type<%s>(%s)", tyname('f', bits(g->mask)), e);
                put(&o, "    v%d.%s = %s;\n", i, mask_swz(g->mask), e);
            }
        }
    }
    int maxo = -1;
    for (int i = 0; i < s.nosg; i++) if ((int)s.osg[i].reg > maxo) maxo = s.osg[i].reg;
    for (int i = 0; i <= maxo; i++) put(&o, "    float4 o%d = 0;\n", i);
    put(&o, "%s}\n", body.s);
    free(body.s);
    free(s.icb.s);
    return o.s;
}
