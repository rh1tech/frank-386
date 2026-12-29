/*
 * The traces of 16-bit protected mode (fast16_jit.c, while `prot`): their
 * segments. A trace stores into DS and SS without a look, so there may be no
 * code of a trace as far as the segment's limit allows an access (the CPU
 * emulated here has no limits; what a real one would not run may differ).
 *
 * Whoever changes a descriptor tells nobody. A segment register that a trace
 * loads, and a far transfer, therefore compare the descriptor with what it was
 * when it was looked at (fast16_m33.S, f16p_...). A segment that is loaded
 * stays what it is, as on the CPU.
 */
/* In the arena: by bits 3 to 7 of a code selector; by bits 3 to 8 of one of
 * data. NO_SELECTOR: a free one. */
#define NO_SELECTOR ~0u
typedef struct { uint32_t selector, base, key, where, lo, hi; } code_line_t;
typedef struct { uint32_t selector, where, lo, hi, host, base; } data_line_t;       /* host: 0 where a trace cannot store as it likes */
extern code_line_t f16p_codes[JIT16P_CODES];
extern data_line_t f16p_datas[JIT16P_DATAS];

#define P (cpu_state.t16.prot)
#define HOST(linear) (0x11000000u + (linear))
static uint32_t extended;               /* memory */
static uint32_t tables_now[4], context_now;     /* GDTR and LDTR; J->context */

/* A descriptor there can be read as it is. A program that takes the memory for
 * its tables of DOS has them in upper memory first, with DOS=UMB. */
static bool table_at(uint32_t at)
{
    if (at & 3u) return false;
    if (at < LIMIT16 || at - 0x100000u < extended - 8u) return true;
#if EMULATE_LTEMS
    if (EMS_WINDOW(at) || EMS_WINDOW(at + 7u)) return false;
#endif
    return extended && at - 0xC0000u <= 0x40000u - 8u;
}
static const uint32_t *descriptor_at(uint32_t selector)         /* NULL: none, or not one for here */
{
    const table_register_t *const t = selector & 4u ? &xrip_protection.ldt : &xrip_protection.gdt;
    if (!(selector & ~3u) || (selector | 7u) > t->limit) return NULL;
    const uint32_t at = t->base + (selector & 0xFFF8u);
    if (!table_at(at)) return NULL;
    return (const uint32_t *)(const void *)(fast_memory + at);
}
static uint32_t base_of(const uint32_t *d) { return d[0] >> 16 | (d[1] & 0xFFu) << 16 | (d[1] & 0xFF000000u); }
static uint32_t last_of(const uint32_t *d)      /* the last offset, below 64 KB */
{
    const uint32_t limit = (d[0] & 0xFFFFu) | (d[1] & 0xF0000u);
    return (d[1] & 0xC00u) == 0x400u /* expand down */ || d[1] & 1u << 23 || limit > 0xFFFFu ? 0xFFFFu : limit;
}
static uint32_t last_in(uint32_t selector, uint32_t base)       /* the same for a loaded segment */
{
    const uint32_t *const d = descriptor_at(selector);
    return d && base_of(d) == base ? last_of(d) : 0xFFFFu;
}
/* Are 64 KB from there on plain memory (and a word at the end)? */
static bool whole_there(uint32_t base) { return base <= LOWSEG || (base - 0x100000u < extended && extended - (base - 0x100000u) >= 0x10010u); }

/* The marks are those of 1 MB, more than once. */
static bool marked(uint32_t lo, uint32_t hi)
{
    const uint32_t last = (hi - 1u) >> XLAT_CODE_BLOCK_SHIFT;
    for (uint32_t b = lo >> XLAT_CODE_BLOCK_SHIFT; b <= last;) {
        const uint32_t k = b & 0x3FFFu;
        if (!(k & 31u) && last - b >= 31u) {
            uint32_t bits;
            memcpy(&bits, xlat_code_map + (k >> 3), 4);
            if (bits) return true;
            b += 32u;
        } else {
            if (xlat_code_map[k >> 3] >> (k & 7u) & 1u) return true;
            ++b;
        }
    }
    return false;
}
static bool has_code(uint32_t lo, uint32_t hi)
{
    if (!marked(lo, hi)) return false;
    for (unsigned k = 0; k < n_traces; ++k) {
        const trace_t *const t = TRACE_AT(k);
        for (unsigned r = 0; t->live && r < t->n_ranges; ++r)
            if (RANGE(t, r).lo < hi && RANGE(t, r).hi > lo) return true;
    }
    for (unsigned i = 0; rec.on && i <= rec.n && i < JIT16_MAX; ++i)
        if (CS_OF(i) + rec.in[i].ip < hi && CS_OF(i) + rec.in[i].ip + rec.in[i].len > lo) return true;
    return false;
}
static bool plain(uint32_t base, uint32_t last) { return whole_there(base) && !has_code(base, base + last + 1u); }

/* A selector for DS or ES; NULL: that is an exception, or more to do */
const data_line_t *__attribute__((used)) f16p_data(uint32_t selector)
{
    static const uint32_t null[2];
    data_line_t *const line = &f16p_datas[selector >> 3 & (JIT16P_DATAS - 1u)];
    if (!(selector & ~3u)) {
        *line = (data_line_t){ selector, (uint32_t)(uintptr_t)null, 0, 0, plain(0, 0xFFFFu) ? HOST(0) : 0, 0 };
        return line;
    }
    const uint32_t *const d = descriptor_at(selector);
    if (!d || (d[1] & 0x9100u) != 0x9100u || (d[1] & 0xA00u) == 0x800u) return NULL;
    const uint32_t dpl = d[1] >> 13 & 3u;
    if ((d[1] & 0xC00u) != 0xC00u && (dpl < P.level || dpl < (selector & 3u))) return NULL;
    const uint32_t base = base_of(d);
    *line = (data_line_t){ selector, (uint32_t)(uintptr_t)d, d[0], d[1], plain(base, last_of(d)) ? HOST(base) : 0, base };
    return line;
}

/* The same for a segment that is loaded: where it is on the host, or 0 */
static uint32_t host_of(uint32_t selector, uint32_t base)
{
    const data_line_t *line = &f16p_datas[selector >> 3 & (JIT16P_DATAS - 1u)];
    if (line->selector == selector && line->base == base) return line->host;
    line = f16p_data(selector);
    if (line && line->base == base) return line->host;
    const uint32_t *const d = descriptor_at(selector);
    return plain(base, d && base_of(d) == base ? last_of(d) : 0xFFFFu) ? HOST(base) : 0;
}

/* SS, DS and ES as they are now: can traces run? S_ESH is right then. */
bool __attribute__((used)) f16p_known(void)
{
    const uint32_t *const base = cpu_state.segment_base;
    const uint16_t *const selector = cpu_state.selector;
    cpu_state.t16.known[0] = base[regss];
    cpu_state.t16.known[1] = base[regds];
    P.stack_data = selector[regss] | (uint32_t)selector[regds] << 16;
    P.plain = host_of(selector[regss], base[regss]) && host_of(selector[regds], base[regds]);
    P.es = selector[reges];
    P.es_base = base[reges];
    cpu_state.t16.es_host = host_of(selector[reges], base[reges]);
    cpu_state.t16.ss_clean = 1;
    return P.plain;
}
static bool known_plain(void)
{
    const uint32_t *const base = cpu_state.segment_base;
    const uint16_t *const selector = cpu_state.selector;
    if (cpu_state.t16.known[0] == base[regss] && cpu_state.t16.known[1] == base[regds] && P.es == selector[reges] && P.es_base == base[reges] &&
        P.stack_data == (selector[regss] | (uint32_t)selector[regds] << 16)) return P.plain;
    return f16p_known();
}
static void look_again(void)            /* what was no plain memory may be some now */
{
    for (unsigned k = 0; k < JIT16P_DATAS; ++k) if (!f16p_datas[k].host) f16p_datas[k].selector = NO_SELECTOR;
    for (unsigned k = 0; k < JIT16P_CODES; ++k) if (!f16p_codes[k].key) f16p_codes[k].selector = NO_SELECTOR;
    if (!P.plain || !cpu_state.t16.es_host) cpu_state.t16.known[0] = ~0u;
}
static void other_segments(void)
{
    for (unsigned k = 0; k < JIT16P_CODES; ++k) f16p_codes[k].selector = NO_SELECTOR;
    for (unsigned k = 0; k < JIT16P_DATAS; ++k) f16p_datas[k].selector = NO_SELECTOR;
    cpu_state.t16.known[0] = ~0u;
}
static void forget_segments(void)       /* no trace is left */
{
    other_segments();
    memset(J->code, 0, sizeof(J->code));
    J->n_code = J->n_contexts = 0;
    tables_now[0] = ~0u;
    jit32_code_size = 0;
    P.code = J->code;
    P.level = 0;
}
static void other_context(void)
{
    for (;;) {
        memcpy(tables_now, &xrip_protection, sizeof(tables_now));
        for (context_now = 0; context_now < J->n_contexts; ++context_now)
            if (!memcmp(J->context[context_now], tables_now, sizeof(tables_now))) break;
        if (context_now < sizeof(J->context) / sizeof(J->context[0])) break;
        jit16_reset();
    }
    if (context_now == J->n_contexts) memcpy(J->context[J->n_contexts++], tables_now, sizeof(tables_now));
    other_segments();
}

/* The number of a code segment << 16, or 0: there are no traces of it. It
 * must be one that a far transfer at its level would load, and as it is now. */
static uint32_t code_id(uint32_t selector, uint32_t base)
{
    const uint32_t *const d = descriptor_at(selector);
    if (!d || base_of(d) != base || (d[1] & 0x409D00u) != 0x9900u || (d[1] >> 13 & 3u) != (selector & 3u) ||
        !(base < LIMIT8 || (base - 0x100000u < extended && extended - (base - 0x100000u) > 0x10010u))) return 0;
    enum { CODES = sizeof(J->code) / sizeof(J->code[0]) };
    const uint32_t name = selector | context_now << 16;
    unsigned k = ((selector >> 3) + (base >> 5)) % (CODES - 1u) + 1u;
    for (; J->code[k].selector; k = k % (CODES - 1u) + 1u)
        if (J->code[k].selector == name && base_of(&J->code[k].lo) == base) break;
    if (!J->code[k].selector) {
        if (J->n_code >= CODES - 16u) { jit16_stale = true; return 0; }         /* from the start */
        J->n_code++;
    }
    J->code[k] = (struct code){ d[0], d[1], (uint32_t)(uintptr_t)d, name };
    return k << 16;
}
static uint32_t code_line(uint32_t selector, uint32_t base)
{
    static const uint32_t none[2] = { 1, 1 };
    code_line_t *const line = &f16p_codes[selector >> 3 & (JIT16P_CODES - 1u)];
    if (line->selector != selector || line->base != base || line->key == 0 || base_of(&line->lo) != base) {
        const uint32_t key = code_id(selector, base);
        const struct code *const c = &J->code[key >> 16];
        *line = (code_line_t){ selector, base, key, key ? c->where : (uint32_t)(uintptr_t)none, key ? c->lo : 0, key ? c->hi : 0 };
    }
    return line->key;
}
uint32_t __attribute__((used)) f16p_here(void)          /* that of CS */
{
    const uint32_t selector = cpu_state.selector[regcs];
    if ((selector & 3u) != P.level) {
        other_segments();
        P.level = selector & 3u;
    }
    return code_line(selector, cpu_state.segment_base[regcs]);
}
uint32_t __attribute__((used)) f16p_code(uint32_t selector)     /* and for a far transfer there; 0: the interpreter does it */
{
    const uint32_t *const d = descriptor_at(selector);
    if (!d || (selector & 3u) != P.level) return 0;
    f16p_codes[selector >> 3 & (JIT16P_CODES - 1u)].selector = NO_SELECTOR;
    return code_line(selector, base_of(d));
}
/* lo to hi is to be translated: no segment with it is plain any more. The
 * writes of others look at what is around it. */
static void mark_protected(uint32_t lo, uint32_t hi)
{
    const uint32_t from = lo > 3u ? lo - 3u : 0u;       /* (of up to 4 bytes) */
    for (uint32_t b = from >> XLAT_CODE_BLOCK_SHIFT; b <= (hi - 1u) >> XLAT_CODE_BLOCK_SHIFT; ++b)
        xlat_code_map[(b & 0x3FFFu) >> 3] |= (uint8_t)(1u << (b & 7u));
    if (lo >= 0x100000u) {
        const uint32_t block = (1u << XLAT_CODE_BLOCK_SHIFT) - 1u;
        uint32_t first = from & ~block, end = (hi + block) & ~block;
        if (jit32_code_size) {
            if (jit32_code < first) first = jit32_code;
            if (jit32_code + jit32_code_size > end) end = jit32_code + jit32_code_size;
        }
        jit32_code = first;
        jit32_code_size = end - first;
    }
    for (unsigned k = 0; k < JIT16P_DATAS; ++k) {
        data_line_t *const line = &f16p_datas[k];
        if (line->host && line->base < hi && line->base + (line->selector > 3u ? last_of(&line->lo) : 0xFFFFu) >= lo) line->selector = NO_SELECTOR;
    }
    static const uint8_t used[3] = { regss, regds, reges };
    for (unsigned k = 0; k < 3u; ++k) {
        const uint32_t base = cpu_state.segment_base[used[k]];
        if (base < hi && base + last_in(cpu_state.selector[used[k]], base) >= lo) cpu_state.t16.known[0] = ~0u;
    }
}

/* ---- recording ---- */
/* The instruction at linear address at: can it be in a trace? */
static bool record_protected(uint32_t at, uint32_t ip, x86_insn_t *in)
{
    if (ip >= 0x10000u - JIT16_WINDOW || !(at < LIMIT8 - JIT16_WINDOW || at - 0x100000u < extended - JIT16_WINDOW) ||
        !x86_decode_wide(fast_memory + at, (uint16_t)ip, in)) return false;
    if (in->pad) x86_decode_pad(fast_memory + at, (uint16_t)ip, 1, in);         /* one by one */
    switch (in->op) {
    case XO_LOOPCC: return false;
    case XO_FPU: return false;          /* (the interpreter has them; the way there and back costs more than the rest of the trace gains) */
    case XO_MISC: return in->sub != MISC_STD;
    case XO_IO: return in->sub != IO_OUT || in->local || in->a.imm != 0xE7u;    /* (a call of WINN, which may start programs) */
    default: return true;
    }
}
/* It ran, and CS (id) and IP are base and next now. Not where it went to
 * another level, or anywhere but where it leads: a trace would not. */
static bool goes_on(const x86_insn_t *in, uint32_t base, uint32_t next, uint32_t id)
{
    if (!id || (J->code[id >> 16].selector ^ J->code[rec.id[0] >> 16].selector) & 3u) return false;
    switch (in->op) {
    case XO_JCC: case XO_JMP: case XO_LOOP: case XO_JCXZ: case XO_CALL: case XO_RET: case XO_IND: case XO_FAR: return true;
    default: return base == rec.cs[rec.n] && id == rec.id[rec.n] && next == (uint16_t)(in->ip + in->len);
    }
}
