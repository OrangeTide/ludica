/* cpu286.c - Intel 80286 CPU emulation
 *
 * Interpretive decode-dispatch with per-instruction cycle counting.
 * Cycle counts from Intel 286 Programmer's Reference Manual.
 *
 * At 6 MHz, one CGA scanline ≈ 382 CPU cycles. I/O access triggers
 * device catch-up to cpu.cycles for sub-scanline timing accuracy.
 */
#include "cpu286.h"
#include "lilpc.h"
#include <stdio.h>
#include <string.h>
#include <setjmp.h>

/*
 * Segment-limit faults. On the 286 a data operand that crosses its segment
 * limit raises a fault (#GP, or #SS for a stack-segment access) instead of
 * wrapping as the 8086 did. In real mode the limit is 64 KB, so only a word
 * access at offset FFFFh crosses it. The fault is restartable: the CPU state
 * is restored to the start of the instruction, so an access deep inside operand
 * decode unwinds with longjmp back to the step loop, which restores the
 * register snapshot and vectors. g_fault_armed gates the check to the window
 * where the jump target is valid (not during exception delivery).
 */
static jmp_buf g_fault_env;
static int g_fault_vec;
static bool g_fault_armed;
/* Error code to push with the next fault, or -1 for none. Protected-mode
 * faults from a bad selector carry the selector as an error code; most faults
 * (and all real-mode faults) have none. */
static int g_fault_err = -1;
/* Set by the INT/INT3/INTO opcodes before vectoring: a software interrupt is
 * subject to the gate DPL-vs-CPL privilege check, where a hardware interrupt
 * or a processor exception is not. Consumed once at interrupt entry. */
static bool g_soft_int = false;

/* ================================================================
 * Parity lookup table: 1 = even parity (PF set), 0 = odd
 * ================================================================ */
static const uint8_t parity_table[256] = {
	1,0,0,1,0,1,1,0, 0,1,1,0,1,0,0,1, 0,1,1,0,1,0,0,1, 1,0,0,1,0,1,1,0,
	0,1,1,0,1,0,0,1, 1,0,0,1,0,1,1,0, 1,0,0,1,0,1,1,0, 0,1,1,0,1,0,0,1,
	0,1,1,0,1,0,0,1, 1,0,0,1,0,1,1,0, 1,0,0,1,0,1,1,0, 0,1,1,0,1,0,0,1,
	1,0,0,1,0,1,1,0, 0,1,1,0,1,0,0,1, 0,1,1,0,1,0,0,1, 1,0,0,1,0,1,1,0,
	0,1,1,0,1,0,0,1, 1,0,0,1,0,1,1,0, 1,0,0,1,0,1,1,0, 0,1,1,0,1,0,0,1,
	1,0,0,1,0,1,1,0, 0,1,1,0,1,0,0,1, 0,1,1,0,1,0,0,1, 1,0,0,1,0,1,1,0,
	1,0,0,1,0,1,1,0, 0,1,1,0,1,0,0,1, 0,1,1,0,1,0,0,1, 1,0,0,1,0,1,1,0,
	0,1,1,0,1,0,0,1, 1,0,0,1,0,1,1,0, 1,0,0,1,0,1,1,0, 0,1,1,0,1,0,0,1,
};

/* ================================================================
 * Instruction fetch
 * ================================================================ */
static inline uint8_t fetch_u8(lilpc_t *pc)
{
	cpu286_t *cpu = &pc->cpu;
	/*
	 * The 286 limits an instruction to 10 bytes including prefixes. Fetching
	 * an 11th byte raises #GP(0) with the faulting instruction's own address
	 * (no error code in real mode). The check fires during operand decode,
	 * before the instruction executes, so no state is committed.
	 */
	if (g_fault_armed && (uint16_t)(cpu->ip - cpu->prev_ip) >= 10) {
		g_fault_vec = 13;
		g_fault_err = (cpu->msw & MSW_PE) ? 0 : -1;
		longjmp(g_fault_env, 1);
	}
	uint8_t val = bus_read8(&pc->bus,
		(uint32_t)cpu->seg[SEG_CS].base + cpu->ip);
	cpu->ip++;
	return val;
}

static inline uint16_t fetch_u16(lilpc_t *pc)
{
	uint8_t lo = fetch_u8(pc);
	uint8_t hi = fetch_u8(pc);
	return lo | ((uint16_t)hi << 8);
}

/* ================================================================
 * Register access by ModR/M index
 * ================================================================ */
static inline uint8_t get_reg8(cpu286_t *cpu, int idx)
{
	/* 0=AL 1=CL 2=DL 3=BL 4=AH 5=CH 6=DH 7=BH */
	switch (idx & 7) {
	case 0: return cpu->al;  case 1: return cpu->cl;
	case 2: return cpu->dl;  case 3: return cpu->bl;
	case 4: return cpu->ah;  case 5: return cpu->ch;
	case 6: return cpu->dh;  case 7: return cpu->bh;
	}
	return 0;
}

static inline void set_reg8(cpu286_t *cpu, int idx, uint8_t val)
{
	switch (idx & 7) {
	case 0: cpu->al = val; break;  case 1: cpu->cl = val; break;
	case 2: cpu->dl = val; break;  case 3: cpu->bl = val; break;
	case 4: cpu->ah = val; break;  case 5: cpu->ch = val; break;
	case 6: cpu->dh = val; break;  case 7: cpu->bh = val; break;
	}
}

static inline uint16_t get_reg16(cpu286_t *cpu, int idx)
{
	/* 0=AX 1=CX 2=DX 3=BX 4=SP 5=BP 6=SI 7=DI */
	switch (idx & 7) {
	case 0: return cpu->ax;  case 1: return cpu->cx;
	case 2: return cpu->dx;  case 3: return cpu->bx;
	case 4: return cpu->sp;  case 5: return cpu->bp;
	case 6: return cpu->si;  case 7: return cpu->di;
	}
	return 0;
}

static inline void set_reg16(cpu286_t *cpu, int idx, uint16_t val)
{
	switch (idx & 7) {
	case 0: cpu->ax = val; break;  case 1: cpu->cx = val; break;
	case 2: cpu->dx = val; break;  case 3: cpu->bx = val; break;
	case 4: cpu->sp = val; break;  case 5: cpu->bp = val; break;
	case 6: cpu->si = val; break;  case 7: cpu->di = val; break;
	}
}

/* ================================================================
 * Segment/memory helpers
 * ================================================================ */
static inline int eff_seg(cpu286_t *cpu, int def_seg)
{
	return (cpu->seg_override != SEG_NONE) ? cpu->seg_override : def_seg;
}

/*
 * access-byte bit fields (286 segment/system descriptor)
 */
#define ACC_P    0x80   /* present */
#define ACC_DPL  0x60   /* descriptor privilege level (bits 6:5) */
#define ACC_S    0x10   /* 1 = code/data, 0 = system */
#define ACC_E    0x08   /* code segment (executable) */
#define ACC_DC   0x04   /* code: conforming; data: expand-down */
#define ACC_WR   0x02   /* data: writable; code: readable */
#define ACC_DPL_SHIFT 5

/*
 * A word access must lie within the segment limit, or it faults (#SS for a
 * stack-segment access, #GP otherwise) and unwinds to the step loop. In real
 * mode the limit is 64 KB, so only offset FFFFh crosses it. In protected mode
 * the cached descriptor limit is the authority; an expand-down data segment
 * inverts the valid range. A limit violation carries error code 0, not a
 * selector.
 */
static inline void check_limit16(lilpc_t *pc, int seg, uint16_t off)
{
	if (!g_fault_armed)
		return;
	cpu286_t *cpu = &pc->cpu;
	bool bad;
	if (!(cpu->msw & MSW_PE)) {
		bad = (off == 0xFFFF);
	} else {
		uint16_t lim = cpu->seg[seg].limit;
		uint8_t acc = cpu->seg[seg].access;
		if ((acc & ACC_S) && !(acc & ACC_E) && (acc & ACC_DC))
			/* expand-down: valid range is (limit, FFFFh] */
			bad = (off <= lim) || (off == 0xFFFF);
		else
			bad = ((uint32_t)off + 1 > lim);
	}
	if (bad) {
		/* A stack-segment violation is #SS only in protected mode; real
		 * mode reports every segment-limit violation as #GP. */
		if ((cpu->msw & MSW_PE) && seg == SEG_SS) {
			g_fault_vec = 12;
			g_fault_err = 0;
		} else {
			g_fault_vec = 13;
			g_fault_err = (cpu->msw & MSW_PE) ? 0 : -1;
		}
		longjmp(g_fault_env, 1);
	}
}

/*
 * A single-byte access must lie within the segment limit. In real mode a byte
 * offset always fits in the 64 KB segment, so only protected mode checks.
 */
static inline void check_limit8(lilpc_t *pc, int seg, uint16_t off)
{
	if (!g_fault_armed)
		return;
	cpu286_t *cpu = &pc->cpu;
	if (!(cpu->msw & MSW_PE))
		return;
	uint16_t lim = cpu->seg[seg].limit;
	uint8_t acc = cpu->seg[seg].access;
	bool bad;
	if ((acc & ACC_S) && !(acc & ACC_E) && (acc & ACC_DC))
		bad = (off <= lim);     /* expand-down: valid range is (limit, FFFFh] */
	else
		bad = (off > lim);      /* expand-up: valid range is [0, limit] */
	if (bad) {
		g_fault_vec = (seg == SEG_SS) ? 12 : 13;
		g_fault_err = 0;
		longjmp(g_fault_env, 1);
	}
}

/*
 * A write in protected mode must target a writable segment: a data segment
 * (not a system or code segment) with the writable bit set. A code segment or
 * a read-only data segment faults (#SS for the stack segment, #GP otherwise)
 * with error code 0.
 */
static inline void check_writable(lilpc_t *pc, int seg)
{
	if (!g_fault_armed)
		return;
	cpu286_t *cpu = &pc->cpu;
	if (!(cpu->msw & MSW_PE))
		return;
	uint8_t acc = cpu->seg[seg].access;
	bool writable = (acc & ACC_S) && !(acc & ACC_E) && (acc & ACC_WR);
	if (!writable) {
		g_fault_vec = (seg == SEG_SS) ? 12 : 13;
		g_fault_err = 0;
		longjmp(g_fault_env, 1);
	}
}

static inline uint8_t read_mem8(lilpc_t *pc, int seg, uint16_t off)
{
	check_limit8(pc, seg, off);
	return bus_read8(&pc->bus, pc->cpu.seg[seg].base + off);
}

static inline uint16_t read_mem16(lilpc_t *pc, int seg, uint16_t off)
{
	check_limit16(pc, seg, off);
	return bus_read16(&pc->bus, pc->cpu.seg[seg].base + off);
}

static inline void write_mem8(lilpc_t *pc, int seg, uint16_t off, uint8_t v)
{
	check_writable(pc, seg);
	check_limit8(pc, seg, off);
	bus_write8(&pc->bus, pc->cpu.seg[seg].base + off, v);
}

static inline void write_mem16(lilpc_t *pc, int seg, uint16_t off, uint16_t v)
{
	check_writable(pc, seg);
	check_limit16(pc, seg, off);
	bus_write16(&pc->bus, pc->cpu.seg[seg].base + off, v);
}

/*
 * String-element access. The index register advances only after the access
 * succeeds, so a segment-limit fault leaves it unchanged and the element can be
 * retried when the step loop restarts the instruction. The REP count is
 * likewise decremented only after the whole element completes. MOVS and CMPS
 * touch two operands per element and must commit both pointers together, so
 * they do not use these single-operand helpers.
 */
static inline uint8_t str_read8(lilpc_t *pc, int seg, uint16_t *idx, int dir)
{
	uint8_t v = read_mem8(pc, seg, *idx);
	*idx += dir;
	return v;
}

static inline uint16_t str_read16(lilpc_t *pc, int seg, uint16_t *idx, int dir)
{
	uint16_t v = read_mem16(pc, seg, *idx);
	*idx += dir;
	return v;
}

static inline void str_write8(lilpc_t *pc, int seg, uint16_t *idx, int dir,
			      uint8_t v)
{
	write_mem8(pc, seg, *idx, v);
	*idx += dir;
}

static inline void str_write16(lilpc_t *pc, int seg, uint16_t *idx, int dir,
			       uint16_t v)
{
	write_mem16(pc, seg, *idx, v);
	*idx += dir;
}

/* ================================================================
 * ModR/M decoder (16-bit addressing only, no SIB on 286)
 * ================================================================ */
typedef struct {
	int mod, reg, rm;
	uint16_t ea;	/* effective address offset */
	int seg;	/* segment for memory access */
	bool is_mem;	/* true if memory operand (mod != 3) */
} modrm_t;

static modrm_t decode_modrm(lilpc_t *pc)
{
	cpu286_t *cpu = &pc->cpu;
	uint8_t byte = fetch_u8(pc);
	modrm_t m;
	m.mod = (byte >> 6) & 3;
	m.reg = (byte >> 3) & 7;
	m.rm = byte & 7;
	m.is_mem = (m.mod != 3);

	if (!m.is_mem) {
		m.seg = SEG_DS;
		m.ea = 0;
		return m;
	}

	int def_seg = SEG_DS;
	uint16_t ea = 0;

	switch (m.rm) {
	case 0: ea = cpu->bx + cpu->si; break;
	case 1: ea = cpu->bx + cpu->di; break;
	case 2: ea = cpu->bp + cpu->si; def_seg = SEG_SS; break;
	case 3: ea = cpu->bp + cpu->di; def_seg = SEG_SS; break;
	case 4: ea = cpu->si; break;
	case 5: ea = cpu->di; break;
	case 6:
		if (m.mod == 0) {
			ea = fetch_u16(pc);
		} else {
			ea = cpu->bp;
			def_seg = SEG_SS;
		}
		break;
	case 7: ea = cpu->bx; break;
	}

	if (m.mod == 1)
		ea += (int16_t)(int8_t)fetch_u8(pc);
	else if (m.mod == 2)
		ea += fetch_u16(pc);

	m.ea = ea;
	m.seg = eff_seg(cpu, def_seg);
	return m;
}

/* Read/write through decoded ModR/M */
static inline uint8_t read_rm8(lilpc_t *pc, modrm_t *m)
{
	if (!m->is_mem) return get_reg8(&pc->cpu, m->rm);
	return read_mem8(pc, m->seg, m->ea);
}

static inline uint16_t read_rm16(lilpc_t *pc, modrm_t *m)
{
	if (!m->is_mem) return get_reg16(&pc->cpu, m->rm);
	return read_mem16(pc, m->seg, m->ea);
}

static inline void write_rm8(lilpc_t *pc, modrm_t *m, uint8_t val)
{
	if (!m->is_mem) set_reg8(&pc->cpu, m->rm, val);
	else write_mem8(pc, m->seg, m->ea, val);
}

static inline void write_rm16(lilpc_t *pc, modrm_t *m, uint16_t val)
{
	if (!m->is_mem) set_reg16(&pc->cpu, m->rm, val);
	else write_mem16(pc, m->seg, m->ea, val);
}

/* ================================================================
 * Flag computation
 * ================================================================ */
static inline void set_szp8(cpu286_t *cpu, uint8_t r)
{
	cpu->flags &= ~(FLAG_SF | FLAG_ZF | FLAG_PF);
	if (r & 0x80) cpu->flags |= FLAG_SF;
	if (r == 0) cpu->flags |= FLAG_ZF;
	if (parity_table[r]) cpu->flags |= FLAG_PF;
}

static inline void set_szp16(cpu286_t *cpu, uint16_t r)
{
	cpu->flags &= ~(FLAG_SF | FLAG_ZF | FLAG_PF);
	if (r & 0x8000) cpu->flags |= FLAG_SF;
	if (r == 0) cpu->flags |= FLAG_ZF;
	if (parity_table[r & 0xFF]) cpu->flags |= FLAG_PF;
}

/*
 * DIV and IDIV leave their arithmetic flags in a state Intel documents as
 * undefined, but the Harris 80C286 is deterministic. Matched exactly against
 * the SingleStepTests captures: SF/ZF/PF come from the remainder (signed for
 * IDIV), AF is always set, and CF always equals OF. For an unsigned DIV, CF/OF
 * carry the borrow of the final trial subtraction in the shift-and-subtract
 * division loop; for a signed IDIV they are set when the divisor is
 * non-negative. `rem` is the remainder as written to its result register (AH
 * for byte, DX for word); `w` is 8 or 16.
 */
static void set_div_flags(cpu286_t *cpu, int w, uint32_t rem,
			  uint32_t dividend, uint32_t divisor, bool is_idiv)
{
	uint32_t mask = (w == 8) ? 0xFFu : 0xFFFFu;
	uint32_t msb = (w == 8) ? 0x80u : 0x8000u;
	cpu->flags &= ~(FLAG_SF | FLAG_ZF | FLAG_PF | FLAG_CF | FLAG_OF);
	if (rem & msb) cpu->flags |= FLAG_SF;
	if ((rem & mask) == 0) cpu->flags |= FLAG_ZF;
	if (parity_table[rem & 0xFF]) cpu->flags |= FLAG_PF;
	cpu->flags |= FLAG_AF;

	bool cfof;
	if (is_idiv) {
		cfof = (divisor & msb) == 0;    /* set when the divisor is >= 0 */
	} else {
		/* Replay the shift-and-subtract loop to recover the borrow of its
		 * last trial subtraction, which is what the 286 leaves in CF/OF. */
		uint32_t hi = (dividend >> w) & mask, lo = dividend & mask;
		uint32_t d = divisor & mask;
		int cf = 0, borrow = 0;
		for (int i = 0; i < w; i++) {
			uint32_t nlo = ((lo << 1) | cf) & mask;
			int cmid = (lo >> (w - 1)) & 1;
			uint32_t nhi = ((hi << 1) | cmid) & mask;
			int ctop = (hi >> (w - 1)) & 1;
			lo = nlo; hi = nhi; cf = ctop;
			if (cf) {
				borrow = (hi < d);
				hi = (hi - d) & mask;
				cf = 0;
			} else {
				borrow = (hi < d);
				if (!borrow) { hi = (hi - d) & mask; cf = 0; }
				else cf = 1;
			}
		}
		cfof = borrow;
	}
	if (cfof) cpu->flags |= FLAG_CF | FLAG_OF;
}

static inline void flags_add8(cpu286_t *cpu, uint8_t a, uint8_t b, uint16_t r)
{
	set_szp8(cpu, (uint8_t)r);
	cpu->flags &= ~(FLAG_CF | FLAG_OF | FLAG_AF);
	if (r & 0x100) cpu->flags |= FLAG_CF;
	if ((a ^ b ^ r) & 0x10) cpu->flags |= FLAG_AF;
	if (((a ^ r) & (b ^ r)) & 0x80) cpu->flags |= FLAG_OF;
}

static inline void flags_add16(cpu286_t *cpu, uint16_t a, uint16_t b, uint32_t r)
{
	set_szp16(cpu, (uint16_t)r);
	cpu->flags &= ~(FLAG_CF | FLAG_OF | FLAG_AF);
	if (r & 0x10000) cpu->flags |= FLAG_CF;
	if ((a ^ b ^ r) & 0x10) cpu->flags |= FLAG_AF;
	if (((a ^ r) & (b ^ r)) & 0x8000) cpu->flags |= FLAG_OF;
}

static inline void flags_sub8(cpu286_t *cpu, uint8_t a, uint8_t b, uint16_t r)
{
	set_szp8(cpu, (uint8_t)r);
	cpu->flags &= ~(FLAG_CF | FLAG_OF | FLAG_AF);
	if (a < b) cpu->flags |= FLAG_CF;
	if ((a ^ b ^ r) & 0x10) cpu->flags |= FLAG_AF;
	if (((a ^ b) & (a ^ r)) & 0x80) cpu->flags |= FLAG_OF;
}

static inline void flags_sub16(cpu286_t *cpu, uint16_t a, uint16_t b, uint32_t r)
{
	set_szp16(cpu, (uint16_t)r);
	cpu->flags &= ~(FLAG_CF | FLAG_OF | FLAG_AF);
	if (a < b) cpu->flags |= FLAG_CF;
	if ((a ^ b ^ r) & 0x10) cpu->flags |= FLAG_AF;
	if (((a ^ b) & (a ^ r)) & 0x8000) cpu->flags |= FLAG_OF;
}

static inline void flags_logic8(cpu286_t *cpu, uint8_t r)
{
	set_szp8(cpu, r);
	cpu->flags &= ~(FLAG_CF | FLAG_OF | FLAG_AF);
}

static inline void flags_logic16(cpu286_t *cpu, uint16_t r)
{
	set_szp16(cpu, r);
	cpu->flags &= ~(FLAG_CF | FLAG_OF | FLAG_AF);
}

/* ================================================================
 * ALU operations (shared by opcodes 00-3D and groups 80-83)
 *
 * 0=ADD 1=OR 2=ADC 3=SBB 4=AND 5=SUB 6=XOR 7=CMP
 * Returns result. For CMP, result is discarded by caller.
 * ================================================================ */
static uint8_t alu8(cpu286_t *cpu, int op, uint8_t a, uint8_t b)
{
	uint16_t r;
	uint16_t cf = (cpu->flags & FLAG_CF) ? 1 : 0;

	switch (op) {
	case 0: /* ADD */ r = (uint16_t)a + b; flags_add8(cpu, a, b, r); break;
	case 1: /* OR  */ r = a | b; flags_logic8(cpu, (uint8_t)r); break;
	case 2: /* ADC */ r = (uint16_t)a + b + cf; flags_add8(cpu, a, b, r); break;
	case 3: /* SBB */ r = (uint16_t)a - b - cf; flags_sub8(cpu, a, b, r);
		/* AF/OF come from the full borrow (r already includes cf) with
		 * the original operand; only CF needs the borrow-chain fix. */
		cpu->flags &= ~FLAG_CF;
		if ((uint16_t)a < (uint16_t)b + cf) cpu->flags |= FLAG_CF;
		break;
	case 4: /* AND */ r = a & b; flags_logic8(cpu, (uint8_t)r); break;
	case 5: /* SUB */ r = (uint16_t)a - b; flags_sub8(cpu, a, b, r); break;
	case 6: /* XOR */ r = a ^ b; flags_logic8(cpu, (uint8_t)r); break;
	case 7: /* CMP */ r = (uint16_t)a - b; flags_sub8(cpu, a, b, r); break;
	default: r = 0; break;
	}
	return (uint8_t)r;
}

static uint16_t alu16(cpu286_t *cpu, int op, uint16_t a, uint16_t b)
{
	uint32_t r;
	uint32_t cf = (cpu->flags & FLAG_CF) ? 1 : 0;

	switch (op) {
	case 0: r = (uint32_t)a + b; flags_add16(cpu, a, b, r); break;
	case 1: r = a | b; flags_logic16(cpu, (uint16_t)r); break;
	case 2: r = (uint32_t)a + b + cf; flags_add16(cpu, a, b, r); break;
	case 3: r = (uint32_t)a - b - cf; flags_sub16(cpu, a, b, r);
		cpu->flags &= ~FLAG_CF;
		if ((uint32_t)a < (uint32_t)b + cf) cpu->flags |= FLAG_CF;
		break;
	case 4: r = a & b; flags_logic16(cpu, (uint16_t)r); break;
	case 5: r = (uint32_t)a - b; flags_sub16(cpu, a, b, r); break;
	case 6: r = a ^ b; flags_logic16(cpu, (uint16_t)r); break;
	case 7: r = (uint32_t)a - b; flags_sub16(cpu, a, b, r); break;
	default: r = 0; break;
	}
	return (uint16_t)r;
}

/* ================================================================
 * Stack operations
 * ================================================================ */
static inline void push16(lilpc_t *pc, uint16_t val)
{
	pc->cpu.sp -= 2;
	write_mem16(pc, SEG_SS, pc->cpu.sp, val);
}

static inline uint16_t pop16(lilpc_t *pc)
{
	uint16_t val = read_mem16(pc, SEG_SS, pc->cpu.sp);
	pc->cpu.sp += 2;
	return val;
}

/* ================================================================
 * Shift/rotate operations (group 2)
 * ================================================================ */
static uint8_t shift8(cpu286_t *cpu, int op, uint8_t val, int count)
{
	uint16_t r;
	if (count == 0) return val;
	count &= 0x1F; /* 286 masks to 5 bits */
	if (count == 0) return val;

	switch (op) {
	case 0: /* ROL */
		for (int i = 0; i < count; i++) {
			int msb = (val >> 7) & 1;
			val = (val << 1) | msb;
		}
		cpu->flags = (cpu->flags & ~FLAG_CF) | (val & 1);
		cpu->flags &= ~FLAG_OF;	/* OF = msb ^ lsb of result, any count */
		if (((val >> 7) ^ val) & 1)
			cpu->flags |= FLAG_OF;
		return val;
	case 1: /* ROR */
		for (int i = 0; i < count; i++) {
			int lsb = val & 1;
			val = (val >> 1) | (lsb << 7);
		}
		cpu->flags = (cpu->flags & ~FLAG_CF) | ((val >> 7) & 1);
		cpu->flags &= ~FLAG_OF;	/* OF = msb ^ bit6 of result, any count */
		if (((val >> 7) ^ (val >> 6)) & 1)
			cpu->flags |= FLAG_OF;
		return val;
	case 2: /* RCL */
		for (int i = 0; i < count; i++) {
			int cf = (cpu->flags & FLAG_CF) ? 1 : 0;
			cpu->flags &= ~FLAG_CF;
			if (val & 0x80) cpu->flags |= FLAG_CF;
			val = (val << 1) | cf;
		}
		cpu->flags &= ~FLAG_OF;	/* OF = msb(result) ^ CF, any count */
		if (((val >> 7) & 1) ^ ((cpu->flags & FLAG_CF) ? 1 : 0))
			cpu->flags |= FLAG_OF;
		return val;
	case 3: /* RCR */
		for (int i = 0; i < count; i++) {
			int cf = (cpu->flags & FLAG_CF) ? 1 : 0;
			cpu->flags &= ~FLAG_CF;
			if (val & 1) cpu->flags |= FLAG_CF;
			val = (val >> 1) | (cf << 7);
		}
		cpu->flags &= ~FLAG_OF;	/* OF = msb ^ bit6 of result, any count */
		if (((val >> 7) ^ (val >> 6)) & 1)
			cpu->flags |= FLAG_OF;
		return val;
	case 4: /* SHL/SAL */
	case 6: /* SHL/SAL (undocumented alias) */
		r = (uint16_t)val << count;
		cpu->flags &= ~FLAG_CF;
		if ((val << (count - 1)) & 0x80) cpu->flags |= FLAG_CF;
		val = (uint8_t)r;
		set_szp8(cpu, val);
		cpu->flags &= ~FLAG_AF;	/* the 286 leaves AF = result bit 4 */
		if (val & 0x10) cpu->flags |= FLAG_AF;
		cpu->flags &= ~FLAG_OF;	/* OF = msb(result) ^ CF, for any count */
		if (((val >> 7) & 1) ^ ((cpu->flags & FLAG_CF) ? 1 : 0))
			cpu->flags |= FLAG_OF;
		return val;
	case 5: /* SHR */
		cpu->flags &= ~FLAG_CF;
		if ((val >> (count - 1)) & 1) cpu->flags |= FLAG_CF;
		cpu->flags &= ~FLAG_OF;	/* OF = original msb for count 1, else 0 */
		if (count == 1 && (val & 0x80)) cpu->flags |= FLAG_OF;
		val >>= count;
		set_szp8(cpu, val);
		cpu->flags |= FLAG_AF;	/* the 286 sets AF on a shift */
		return val;
	case 7: /* SAR */
		cpu->flags &= ~FLAG_CF;
		if (((int8_t)val >> (count - 1)) & 1) cpu->flags |= FLAG_CF;
		val = (uint8_t)((int8_t)val >> count);
		set_szp8(cpu, val);
		cpu->flags |= FLAG_AF;	/* the 286 sets AF on a shift */
		cpu->flags &= ~FLAG_OF;	/* SAR never overflows */
		return val;
	}
	return val;
}

static uint16_t shift16(cpu286_t *cpu, int op, uint16_t val, int count)
{
	uint32_t r;
	if (count == 0) return val;
	count &= 0x1F;
	if (count == 0) return val;

	switch (op) {
	case 0: /* ROL */
		for (int i = 0; i < count; i++) {
			int msb = (val >> 15) & 1;
			val = (val << 1) | msb;
		}
		cpu->flags = (cpu->flags & ~FLAG_CF) | (val & 1);
		cpu->flags &= ~FLAG_OF;	/* OF = msb ^ lsb of result, any count */
		if (((val >> 15) ^ val) & 1)
			cpu->flags |= FLAG_OF;
		return val;
	case 1: /* ROR */
		for (int i = 0; i < count; i++) {
			int lsb = val & 1;
			val = (val >> 1) | (lsb << 15);
		}
		cpu->flags = (cpu->flags & ~FLAG_CF) | ((val >> 15) & 1);
		cpu->flags &= ~FLAG_OF;	/* OF = msb ^ bit14 of result, any count */
		if (((val >> 15) ^ (val >> 14)) & 1)
			cpu->flags |= FLAG_OF;
		return val;
	case 2: /* RCL */
		for (int i = 0; i < count; i++) {
			int cf = (cpu->flags & FLAG_CF) ? 1 : 0;
			cpu->flags &= ~FLAG_CF;
			if (val & 0x8000) cpu->flags |= FLAG_CF;
			val = (val << 1) | cf;
		}
		cpu->flags &= ~FLAG_OF;	/* OF = msb(result) ^ CF, any count */
		if (((val >> 15) & 1) ^ ((cpu->flags & FLAG_CF) ? 1 : 0))
			cpu->flags |= FLAG_OF;
		return val;
	case 3: /* RCR */
		for (int i = 0; i < count; i++) {
			int cf = (cpu->flags & FLAG_CF) ? 1 : 0;
			cpu->flags &= ~FLAG_CF;
			if (val & 1) cpu->flags |= FLAG_CF;
			val = (val >> 1) | (cf << 15);
		}
		cpu->flags &= ~FLAG_OF;	/* OF = msb ^ bit14 of result, any count */
		if (((val >> 15) ^ (val >> 14)) & 1)
			cpu->flags |= FLAG_OF;
		return val;
	case 4: /* SHL */
	case 6:
		r = (uint32_t)val << count;
		cpu->flags &= ~FLAG_CF;
		if ((val << (count - 1)) & 0x8000) cpu->flags |= FLAG_CF;
		val = (uint16_t)r;
		set_szp16(cpu, val);
		cpu->flags &= ~FLAG_AF;	/* the 286 leaves AF = result bit 4 */
		if (val & 0x10) cpu->flags |= FLAG_AF;
		cpu->flags &= ~FLAG_OF;	/* OF = msb(result) ^ CF, for any count */
		if (((val >> 15) & 1) ^ ((cpu->flags & FLAG_CF) ? 1 : 0))
			cpu->flags |= FLAG_OF;
		return val;
	case 5: /* SHR */
		cpu->flags &= ~FLAG_CF;
		if ((val >> (count - 1)) & 1) cpu->flags |= FLAG_CF;
		cpu->flags &= ~FLAG_OF;	/* OF = original msb for count 1, else 0 */
		if (count == 1 && (val & 0x8000)) cpu->flags |= FLAG_OF;
		val >>= count;
		set_szp16(cpu, val);
		cpu->flags |= FLAG_AF;	/* the 286 sets AF on a shift */
		return val;
	case 7: /* SAR */
		cpu->flags &= ~FLAG_CF;
		if (((int16_t)val >> (count - 1)) & 1) cpu->flags |= FLAG_CF;
		val = (uint16_t)((int16_t)val >> count);
		set_szp16(cpu, val);
		cpu->flags |= FLAG_AF;	/* the 286 sets AF on a shift */
		cpu->flags &= ~FLAG_OF;	/* SAR never overflows */
		return val;
	}
	return val;
}

/* ================================================================
 * Condition code evaluation (for Jcc, SETcc, CMOVcc)
 * ================================================================ */
static inline bool eval_cc(cpu286_t *cpu, int cc)
{
	switch (cc) {
	case 0x0: return (cpu->flags & FLAG_OF) != 0;		/* O */
	case 0x1: return (cpu->flags & FLAG_OF) == 0;		/* NO */
	case 0x2: return (cpu->flags & FLAG_CF) != 0;		/* B/C/NAE */
	case 0x3: return (cpu->flags & FLAG_CF) == 0;		/* AE/NB/NC */
	case 0x4: return (cpu->flags & FLAG_ZF) != 0;		/* E/Z */
	case 0x5: return (cpu->flags & FLAG_ZF) == 0;		/* NE/NZ */
	case 0x6: return (cpu->flags & (FLAG_CF|FLAG_ZF)) != 0; /* BE/NA */
	case 0x7: return (cpu->flags & (FLAG_CF|FLAG_ZF)) == 0; /* A/NBE */
	case 0x8: return (cpu->flags & FLAG_SF) != 0;		/* S */
	case 0x9: return (cpu->flags & FLAG_SF) == 0;		/* NS */
	case 0xA: return (cpu->flags & FLAG_PF) != 0;		/* P/PE */
	case 0xB: return (cpu->flags & FLAG_PF) == 0;		/* NP/PO */
	case 0xC: /* L/NGE: SF != OF */
		return !!(cpu->flags & FLAG_SF) != !!(cpu->flags & FLAG_OF);
	case 0xD: /* GE/NL: SF == OF */
		return !!(cpu->flags & FLAG_SF) == !!(cpu->flags & FLAG_OF);
	case 0xE: /* LE/NG: ZF=1 or SF != OF */
		return (cpu->flags & FLAG_ZF) ||
			(!!(cpu->flags & FLAG_SF) != !!(cpu->flags & FLAG_OF));
	case 0xF: /* G/NLE: ZF=0 and SF == OF */
		return !(cpu->flags & FLAG_ZF) &&
			(!!(cpu->flags & FLAG_SF) == !!(cpu->flags & FLAG_OF));
	}
	return false;
}

/* ================================================================
 * Protected-mode segment loading
 * ================================================================ */

/*
 * Read an 8-byte 286 descriptor for a selector from the GDT or LDT. Returns 0
 * and fills base (24-bit), limit (16-bit), and the access byte; returns -1 if
 * the selector is outside its table.
 */
static int read_descriptor(lilpc_t *pc, uint16_t sel, uint32_t *base,
	uint16_t *limit, uint8_t *access)
{
	cpu286_t *cpu = &pc->cpu;
	uint32_t table_base;
	uint16_t table_limit;

	if (sel & 0x04) {	/* table indicator: 1 = LDT */
		table_base = cpu->ldtr.base;
		table_limit = cpu->ldtr.limit;
	} else {
		table_base = cpu->gdtr.base;
		table_limit = cpu->gdtr.limit;
	}

	uint16_t index = sel & 0xFFF8;
	if ((uint32_t)index + 7 > table_limit)
		return -1;

	uint32_t da = table_base + index;
	*limit = bus_read16(&pc->bus, da);
	*base = bus_read16(&pc->bus, da + 2) |
		((uint32_t)bus_read8(&pc->bus, da + 4) << 16);
	*access = bus_read8(&pc->bus, da + 5);
	return 0;
}

/*
 * Load a segment register. In protected mode the hidden descriptor cache is
 * filled from the GDT or LDT; in real mode the base is the selector shifted
 * left four. A null selector in protected mode loads a null descriptor.
 */
static void set_seg(lilpc_t *pc, int seg, uint16_t sel)
{
	cpu286_t *cpu = &pc->cpu;
	cpu->seg[seg].sel = sel;

	if (cpu->msw & MSW_PE) {
		if ((sel & 0xFFFC) == 0) {
			cpu->seg[seg].base = 0;
			cpu->seg[seg].limit = 0;
			cpu->seg[seg].access = 0;
			return;
		}
		uint32_t base;
		uint16_t limit;
		uint8_t access;
		if (read_descriptor(pc, sel, &base, &limit, &access) == 0) {
			cpu->seg[seg].base = base;
			cpu->seg[seg].limit = limit;
			cpu->seg[seg].access = access;
		} else {
			cpu->seg[seg].base = (uint32_t)sel << 4;
		}
		return;
	}

	cpu->seg[seg].base = (uint32_t)sel << 4;
	cpu->seg[seg].limit = 0xFFFF;
	cpu->seg[seg].access = 0x93;
}

/*
 * Raise a protected-mode fault that carries a selector error code. Unwinds to
 * the step loop with longjmp, which restores IP to the faulting instruction and
 * vectors, pushing the error code. Only valid while a fault is armed (inside an
 * instruction), which is where segment loads happen.
 */
static void raise_pm_fault(lilpc_t *pc, int vec, uint16_t err)
{
	(void)pc;
	g_fault_vec = vec;
	g_fault_err = err;
	longjmp(g_fault_env, 1);
}

/*
 * Current privilege level. Only meaningful in protected mode, where it is the
 * low two bits of the CS selector.
 */
static inline int cpu_cpl(cpu286_t *cpu)
{
	return cpu->seg[SEG_CS].sel & 3;
}

/*
 * True when an IOPL-sensitive instruction (CLI, STI, IN, OUT and the string
 * I/O forms) is not permitted at the current level: protected mode with
 * CPL numerically greater than IOPL. Such an instruction raises #GP(0).
 */
static inline bool io_not_allowed(cpu286_t *cpu)
{
	if (!(cpu->msw & MSW_PE))
		return false;
	int iopl = (cpu->flags & FLAG_IOPL_MASK) >> FLAG_IOPL_SHIFT;
	return cpu_cpl(cpu) > iopl;
}

/*
 * The FLAGS value a POPF or a same-task IRET installs. Not every field is
 * writable in every mode:
 *   - Real mode: IOPL and NT do not load. The Harris 80C286 clears them on a
 *     real-mode POPF, so only the low 12 bits take effect. Widening this
 *     regresses the real-mode conformance suite, so it must stay.
 *   - Protected mode: IOPL loads only at CPL 0, and IF loads only when
 *     CPL <= IOPL. NT and the arithmetic/control bits always load. Fields that
 *     may not change keep their current value.
 */
static uint16_t popf_value(cpu286_t *cpu, uint16_t v)
{
	if (!(cpu->msw & MSW_PE))
		/* Low 12 bits minus the reserved bits 3 and 5, which the 286
		 * always reads as 0. NT and IOPL do not load in real mode. */
		return (v & 0x0FD5) | FLAGS_ALWAYS_ON;

	int cpl = cpu_cpl(cpu);
	int iopl = (cpu->flags & FLAG_IOPL_MASK) >> FLAG_IOPL_SHIFT;
	uint16_t mask = FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF | FLAG_SF |
			FLAG_TF | FLAG_DF | FLAG_OF | FLAG_NT;
	if (cpl <= iopl)
		mask |= FLAG_IF;
	if (cpl == 0)
		mask |= FLAG_IOPL_MASK;
	return ((cpu->flags & ~mask) | (v & mask) | FLAGS_ALWAYS_ON) & 0x7FFF;
}

/*
 * Privilege test shared by VERR/VERW/LAR/LSL: a conforming code segment is
 * always visible; any other descriptor is reachable only when its DPL is at
 * least as privileged as both the current level and the selector's RPL.
 */
static bool sel_priv_ok(cpu286_t *cpu, uint16_t sel, uint8_t acc)
{
	if ((acc & ACC_S) && (acc & ACC_E) && (acc & ACC_DC))
		return true;
	int dpl = (acc & ACC_DPL) >> ACC_DPL_SHIFT;
	return dpl >= cpu_cpl(cpu) && dpl >= (sel & 3);
}

/* LAR accepts any code/data segment and the LDT, TSS and gate system types. */
static bool lar_type_ok(uint8_t acc)
{
	if (acc & ACC_S)
		return true;
	int t = acc & 0x0F;
	return t >= 1 && t <= 5;
}

/* LSL accepts code/data segments and the LDT and TSS types, which have a
 * limit; it rejects call and task gates, which do not. */
static bool lsl_type_ok(uint8_t acc)
{
	if (acc & ACC_S)
		return true;
	int t = acc & 0x0F;
	return t == 1 || t == 2 || t == 3;
}

/*
 * Loading a code or data segment sets the accessed bit (bit 0 of the access
 * byte) in its descriptor in memory, as the 286 does. System descriptors have
 * no accessed bit, so they are left untouched.
 */
static void set_accessed(lilpc_t *pc, uint16_t sel)
{
	cpu286_t *cpu = &pc->cpu;
	if ((sel & 0xFFFC) == 0)
		return;
	uint32_t tbase = (sel & 0x04) ? cpu->ldtr.base : cpu->gdtr.base;
	uint16_t tlim = (sel & 0x04) ? cpu->ldtr.limit : cpu->gdtr.limit;
	uint16_t idx = sel & 0xFFF8;
	if ((uint32_t)idx + 7 > tlim)
		return;
	uint32_t da = tbase + idx + 5;
	uint8_t acc = bus_read8(&pc->bus, da);
	if ((acc & ACC_S) && !(acc & 0x01))
		bus_write8(&pc->bus, da, acc | 0x01);
}

/*
 * Load a data (DS/ES) or stack (SS) segment register in protected mode with the
 * 286's validation. A bad selector raises the appropriate fault with the
 * selector as the error code. In real mode this is a plain load. CS is loaded
 * through the control-transfer path, not here.
 */
static void load_seg_checked(lilpc_t *pc, int seg, uint16_t sel)
{
	cpu286_t *cpu = &pc->cpu;
	if (!(cpu->msw & MSW_PE)) {
		set_seg(pc, seg, sel);
		return;
	}

	int cpl = cpu->seg[SEG_CS].sel & 3;
	int rpl = sel & 3;
	uint16_t ec = sel & 0xFFFC;     /* error code: selector, low 2 bits clear */

	if (seg == SEG_SS) {
		/* a null stack selector is not allowed */
		if ((sel & 0xFFFC) == 0)
			raise_pm_fault(pc, 13, 0);              /* #GP(0) */
		uint32_t base; uint16_t limit; uint8_t access;
		if (read_descriptor(pc, sel, &base, &limit, &access) != 0)
			raise_pm_fault(pc, 13, ec);             /* #GP(sel) */
		int dpl = (access & ACC_DPL) >> ACC_DPL_SHIFT;
		/* must be a writable data segment, and RPL = DPL = CPL */
		if (!(access & ACC_S) || (access & ACC_E) || !(access & ACC_WR) ||
		    rpl != cpl || dpl != cpl)
			raise_pm_fault(pc, 13, ec);             /* #GP(sel) */
		if (!(access & ACC_P))
			raise_pm_fault(pc, 12, ec);             /* #SS(sel) */
	} else {
		/* DS/ES: a null selector loads a null descriptor (use faults later) */
		if ((sel & 0xFFFC) == 0) {
			set_seg(pc, seg, sel);
			return;
		}
		uint32_t base; uint16_t limit; uint8_t access;
		if (read_descriptor(pc, sel, &base, &limit, &access) != 0)
			raise_pm_fault(pc, 13, ec);             /* #GP(sel) */
		int dpl = (access & ACC_DPL) >> ACC_DPL_SHIFT;
		/* must be data, or a readable code segment */
		if (!(access & ACC_S) ||
		    ((access & ACC_E) && !(access & ACC_WR)))
			raise_pm_fault(pc, 13, ec);             /* #GP(sel) */
		/* privilege: non-conforming code and data need max(CPL,RPL) <= DPL */
		if (!((access & ACC_E) && (access & ACC_DC))) {
			int pl = cpl > rpl ? cpl : rpl;
			if (pl > dpl)
				raise_pm_fault(pc, 13, ec);     /* #GP(sel) */
		}
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);             /* #NP(sel) */
	}

	set_seg(pc, seg, sel);
	set_accessed(pc, sel);
}

/* system descriptor types (access byte low nibble, with S = 0) */
#define SYS_TSS_AVAIL 0x01      /* available 286 TSS */
#define SYS_LDT       0x02      /* local descriptor table */
#define SYS_TSS_BUSY  0x03      /* busy 286 TSS */
#define SYS_CALL_GATE 0x04      /* 286 call gate */
#define SYS_TASK_GATE 0x05      /* task gate */

/* 286 TSS field offsets */
#define TSS_LINK  0x00
#define TSS_SP0   0x02
#define TSS_SS0   0x04
#define TSS_IP    0x0E
#define TSS_FLAGS 0x10
#define TSS_AX    0x12
#define TSS_CX    0x14
#define TSS_DX    0x16
#define TSS_BX    0x18
#define TSS_SP    0x1A
#define TSS_BP    0x1C
#define TSS_SI    0x1E
#define TSS_DI    0x20
#define TSS_ES    0x22
#define TSS_CS    0x24
#define TSS_SS    0x26
#define TSS_DS    0x28
#define TSS_LDT   0x2A
#define TSS_MIN_LIMIT 0x2B      /* a 286 TSS is 44 bytes, limit >= 43 */

/* reason for a task switch, which sets the busy bit and link bookkeeping */
enum { TS_JMP, TS_CALL, TS_IRET, TS_INT };
static void task_switch(lilpc_t *pc, uint16_t new_sel, int kind);

/* Fill the CS descriptor cache from resolved fields. */
static void commit_cs(lilpc_t *pc, uint16_t sel, uint32_t base,
	uint16_t limit, uint8_t access)
{
	cpu286_t *cpu = &pc->cpu;
	cpu->seg[SEG_CS].sel = sel;
	cpu->seg[SEG_CS].base = base;
	cpu->seg[SEG_CS].limit = limit;
	cpu->seg[SEG_CS].access = access;
	set_accessed(pc, sel);
}

/*
 * Far JMP in protected mode. The target is either a code segment, entered at
 * the same privilege level, or a call gate, which a JMP may use only when it
 * does not change privilege. Raises #GP/#NP with the selector error code. In
 * real mode this is a plain load. Sets CS and IP; touches no stack.
 */
static void far_jump(lilpc_t *pc, uint16_t sel, uint16_t off)
{
	cpu286_t *cpu = &pc->cpu;
	if (!(cpu->msw & MSW_PE)) {
		set_seg(pc, SEG_CS, sel);
		cpu->ip = off;
		return;
	}

	int cpl = cpu->seg[SEG_CS].sel & 3;
	int rpl = sel & 3;
	uint16_t ec = sel & 0xFFFC;

	if ((sel & 0xFFFC) == 0)
		raise_pm_fault(pc, 13, 0);              /* #GP(0): null CS */
	uint32_t base; uint16_t limit; uint8_t access;
	if (read_descriptor(pc, sel, &base, &limit, &access) != 0)
		raise_pm_fault(pc, 13, ec);             /* #GP(sel) */
	int dpl = (access & ACC_DPL) >> ACC_DPL_SHIFT;

	if (access & ACC_S) {
		/* direct code segment, same privilege */
		if (!(access & ACC_E))
			raise_pm_fault(pc, 13, ec);     /* #GP: not code */
		if (access & ACC_DC) {
			if (dpl > cpl)
				raise_pm_fault(pc, 13, ec);
		} else {
			if (rpl > cpl || dpl != cpl)
				raise_pm_fault(pc, 13, ec);
		}
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);     /* #NP(sel) */
		commit_cs(pc, (sel & 0xFFFC) | cpl, base, limit, access);
		cpu->ip = off;
		return;
	}

	/* system descriptor: a call gate, a TSS, or a task gate */
	uint8_t systype = access & 0x1F;
	if (systype == SYS_TSS_AVAIL || systype == SYS_TSS_BUSY) {
		/* JMP to a TSS: privilege check, then switch tasks */
		if (cpl > dpl || rpl > dpl)
			raise_pm_fault(pc, 13, ec);
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);
		task_switch(pc, sel, TS_JMP);
		return;
	}
	if (systype == SYS_TASK_GATE) {
		if (cpl > dpl || rpl > dpl)
			raise_pm_fault(pc, 13, ec);
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);
		task_switch(pc, (uint16_t)base, TS_JMP);  /* gate word 1: TSS sel */
		return;
	}
	if (systype != SYS_CALL_GATE)
		raise_pm_fault(pc, 13, ec);             /* #GP(sel) */
	/* gate privilege: max(CPL, RPL) <= gate DPL */
	if (cpl > dpl || rpl > dpl)
		raise_pm_fault(pc, 13, ec);
	if (!(access & ACC_P))
		raise_pm_fault(pc, 11, ec);             /* #NP(gate) */

	/* gate fields: offset in the 'limit' slot, selector in the low base
	 * word (read_descriptor packs words 0 and 1 this way) */
	uint16_t gate_off = limit;
	uint16_t dest = (uint16_t)base;
	uint16_t dec = dest & 0xFFFC;

	if ((dest & 0xFFFC) == 0)
		raise_pm_fault(pc, 13, 0);
	uint32_t cbase; uint16_t climit; uint8_t cacc;
	if (read_descriptor(pc, dest, &cbase, &climit, &cacc) != 0)
		raise_pm_fault(pc, 13, dec);
	if (!(cacc & ACC_S) || !(cacc & ACC_E))
		raise_pm_fault(pc, 13, dec);            /* #GP: not code */
	int cdpl = (cacc & ACC_DPL) >> ACC_DPL_SHIFT;
	/* a JMP cannot change privilege: conforming needs DPL <= CPL, a
	 * non-conforming target must be at exactly CPL */
	if (cacc & ACC_DC) {
		if (cdpl > cpl)
			raise_pm_fault(pc, 13, dec);
	} else {
		if (cdpl != cpl)
			raise_pm_fault(pc, 13, dec);
	}
	if (!(cacc & ACC_P))
		raise_pm_fault(pc, 11, dec);            /* #NP(dest) */
	commit_cs(pc, (dest & 0xFFFC) | cpl, cbase, climit, cacc);
	cpu->ip = gate_off;
}

/*
 * Far CALL in protected mode. Handles a direct code segment at the same
 * privilege, a call gate at the same privilege (push the return on the current
 * stack), and a call gate to a more privileged level (switch to the inner stack
 * from the TSS, copy the parameter words, and push the caller's SS:SP and
 * return address). Raises #GP/#NP/#SS/#TS. In real mode this is a plain far
 * call. Validates fully before any stack write so a fault is restartable.
 */
static void far_call(lilpc_t *pc, uint16_t sel, uint16_t off)
{
	cpu286_t *cpu = &pc->cpu;
	if (!(cpu->msw & MSW_PE)) {
		push16(pc, cpu->seg[SEG_CS].sel);
		push16(pc, cpu->ip);
		set_seg(pc, SEG_CS, sel);
		cpu->ip = off;
		return;
	}

	int cpl = cpu->seg[SEG_CS].sel & 3;
	int rpl = sel & 3;
	uint16_t ec = sel & 0xFFFC;
	uint16_t ret_cs = cpu->seg[SEG_CS].sel;
	uint16_t ret_ip = cpu->ip;

	if ((sel & 0xFFFC) == 0)
		raise_pm_fault(pc, 13, 0);              /* #GP(0): null CS */
	uint32_t base; uint16_t limit; uint8_t access;
	if (read_descriptor(pc, sel, &base, &limit, &access) != 0)
		raise_pm_fault(pc, 13, ec);
	int dpl = (access & ACC_DPL) >> ACC_DPL_SHIFT;

	if (access & ACC_S) {
		/* direct code segment, same privilege */
		if (!(access & ACC_E))
			raise_pm_fault(pc, 13, ec);
		if (access & ACC_DC) {
			if (dpl > cpl)
				raise_pm_fault(pc, 13, ec);
		} else {
			if (rpl > cpl || dpl != cpl)
				raise_pm_fault(pc, 13, ec);
		}
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);
		commit_cs(pc, (sel & 0xFFFC) | cpl, base, limit, access);
		push16(pc, ret_cs);
		push16(pc, ret_ip);
		cpu->ip = off;
		return;
	}

	/* system descriptor: a call gate, a TSS, or a task gate */
	uint8_t systype = access & 0x1F;
	if (systype == SYS_TSS_AVAIL || systype == SYS_TSS_BUSY) {
		/* CALL to a TSS: privilege check, then switch tasks */
		if (cpl > dpl || rpl > dpl)
			raise_pm_fault(pc, 13, ec);
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);
		task_switch(pc, sel, TS_CALL);
		return;
	}
	if (systype == SYS_TASK_GATE) {
		if (cpl > dpl || rpl > dpl)
			raise_pm_fault(pc, 13, ec);
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);
		task_switch(pc, (uint16_t)base, TS_CALL);  /* gate word 1: TSS sel */
		return;
	}
	if (systype != SYS_CALL_GATE)
		raise_pm_fault(pc, 13, ec);
	if (cpl > dpl || rpl > dpl)
		raise_pm_fault(pc, 13, ec);             /* gate privilege */
	if (!(access & ACC_P))
		raise_pm_fault(pc, 11, ec);

	uint16_t gate_off = limit;              /* word 0: destination offset */
	uint16_t dest = (uint16_t)base;         /* word 1: destination selector */
	int count = (base >> 16) & 0x1F;        /* byte 4: parameter word count */
	uint16_t dec = dest & 0xFFFC;

	if ((dest & 0xFFFC) == 0)
		raise_pm_fault(pc, 13, 0);
	uint32_t cbase; uint16_t climit; uint8_t cacc;
	if (read_descriptor(pc, dest, &cbase, &climit, &cacc) != 0)
		raise_pm_fault(pc, 13, dec);
	if (!(cacc & ACC_S) || !(cacc & ACC_E))
		raise_pm_fault(pc, 13, dec);
	int cdpl = (cacc & ACC_DPL) >> ACC_DPL_SHIFT;
	/* the target must be no less privileged than the caller */
	if (cdpl > cpl)
		raise_pm_fault(pc, 13, dec);
	if (!(cacc & ACC_P))
		raise_pm_fault(pc, 11, dec);

	bool conforming = (cacc & ACC_DC) != 0;
	if (conforming || cdpl == cpl) {
		/* same privilege: push the return on the current stack */
		commit_cs(pc, (dest & 0xFFFC) | cpl, cbase, climit, cacc);
		push16(pc, ret_cs);
		push16(pc, ret_ip);
		cpu->ip = gate_off;
		return;
	}

	/* privilege increase: new CPL is the target DPL; take the inner stack
	 * for that level from the TSS */
	int ncpl = cdpl;
	uint32_t tss = cpu->tr.base;
	uint16_t nsp = bus_read16(&pc->bus, tss + 2 + ncpl * 4);
	uint16_t nss = bus_read16(&pc->bus, tss + 4 + ncpl * 4);
	uint16_t ssec = nss & 0xFFFC;
	if ((nss & 0xFFFC) == 0)
		raise_pm_fault(pc, 10, ssec);           /* #TS: bad TSS stack */
	uint32_t sbase; uint16_t slimit; uint8_t sacc;
	if (read_descriptor(pc, nss, &sbase, &slimit, &sacc) != 0)
		raise_pm_fault(pc, 10, ssec);
	int sdpl = (sacc & ACC_DPL) >> ACC_DPL_SHIFT;
	if (!(sacc & ACC_S) || (sacc & ACC_E) || !(sacc & ACC_WR) ||
	    (nss & 3) != ncpl || sdpl != ncpl)
		raise_pm_fault(pc, 10, ssec);           /* #TS */
	if (!(sacc & ACC_P))
		raise_pm_fault(pc, 12, ssec);           /* #SS */

	/* read the parameters from the old stack before switching */
	uint16_t old_ss = cpu->seg[SEG_SS].sel;
	uint16_t old_sp = cpu->sp;
	uint32_t old_ss_base = cpu->seg[SEG_SS].base;
	uint16_t params[31];
	for (int i = 0; i < count; i++)
		params[i] = bus_read16(&pc->bus,
			old_ss_base + (uint16_t)(old_sp + i * 2));

	/* switch to the inner stack, then build the new frame */
	cpu->seg[SEG_SS].sel = nss;
	cpu->seg[SEG_SS].base = sbase;
	cpu->seg[SEG_SS].limit = slimit;
	cpu->seg[SEG_SS].access = sacc;
	set_accessed(pc, nss);
	cpu->sp = nsp;
	push16(pc, old_ss);
	push16(pc, old_sp);
	for (int i = count - 1; i >= 0; i--)
		push16(pc, params[i]);
	push16(pc, ret_cs);
	push16(pc, ret_ip);

	commit_cs(pc, (dest & 0xFFFC) | ncpl, cbase, climit, cacc);
	cpu->ip = gate_off;
}

/*
 * After a return to a less privileged level, a DS or ES still holding a segment
 * more privileged than the new CPL is no longer accessible, so the 286 loads a
 * null selector into it. Conforming code segments are exempt.
 */
static void null_outer_data_segs(lilpc_t *pc, int cpl)
{
	cpu286_t *cpu = &pc->cpu;
	int regs[2] = { SEG_DS, SEG_ES };
	for (int k = 0; k < 2; k++) {
		int s = regs[k];
		if ((cpu->seg[s].sel & 0xFFFC) == 0)
			continue;
		uint8_t a = cpu->seg[s].access;
		int dpl = (a & ACC_DPL) >> ACC_DPL_SHIFT;
		bool conf_code = (a & ACC_S) && (a & ACC_E) && (a & ACC_DC);
		if (!conf_code && dpl < cpl) {
			cpu->seg[s].sel = 0;
			cpu->seg[s].base = 0;
			cpu->seg[s].limit = 0;
			cpu->seg[s].access = 0;
		}
	}
}

/*
 * Far return (RETF). Pops IP and CS; imm is the parameter-byte count to drop
 * from the caller's stack. A same-privilege return reloads CS only. A return to
 * a less privileged level (CS RPL > CPL) also restores SS:SP from the inner
 * stack, adds imm to the restored SP, and nulls now-inaccessible DS/ES. Raises
 * #GP/#NP/#SS. Validates before committing SP so a fault is restartable.
 */
static void far_return(lilpc_t *pc, uint16_t imm)
{
	cpu286_t *cpu = &pc->cpu;
	if (!(cpu->msw & MSW_PE)) {
		uint16_t ip = read_mem16(pc, SEG_SS, cpu->sp);
		uint16_t cs = read_mem16(pc, SEG_SS, cpu->sp + 2);
		set_seg(pc, SEG_CS, cs);
		cpu->sp += 4 + imm;
		cpu->ip = ip;
		return;
	}

	int cpl = cpu->seg[SEG_CS].sel & 3;
	uint16_t ip = read_mem16(pc, SEG_SS, cpu->sp);
	uint16_t cs = read_mem16(pc, SEG_SS, cpu->sp + 2);
	int rpl = cs & 3;
	uint16_t ec = cs & 0xFFFC;

	if (rpl < cpl)
		raise_pm_fault(pc, 13, ec);     /* cannot return to more privilege */
	if ((cs & 0xFFFC) == 0)
		raise_pm_fault(pc, 13, 0);
	uint32_t cbase; uint16_t climit; uint8_t cacc;
	if (read_descriptor(pc, cs, &cbase, &climit, &cacc) != 0)
		raise_pm_fault(pc, 13, ec);
	if (!(cacc & ACC_S) || !(cacc & ACC_E))
		raise_pm_fault(pc, 13, ec);
	int cdpl = (cacc & ACC_DPL) >> ACC_DPL_SHIFT;
	if (cacc & ACC_DC) {
		if (cdpl > rpl)
			raise_pm_fault(pc, 13, ec);
	} else {
		if (cdpl != rpl)
			raise_pm_fault(pc, 13, ec);
	}
	if (!(cacc & ACC_P))
		raise_pm_fault(pc, 11, ec);

	if (rpl == cpl) {
		/* same privilege */
		commit_cs(pc, cs, cbase, climit, cacc);
		cpu->sp += 4 + imm;
		cpu->ip = ip;
		return;
	}

	/* return to a less privileged level: SS:SP sit above IP, CS, and the
	 * imm parameter bytes on the inner stack */
	uint16_t nsp = read_mem16(pc, SEG_SS, cpu->sp + 4 + imm);
	uint16_t nss = read_mem16(pc, SEG_SS, cpu->sp + 6 + imm);
	uint16_t ssec = nss & 0xFFFC;
	if ((nss & 0xFFFC) == 0)
		raise_pm_fault(pc, 13, ssec);
	uint32_t sbase; uint16_t slimit; uint8_t sacc;
	if (read_descriptor(pc, nss, &sbase, &slimit, &sacc) != 0)
		raise_pm_fault(pc, 13, ssec);
	int sdpl = (sacc & ACC_DPL) >> ACC_DPL_SHIFT;
	if (!(sacc & ACC_S) || (sacc & ACC_E) || !(sacc & ACC_WR) ||
	    (nss & 3) != rpl || sdpl != rpl)
		raise_pm_fault(pc, 13, ssec);
	if (!(sacc & ACC_P))
		raise_pm_fault(pc, 12, ssec);

	commit_cs(pc, cs, cbase, climit, cacc);
	cpu->ip = ip;
	cpu->seg[SEG_SS].sel = nss;
	cpu->seg[SEG_SS].base = sbase;
	cpu->seg[SEG_SS].limit = slimit;
	cpu->seg[SEG_SS].access = sacc;
	set_accessed(pc, nss);
	cpu->sp = nsp + imm;
	null_outer_data_segs(pc, rpl);
}

/* Flip the busy bit (type 1 <-> 3) of a TSS descriptor in the GDT. */
static void tss_set_busy(lilpc_t *pc, uint16_t sel, bool busy)
{
	uint32_t da = pc->cpu.gdtr.base + (sel & 0xFFF8);
	uint8_t a = bus_read8(&pc->bus, da + 5);
	if (busy)
		a |= 0x02;
	else
		a &= ~0x02;
	bus_write8(&pc->bus, da + 5, a);
}

/*
 * Load one segment register from the incoming TSS during a task switch. The
 * fault rules differ from an ordinary load: an invalid incoming selector (bad
 * table index, wrong type, or wrong privilege) raises #TS with the selector,
 * not #GP. A not-present segment still raises #NP, except the stack, which
 * raises #SS. cpl is the new task's privilege level, which is the loaded CS
 * RPL, so CS must be loaded first.
 */
static void ts_load_seg(lilpc_t *pc, int seg, uint16_t sel, int cpl)
{
	cpu286_t *cpu = &pc->cpu;
	uint16_t ec = sel & 0xFFFC;
	int rpl = sel & 3;
	uint32_t base; uint16_t limit; uint8_t access;

	if (seg == SEG_CS) {
		if (ec == 0)
			raise_pm_fault(pc, 10, 0);              /* #TS: null CS */
		if (read_descriptor(pc, sel, &base, &limit, &access) != 0)
			raise_pm_fault(pc, 10, ec);
		int dpl = (access & ACC_DPL) >> ACC_DPL_SHIFT;
		if (!(access & ACC_S) || !(access & ACC_E))
			raise_pm_fault(pc, 10, ec);             /* not a code segment */
		if (access & ACC_DC) {
			if (dpl > cpl) raise_pm_fault(pc, 10, ec);
		} else if (dpl != cpl) {
			raise_pm_fault(pc, 10, ec);
		}
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);             /* #NP */
	} else if (seg == SEG_SS) {
		if (ec == 0)
			raise_pm_fault(pc, 10, ec);             /* #TS: null SS */
		if (read_descriptor(pc, sel, &base, &limit, &access) != 0)
			raise_pm_fault(pc, 10, ec);
		int dpl = (access & ACC_DPL) >> ACC_DPL_SHIFT;
		if (!(access & ACC_S) || (access & ACC_E) || !(access & ACC_WR) ||
		    rpl != cpl || dpl != cpl)
			raise_pm_fault(pc, 10, ec);
		if (!(access & ACC_P))
			raise_pm_fault(pc, 12, ec);             /* #SS */
	} else {
		/* DS/ES: a null selector loads a null descriptor (faults on use) */
		if (ec == 0) {
			cpu->seg[seg].sel = sel;
			cpu->seg[seg].base = 0;
			cpu->seg[seg].limit = 0;
			cpu->seg[seg].access = 0;
			return;
		}
		if (read_descriptor(pc, sel, &base, &limit, &access) != 0)
			raise_pm_fault(pc, 10, ec);
		int dpl = (access & ACC_DPL) >> ACC_DPL_SHIFT;
		if (!(access & ACC_S) ||
		    ((access & ACC_E) && !(access & ACC_WR)))
			raise_pm_fault(pc, 10, ec);
		if (!((access & ACC_E) && (access & ACC_DC))) {
			int pl = cpl > rpl ? cpl : rpl;
			if (pl > dpl)
				raise_pm_fault(pc, 10, ec);
		}
		if (!(access & ACC_P))
			raise_pm_fault(pc, 11, ec);             /* #NP */
	}
	cpu->seg[seg].sel = sel;
	cpu->seg[seg].base = base;
	cpu->seg[seg].limit = limit;
	cpu->seg[seg].access = access;
}

/*
 * Hardware task switch. Saves the outgoing registers into the current TSS,
 * loads the incoming task from new_sel's TSS, and points TR at it. kind selects
 * the busy-bit and link handling: a JMP frees the old TSS and takes the new one;
 * a CALL or interrupt keeps the old TSS busy, links it into the new TSS, and
 * sets NT in the new task so its IRET returns here; an IRET task return frees
 * the current TSS and resumes the linked one. Raises #GP/#NP/#TS on a bad TSS.
 */
static void task_switch(lilpc_t *pc, uint16_t new_sel, int kind)
{
	cpu286_t *cpu = &pc->cpu;
	uint16_t ec = new_sel & 0xFFFC;

	/* the new TSS descriptor is always in the GDT */
	if ((new_sel & 0xFFFC) == 0 || (new_sel & 0x04))
		raise_pm_fault(pc, 13, ec);
	uint32_t nbase; uint16_t nlimit; uint8_t nacc;
	if (read_descriptor(pc, new_sel, &nbase, &nlimit, &nacc) != 0)
		raise_pm_fault(pc, 13, ec);
	uint8_t ntype = nacc & 0x1F;
	/* a JMP/CALL/INT enters an available TSS; an IRET resumes a busy one */
	if (kind == TS_IRET) {
		if (ntype != SYS_TSS_BUSY)
			raise_pm_fault(pc, 10, ec);     /* #TS */
	} else if (ntype != SYS_TSS_AVAIL) {
		raise_pm_fault(pc, 13, ec);             /* #GP */
	}
	if (!(nacc & ACC_P))
		raise_pm_fault(pc, 11, ec);             /* #NP */
	if (nlimit < TSS_MIN_LIMIT)
		raise_pm_fault(pc, 10, ec);             /* #TS: TSS too small */

	/* save the outgoing task into the current TSS */
	uint32_t old = cpu->tr.base;
	uint16_t old_sel = cpu->tr.sel;
	bus_write16(&pc->bus, old + TSS_IP, cpu->ip);
	bus_write16(&pc->bus, old + TSS_FLAGS, cpu->flags | FLAGS_ALWAYS_ON);
	bus_write16(&pc->bus, old + TSS_AX, cpu->ax);
	bus_write16(&pc->bus, old + TSS_CX, cpu->cx);
	bus_write16(&pc->bus, old + TSS_DX, cpu->dx);
	bus_write16(&pc->bus, old + TSS_BX, cpu->bx);
	bus_write16(&pc->bus, old + TSS_SP, cpu->sp);
	bus_write16(&pc->bus, old + TSS_BP, cpu->bp);
	bus_write16(&pc->bus, old + TSS_SI, cpu->si);
	bus_write16(&pc->bus, old + TSS_DI, cpu->di);
	bus_write16(&pc->bus, old + TSS_ES, cpu->seg[SEG_ES].sel);
	bus_write16(&pc->bus, old + TSS_CS, cpu->seg[SEG_CS].sel);
	bus_write16(&pc->bus, old + TSS_SS, cpu->seg[SEG_SS].sel);
	bus_write16(&pc->bus, old + TSS_DS, cpu->seg[SEG_DS].sel);

	/* busy-bit and link bookkeeping */
	if (kind == TS_JMP) {
		tss_set_busy(pc, old_sel, false);
		tss_set_busy(pc, new_sel, true);
	} else if (kind == TS_CALL || kind == TS_INT) {
		tss_set_busy(pc, new_sel, true);
		bus_write16(&pc->bus, nbase + TSS_LINK, old_sel);
	} else {        /* TS_IRET */
		tss_set_busy(pc, old_sel, false);
	}

	/* point TR at the new task */
	cpu->tr.sel = new_sel;
	cpu->tr.base = nbase;
	cpu->tr.limit = nlimit;
	cpu->tr.access = (kind == TS_IRET) ? nacc : (uint8_t)(nacc | 0x02);
	cpu->msw |= MSW_TS;

	/* load the incoming registers */
	uint16_t nflags = bus_read16(&pc->bus, nbase + TSS_FLAGS);
	cpu->ip = bus_read16(&pc->bus, nbase + TSS_IP);
	cpu->ax = bus_read16(&pc->bus, nbase + TSS_AX);
	cpu->cx = bus_read16(&pc->bus, nbase + TSS_CX);
	cpu->dx = bus_read16(&pc->bus, nbase + TSS_DX);
	cpu->bx = bus_read16(&pc->bus, nbase + TSS_BX);
	cpu->sp = bus_read16(&pc->bus, nbase + TSS_SP);
	cpu->bp = bus_read16(&pc->bus, nbase + TSS_BP);
	cpu->si = bus_read16(&pc->bus, nbase + TSS_SI);
	cpu->di = bus_read16(&pc->bus, nbase + TSS_DI);
	/* The incoming task's FLAGS image is restored whole, IOPL and NT
	 * included; a task switch is not bound by the POPF privilege rules. */
	cpu->flags = ((nflags & 0x7FD5) | FLAGS_ALWAYS_ON) & 0x7FFF;
	if (kind == TS_CALL || kind == TS_INT)
		cpu->flags |= FLAG_NT;  /* the new task's IRET returns to us */

	/* load the LDT selected by the new TSS */
	uint16_t ldt_sel = bus_read16(&pc->bus, nbase + TSS_LDT);
	cpu->ldtr.sel = ldt_sel;
	if (ldt_sel & 0xFFFC) {
		uint32_t lb; uint16_t ll; uint8_t la;
		if (read_descriptor(pc, ldt_sel, &lb, &ll, &la) != 0 ||
		    (la & 0x1F) != SYS_LDT)
			raise_pm_fault(pc, 10, ldt_sel & 0xFFFC);  /* #TS */
		cpu->ldtr.base = lb;
		cpu->ldtr.limit = ll;
		cpu->ldtr.access = la;
	} else {
		cpu->ldtr.base = 0;
		cpu->ldtr.limit = 0;
	}

	/*
	 * Load and validate the incoming segment registers. The new CS RPL is
	 * the task's privilege level, so CS is loaded first and SS/DS/ES are
	 * checked against it. An invalid selector raises #TS, a not-present one
	 * #NP (or #SS for the stack); see ts_load_seg.
	 */
	int ncpl = bus_read16(&pc->bus, nbase + TSS_CS) & 3;
	ts_load_seg(pc, SEG_CS, bus_read16(&pc->bus, nbase + TSS_CS), ncpl);
	ts_load_seg(pc, SEG_SS, bus_read16(&pc->bus, nbase + TSS_SS), ncpl);
	ts_load_seg(pc, SEG_DS, bus_read16(&pc->bus, nbase + TSS_DS), ncpl);
	ts_load_seg(pc, SEG_ES, bus_read16(&pc->bus, nbase + TSS_ES), ncpl);

	cpu->halted = false;
}

/* ================================================================
 * Interrupt dispatch
 * ================================================================ */
void cpu286_interrupt(lilpc_t *pc, int num)
{
	cpu286_t *cpu = &pc->cpu;
	/* consume any pending fault error code so it cannot leak to a later one */
	int err = g_fault_err;
	g_fault_err = -1;
	/* consume the software-interrupt flag: it gates the DPL check below */
	bool soft = g_soft_int;
	g_soft_int = false;

	if (cpu->msw & MSW_PE) {
		/*
		 * Protected-mode interrupt through the IDT. Each 286 gate is 8
		 * bytes: offset, selector, then an access byte. Interrupt and trap
		 * gates push FLAGS, CS, and IP on the current stack (no privilege
		 * change at CPL 0, which is where POST runs). An interrupt gate
		 * clears IF; a trap gate leaves it.
		 */
		if ((uint32_t)num * 8 + 7 > cpu->idtr.limit) {
			/*
			 * No gate for this vector. The 286 cannot deliver the fault
			 * that follows either (same IDT), so it escalates to a
			 * triple fault and resets. BIOSes use this on purpose to
			 * leave protected mode: they set the CMOS shutdown byte,
			 * shrink the IDT to nothing, and raise an interrupt. After
			 * the reset the POST entry reads the shutdown byte and
			 * resumes in real mode, exactly like the 8042 pulse path.
			 */
			cpu286_reset(cpu);
			return;
		}
		uint32_t ga = cpu->idtr.base + (uint32_t)num * 8;
		uint16_t off = bus_read16(&pc->bus, ga);
		uint16_t sel = bus_read16(&pc->bus, ga + 2);
		uint8_t gate = bus_read8(&pc->bus, ga + 5);

		/*
		 * A software interrupt (INT n, INT3, INTO) may use a gate only if
		 * the gate's DPL is at least the current privilege level. Otherwise
		 * it raises #GP with the gate selector error code (vector * 8, with
		 * the IDT bit set). Hardware interrupts and processor exceptions
		 * skip this test.
		 */
		if (soft && cpu_cpl(cpu) > ((gate >> 5) & 3))
			raise_pm_fault(pc, 13, (uint16_t)(num * 8 + 2));

		if ((gate & 0x0F) == SYS_TASK_GATE) {
			/*
			 * Task gate: switch to the task named by the gate selector.
			 * The offset is unused. A fault that carries an error code
			 * pushes it on the new task's stack after the switch.
			 */
			task_switch(pc, sel, TS_INT);
			if (err >= 0)
				push16(pc, (uint16_t)err);
			return;
		}

		/*
		 * Interrupt or trap gate. The target must be a present code segment
		 * whose DPL does not exceed the current level: a conforming target,
		 * or a non-conforming one at the same level, is entered at CPL; a
		 * non-conforming target at a higher privilege (DPL < CPL) switches to
		 * that level's stack from the TSS, pushing the caller's SS:SP ahead
		 * of the FLAGS/CS/IP frame. These checks run before the stack is
		 * touched so the fault is restartable.
		 */
		int cpl = cpu->seg[SEG_CS].sel & 3;
		uint32_t tbase; uint16_t tlimit; uint8_t tacc;
		uint16_t tsec = sel & 0xFFFC;
		if (read_descriptor(pc, sel, &tbase, &tlimit, &tacc) != 0 ||
		    !(tacc & ACC_S) || !(tacc & ACC_E))
			raise_pm_fault(pc, 13, tsec);
		int tdpl = (tacc & ACC_DPL) >> ACC_DPL_SHIFT;
		if (tdpl > cpl)
			raise_pm_fault(pc, 13, tsec);   /* cannot lower privilege */
		if (!(tacc & ACC_P))
			raise_pm_fault(pc, 11, tsec);   /* #NP: target not present */
		bool priv_change = !(tacc & ACC_DC) && tdpl < cpl;

		if (priv_change) {
			uint16_t old_ss = cpu->seg[SEG_SS].sel;
			uint16_t old_sp = cpu->sp;
			uint32_t tss = cpu->tr.base;
			uint16_t nsp = bus_read16(&pc->bus, tss + 2 + tdpl * 4);
			uint16_t nss = bus_read16(&pc->bus, tss + 4 + tdpl * 4);
			uint32_t sb; uint16_t sl; uint8_t sa;
			if (read_descriptor(pc, nss, &sb, &sl, &sa) == 0) {
				cpu->seg[SEG_SS].sel = nss;
				cpu->seg[SEG_SS].base = sb;
				cpu->seg[SEG_SS].limit = sl;
				cpu->seg[SEG_SS].access = sa;
				set_accessed(pc, nss);
				cpu->sp = nsp;
			}
			push16(pc, old_ss);
			push16(pc, old_sp);
		}

		push16(pc, cpu->flags | FLAGS_ALWAYS_ON);
		push16(pc, cpu->seg[SEG_CS].sel);
		push16(pc, cpu->ip);
		/* a fault with a selector error code pushes it on top of the frame */
		if (err >= 0)
			push16(pc, (uint16_t)err);

		cpu->flags &= ~(FLAG_TF | FLAG_NT);
		if ((gate & 0x0F) == 0x06)	/* interrupt gate */
			cpu->flags &= ~FLAG_IF;

		int ncpl = priv_change ? tdpl : cpl;
		cpu->seg[SEG_CS].sel = (sel & 0xFFFC) | ncpl;
		cpu->seg[SEG_CS].base = tbase;
		cpu->seg[SEG_CS].limit = tlimit;
		cpu->seg[SEG_CS].access = tacc;
		set_accessed(pc, sel);
		cpu->ip = off;
		cpu->halted = false;
		return;
	}

	/* Real mode: read vector from IVT at 0000:(num*4) */
	uint16_t off = bus_read16(&pc->bus, num * 4);
	uint16_t seg = bus_read16(&pc->bus, num * 4 + 2);

	push16(pc, cpu->flags | FLAGS_ALWAYS_ON);
	push16(pc, cpu->seg[SEG_CS].sel);
	push16(pc, cpu->ip);

	cpu->flags &= ~(FLAG_IF | FLAG_TF);
	cpu->ip = off;
	set_seg(pc, SEG_CS, seg);
	cpu->halted = false;
}

/*
 * Raise a fault, as distinct from a trap or a software INT. The 286 pushes the
 * address of the faulting instruction so a handler can inspect or restart it,
 * where a trap pushes the following instruction. prev_ip holds the start of the
 * instruction now executing (saved in cpu286_step), so restore IP to it before
 * vectoring. CS does not change within an instruction, so it needs no restore.
 */
static void cpu286_fault(lilpc_t *pc, int num)
{
	pc->cpu.ip = pc->cpu.prev_ip;
	cpu286_interrupt(pc, num);
}

/* ================================================================
 * CPU init / reset
 * ================================================================ */
void cpu286_init(cpu286_t *cpu)
{
	memset(cpu, 0, sizeof(*cpu));
	cpu286_reset(cpu);
}

void cpu286_reset(cpu286_t *cpu)
{
	cpu->ax = cpu->bx = cpu->cx = cpu->dx = 0;
	cpu->sp = cpu->bp = cpu->si = cpu->di = 0;
	cpu->flags = FLAGS_ALWAYS_ON;
	cpu->msw = 0xFFF0; /* 286 reset value */
	cpu->ip = 0x0000;

	/* CS = F000h, base = FF0000h on 286 (but wraps to F0000h with A20 off) */
	/* For XT with 20-bit bus, CS:IP = FFFF:0000 = physical FFFF0h */
	cpu->seg[SEG_CS].sel = 0xFFFF;
	cpu->seg[SEG_CS].base = 0xFFFF0; /* real mode: sel << 4 */

	/* Wait, 286 reset sets CS base to FF0000h (24-bit).
	 * But with A20 disabled, physical FFFF0 maps to the ROM.
	 * The first instruction at FFFF:0000 is typically JMP F000:xxxx.
	 * Let's use the standard real-mode calculation. */
	cpu->seg[SEG_CS].base = 0xFFFF << 4; /* = 0xFFFF0 */
	cpu->seg[SEG_CS].limit = 0xFFFF;
	cpu->seg[SEG_CS].access = 0x93;

	cpu->seg[SEG_DS].sel = 0;
	cpu->seg[SEG_DS].base = 0;
	cpu->seg[SEG_DS].limit = 0xFFFF;
	cpu->seg[SEG_ES] = cpu->seg[SEG_DS];
	cpu->seg[SEG_SS] = cpu->seg[SEG_DS];

	cpu->idtr.base = 0;
	cpu->idtr.limit = 0x3FF; /* real mode IVT: 256 entries × 4 bytes */

	cpu->halted = false;
	cpu->irq_pending = false;
	cpu->seg_override = SEG_NONE;
	cpu->rep_mode = 0;
	cpu->trap_after = 0;
}

/* ================================================================
 * LOADALL (undocumented 286: opcode 0F 05)
 * Loads entire CPU state from memory at physical address 800h-866h
 * ================================================================ */
static int do_loadall(lilpc_t *pc)
{
	cpu286_t *cpu = &pc->cpu;
	bus_t *bus = &pc->bus;

	/* Memory layout at 800h (102 bytes), per the undocumented iAPX 286 test
	 * instruction spec. Note the reserved gaps at 800-805 and 808-815: the
	 * register block starts at TR (816h), NOT right after MSW.
	 * 806: MSW                816: TR
	 * 818: FLAGS              81A: IP
	 * 81C: LDT                81E: DS (sel)
	 * 820: SS (sel)           822: CS (sel)
	 * 824: ES (sel)           826: DI
	 * 828: SI                 82A: BP
	 * 82C: SP                 82E: BX
	 * 830: DX                 832: CX
	 * 834: AX
	 * 836: ES descriptor (base24, access8, limit16) = 6 bytes
	 * 83C: CS descriptor      842: SS descriptor
	 * 848: DS descriptor      84E: GDTR (base24, 0, limit16)
	 * 854: LDT descriptor     85A: IDTR
	 * 860: TSS descriptor
	 */
	cpu->msw = bus_read16(bus, 0x806);
	cpu->tr.sel = bus_read16(bus, 0x816);
	cpu->flags = bus_read16(bus, 0x818) | FLAGS_ALWAYS_ON;
	cpu->ip = bus_read16(bus, 0x81A);
	cpu->ldtr.sel = bus_read16(bus, 0x81C);
	cpu->seg[SEG_DS].sel = bus_read16(bus, 0x81E);
	cpu->seg[SEG_SS].sel = bus_read16(bus, 0x820);
	cpu->seg[SEG_CS].sel = bus_read16(bus, 0x822);
	cpu->seg[SEG_ES].sel = bus_read16(bus, 0x824);
	cpu->di = bus_read16(bus, 0x826);
	cpu->si = bus_read16(bus, 0x828);
	cpu->bp = bus_read16(bus, 0x82A);
	cpu->sp = bus_read16(bus, 0x82C);
	cpu->bx = bus_read16(bus, 0x82E);
	cpu->dx = bus_read16(bus, 0x830);
	cpu->cx = bus_read16(bus, 0x832);
	cpu->ax = bus_read16(bus, 0x834);

	/* Descriptor caches are 6 bytes: base24 (bytes 0-2), access8 (byte 3),
	 * limit16 (bytes 4-5). */
	/* ES descriptor at 836h */
	cpu->seg[SEG_ES].base = bus_read16(bus, 0x836) |
		((uint32_t)bus_read8(bus, 0x838) << 16);
	cpu->seg[SEG_ES].access = bus_read8(bus, 0x839);
	cpu->seg[SEG_ES].limit = bus_read16(bus, 0x83A);

	/* CS descriptor at 83Ch */
	cpu->seg[SEG_CS].base = bus_read16(bus, 0x83C) |
		((uint32_t)bus_read8(bus, 0x83E) << 16);
	cpu->seg[SEG_CS].access = bus_read8(bus, 0x83F);
	cpu->seg[SEG_CS].limit = bus_read16(bus, 0x840);

	/* SS descriptor at 842h */
	cpu->seg[SEG_SS].base = bus_read16(bus, 0x842) |
		((uint32_t)bus_read8(bus, 0x844) << 16);
	cpu->seg[SEG_SS].access = bus_read8(bus, 0x845);
	cpu->seg[SEG_SS].limit = bus_read16(bus, 0x846);

	/* DS descriptor at 848h */
	cpu->seg[SEG_DS].base = bus_read16(bus, 0x848) |
		((uint32_t)bus_read8(bus, 0x84A) << 16);
	cpu->seg[SEG_DS].access = bus_read8(bus, 0x84B);
	cpu->seg[SEG_DS].limit = bus_read16(bus, 0x84C);

	/* GDTR at 84Eh: base24 (bytes 0-2), byte 3 zero, limit16 (bytes 4-5) */
	cpu->gdtr.base = bus_read16(bus, 0x84E) |
		((uint32_t)bus_read8(bus, 0x850) << 16);
	cpu->gdtr.limit = bus_read16(bus, 0x852);

	/* LDT descriptor at 854h */
	cpu->ldtr.base = bus_read16(bus, 0x854) |
		((uint32_t)bus_read8(bus, 0x856) << 16);
	cpu->ldtr.access = bus_read8(bus, 0x857);
	cpu->ldtr.limit = bus_read16(bus, 0x858);

	/* IDTR at 85Ah */
	cpu->idtr.base = bus_read16(bus, 0x85A) |
		((uint32_t)bus_read8(bus, 0x85C) << 16);
	cpu->idtr.limit = bus_read16(bus, 0x85E);

	/* TSS descriptor at 860h */
	cpu->tr.base = bus_read16(bus, 0x860) |
		((uint32_t)bus_read8(bus, 0x862) << 16);
	cpu->tr.access = bus_read8(bus, 0x863);
	cpu->tr.limit = bus_read16(bus, 0x864);

	cpu->halted = false;
	return 195; /* approximate cycle count */
}

/* ================================================================
 * 0F prefix handler (286 extended instructions)
 * ================================================================ */
static int handle_0f(lilpc_t *pc)
{
	cpu286_t *cpu = &pc->cpu;
	uint8_t op2 = fetch_u8(pc);

	switch (op2) {
	case 0x00: { /* Group 6: SLDT/STR/LLDT/LTR/VERR/VERW */
		modrm_t m = decode_modrm(pc);
		switch (m.reg) {
		case 0: /* SLDT */
			write_rm16(pc, &m, cpu->ldtr.sel);
			return m.is_mem ? 3 : 2;
		case 1: /* STR */
			write_rm16(pc, &m, cpu->tr.sel);
			return m.is_mem ? 3 : 2;
		case 2: { /* LLDT */
			uint16_t sel = read_rm16(pc, &m);
			cpu->ldtr.sel = sel;
			uint32_t base; uint16_t limit; uint8_t access;
			if ((sel & 0xFFFC) &&
			    read_descriptor(pc, sel, &base, &limit, &access) == 0) {
				cpu->ldtr.base = base;
				cpu->ldtr.limit = limit;
				cpu->ldtr.access = access;
			} else {
				cpu->ldtr.base = 0;
				cpu->ldtr.limit = 0;
			}
			return 17;
		}
		case 3: { /* LTR */
			uint16_t sel = read_rm16(pc, &m);
			uint16_t ec = sel & 0xFFFC;
			uint32_t base; uint16_t limit; uint8_t access;
			/* The selector must name a present, available 286 TSS in the
			 * GDT. A null selector, a selector in the LDT, a non-TSS type,
			 * or an already-busy TSS all raise #GP with the selector. */
			if (ec == 0 || (sel & 0x04) ||
			    read_descriptor(pc, sel, &base, &limit, &access) != 0)
				raise_pm_fault(pc, 13, ec);
			if ((access & ACC_S) || (access & 0x0F) != SYS_TSS_AVAIL)
				raise_pm_fault(pc, 13, ec);
			if (!(access & ACC_P))
				raise_pm_fault(pc, 11, ec);     /* #NP */
			/* loading the task register marks the TSS busy */
			tss_set_busy(pc, sel, true);
			cpu->tr.sel = sel;
			cpu->tr.base = base;
			cpu->tr.limit = limit;
			cpu->tr.access = access | 0x02;
			return 17;
		}
		case 4: /* VERR */
		case 5: { /* VERW */
			uint16_t sel = read_rm16(pc, &m);
			bool ok = false;
			if (cpu->msw & MSW_PE) {
				uint32_t base; uint16_t limit; uint8_t acc;
				if ((sel & 0xFFFC) &&
				    read_descriptor(pc, sel, &base, &limit,
						    &acc) == 0 &&
				    (acc & ACC_S) && (acc & ACC_P) &&
				    sel_priv_ok(cpu, sel, acc)) {
					if (m.reg == 4)  /* VERR: readable */
						ok = !(acc & ACC_E) ||
						     (acc & ACC_WR);
					else             /* VERW: writable data */
						ok = !(acc & ACC_E) &&
						     (acc & ACC_WR);
				}
			}
			if (ok)
				cpu->flags |= FLAG_ZF;
			else
				cpu->flags &= ~FLAG_ZF;
			return 14;
		}
		}
		break;
	}
	case 0x01: { /* Group 7: SGDT/SIDT/LGDT/LIDT/SMSW/LMSW */
		modrm_t m = decode_modrm(pc);
		switch (m.reg) {
		case 0: /* SGDT */
			write_mem16(pc, m.seg, m.ea, cpu->gdtr.limit);
			write_mem16(pc, m.seg, m.ea + 2, (uint16_t)cpu->gdtr.base);
			write_mem8(pc, m.seg, m.ea + 4, (uint8_t)(cpu->gdtr.base >> 16));
			write_mem8(pc, m.seg, m.ea + 5, 0xFF); /* 286: high byte = FFh */
			return 11;
		case 1: /* SIDT */
			write_mem16(pc, m.seg, m.ea, cpu->idtr.limit);
			write_mem16(pc, m.seg, m.ea + 2, (uint16_t)cpu->idtr.base);
			write_mem8(pc, m.seg, m.ea + 4, (uint8_t)(cpu->idtr.base >> 16));
			write_mem8(pc, m.seg, m.ea + 5, 0xFF);
			return 11;
		case 2: /* LGDT */
			cpu->gdtr.limit = read_mem16(pc, m.seg, m.ea);
			cpu->gdtr.base = read_mem16(pc, m.seg, m.ea + 2) |
				((uint32_t)read_mem8(pc, m.seg, m.ea + 4) << 16);
			return 11;
		case 3: /* LIDT */
			cpu->idtr.limit = read_mem16(pc, m.seg, m.ea);
			cpu->idtr.base = read_mem16(pc, m.seg, m.ea + 2) |
				((uint32_t)read_mem8(pc, m.seg, m.ea + 4) << 16);
			return 11;
		case 4: /* SMSW */
			write_rm16(pc, &m, cpu->msw);
			return m.is_mem ? 3 : 2;
		case 6: { /* LMSW */
			/* LMSW writes the low 4 bits (PE, MP, EM, TS) but can
			 * only set PE, never clear it: once in protected mode
			 * the machine leaves it only through RESET. */
			uint16_t old_pe = cpu->msw & MSW_PE;
			cpu->msw = (cpu->msw & 0xFFF0) |
				(read_rm16(pc, &m) & 0x000F) | old_pe;
			return 3;
		}
		}
		break;
	}
	case 0x02: { /* LAR r16, r/m16 */
		modrm_t m = decode_modrm(pc);
		uint16_t sel = read_rm16(pc, &m);
		bool ok = false;
		if (cpu->msw & MSW_PE) {
			uint32_t base; uint16_t limit; uint8_t acc;
			if ((sel & 0xFFFC) &&
			    read_descriptor(pc, sel, &base, &limit, &acc) == 0 &&
			    lar_type_ok(acc) && sel_priv_ok(cpu, sel, acc)) {
				/* access rights in the high byte, low byte zero */
				set_reg16(cpu, m.reg, (uint16_t)acc << 8);
				ok = true;
			}
		}
		if (ok)
			cpu->flags |= FLAG_ZF;
		else
			cpu->flags &= ~FLAG_ZF;
		return 14;
	}
	case 0x03: { /* LSL r16, r/m16 */
		modrm_t m = decode_modrm(pc);
		uint16_t sel = read_rm16(pc, &m);
		bool ok = false;
		if (cpu->msw & MSW_PE) {
			uint32_t base; uint16_t limit; uint8_t acc;
			if ((sel & 0xFFFC) &&
			    read_descriptor(pc, sel, &base, &limit, &acc) == 0 &&
			    lsl_type_ok(acc) && sel_priv_ok(cpu, sel, acc)) {
				set_reg16(cpu, m.reg, limit);
				ok = true;
			}
		}
		if (ok)
			cpu->flags |= FLAG_ZF;
		else
			cpu->flags &= ~FLAG_ZF;
		return 14;
	}
	case 0x05: /* LOADALL (undocumented 286) */
		return do_loadall(pc);
	case 0x06: /* CLTS */
		cpu->msw &= ~MSW_TS;
		return 2;
	case 0x18: case 0x19: case 0x1A: case 0x1B:
	case 0x1C: case 0x1D: case 0x1E: case 0x1F:
		/* PREFETCH/NOP - hint instructions, consume ModR/M and ignore */
		decode_modrm(pc);
		return 3;
	default:
		/* An undefined two-byte (0Fh) opcode raises #UD on the 286. */
		if (pc->debug & DBG_CPU)
			fprintf(stderr, "lilpc: #UD 0F %02Xh at %04X:%04X\n",
				op2, cpu->seg[SEG_CS].sel, cpu->ip - 2);
		cpu286_fault(pc, 6);
		return 3;
	} /* switch */
	return 3;
}

/* ================================================================
 * Main instruction decode and execute
 *
 * Returns cycle count for the instruction.
 * ================================================================ */
int cpu286_step(lilpc_t *pc)
{
	cpu286_t *cpu = &pc->cpu;
	/* volatile: live across the setjmp used for restartable faults */
	volatile int cycles = 0;

	/* Remember where this instruction starts. A fault (divide error, BOUND,
	 * #NM, invalid opcode, a segment-limit violation) restores IP to this
	 * point before vectoring, so the pushed return address is the faulting
	 * (or, for a hardware interrupt, the interrupted) instruction's own. */
	cpu->prev_ip = cpu->ip;
	cpu->prev_cs = cpu->seg[SEG_CS].sel;

	/*
	 * Arm faults before anything that can raise one, the pending-interrupt
	 * delivery below included. A faulting access unwinds here with longjmp,
	 * and IP is restored to the start of this instruction before vectoring.
	 * Delivering the interrupt inside this armed window is what keeps a fault
	 * during that delivery on this live frame instead of the previous step's
	 * frame, which has already returned. Each instruction stays restartable by
	 * committing the registers that address memory (a string op's SI/DI and
	 * its REP count) only after the access that uses them succeeds, so a fault
	 * leaves no half-updated state for the restart to trip over.
	 */
	if (setjmp(g_fault_env)) {
		g_fault_armed = false;
		cpu->ip = cpu->prev_ip;
		cpu286_interrupt(pc, g_fault_vec);
		cpu->cycles += 23;
		return 23;
	}
	g_fault_armed = true;

	/* Pending hardware interrupt (delivered here so it also wakes HLT). */
	if (cpu->irq_pending && (cpu->flags & FLAG_IF)) {
		int vec = pic_acknowledge(pc);
		if (vec >= 0) {
			cpu286_interrupt(pc, vec);
			cpu->irq_pending = false;
			cycles += 23;
		}
	}

	if (cpu->halted) {
		g_fault_armed = false;
		cycles = cycles ? cycles : 1;
		cpu->cycles += cycles;
		return cycles;
	}

	/* instruction trace */
	if (pc->debug & DBG_CPU) {
		uint32_t phys = (uint32_t)cpu->seg[SEG_CS].base + cpu->ip;
		fprintf(stderr, "%04X:%04X [%05X] %02X %02X %02X  "
			"AX=%04X BX=%04X CX=%04X DX=%04X "
			"SP=%04X BP=%04X SI=%04X DI=%04X "
			"F=%04X\n",
			cpu->seg[SEG_CS].sel, cpu->ip, phys,
			bus_read8(&pc->bus, phys),
			bus_read8(&pc->bus, phys + 1),
			bus_read8(&pc->bus, phys + 2),
			cpu->ax, cpu->bx, cpu->cx, cpu->dx,
			cpu->sp, cpu->bp, cpu->si, cpu->di,
			cpu->flags);
	}


	/* consume prefixes */
	cpu->seg_override = SEG_NONE;
	cpu->rep_mode = 0;
	for (;;) {
		uint8_t p = bus_read8(&pc->bus,
			(uint32_t)cpu->seg[SEG_CS].base + cpu->ip);
		switch (p) {
		case 0x26: cpu->seg_override = SEG_ES; cpu->ip++; cycles += 2; continue;
		case 0x2E: cpu->seg_override = SEG_CS; cpu->ip++; cycles += 2; continue;
		case 0x36: cpu->seg_override = SEG_SS; cpu->ip++; cycles += 2; continue;
		case 0x3E: cpu->seg_override = SEG_DS; cpu->ip++; cycles += 2; continue;
		case 0xF0: /* LOCK */ cpu->ip++; cycles += 2; continue;
		case 0xF2: cpu->rep_mode = 2; cpu->ip++; cycles += 2; continue;
		case 0xF3: cpu->rep_mode = 1; cpu->ip++; cycles += 2; continue;
		}
		break;
	}

	uint8_t op = fetch_u8(pc);

	/* -------- ALU block: opcodes 00-3D (excluding x6, x7, 0F) -------- */
	if (op < 0x40 && (op & 6) != 6 && op != 0x0F) {
		int alu_op = (op >> 3) & 7;
		int form = op & 7;
		switch (form) {
		case 0: { /* ALU r/m8, r8 */
			modrm_t m = decode_modrm(pc);
			uint8_t a = read_rm8(pc, &m);
			uint8_t b = get_reg8(cpu, m.reg);
			uint8_t r = alu8(cpu, alu_op, a, b);
			if (alu_op != 7) write_rm8(pc, &m, r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 1: { /* ALU r/m16, r16 */
			modrm_t m = decode_modrm(pc);
			uint16_t a = read_rm16(pc, &m);
			uint16_t b = get_reg16(cpu, m.reg);
			uint16_t r = alu16(cpu, alu_op, a, b);
			if (alu_op != 7) write_rm16(pc, &m, r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 2: { /* ALU r8, r/m8 */
			modrm_t m = decode_modrm(pc);
			uint8_t a = get_reg8(cpu, m.reg);
			uint8_t b = read_rm8(pc, &m);
			uint8_t r = alu8(cpu, alu_op, a, b);
			if (alu_op != 7) set_reg8(cpu, m.reg, r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 3: { /* ALU r16, r/m16 */
			modrm_t m = decode_modrm(pc);
			uint16_t a = get_reg16(cpu, m.reg);
			uint16_t b = read_rm16(pc, &m);
			uint16_t r = alu16(cpu, alu_op, a, b);
			if (alu_op != 7) set_reg16(cpu, m.reg, r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 4: { /* ALU AL, imm8 */
			uint8_t imm = fetch_u8(pc);
			uint8_t r = alu8(cpu, alu_op, cpu->al, imm);
			if (alu_op != 7) cpu->al = r;
			cycles += 3;
			break;
		}
		case 5: { /* ALU AX, imm16 */
			uint16_t imm = fetch_u16(pc);
			uint16_t r = alu16(cpu, alu_op, cpu->ax, imm);
			if (alu_op != 7) cpu->ax = r;
			cycles += 3;
			break;
		}
		}
		goto done;
	}

	switch (op) {

	/* -------- segment push/pop -------- */
	case 0x06: push16(pc, cpu->seg[SEG_ES].sel); cycles += 3; break;
	case 0x07:
		load_seg_checked(pc, SEG_ES, pop16(pc));
		cycles += 5;
		break;
	case 0x0E: push16(pc, cpu->seg[SEG_CS].sel); cycles += 3; break;
	case 0x0F: cycles += handle_0f(pc); break; /* 286 extended */
	case 0x16: push16(pc, cpu->seg[SEG_SS].sel); cycles += 3; break;
	case 0x17:
		load_seg_checked(pc, SEG_SS, pop16(pc));
		cycles += 5;
		break;
	case 0x1E: push16(pc, cpu->seg[SEG_DS].sel); cycles += 3; break;
	case 0x1F:
		load_seg_checked(pc, SEG_DS, pop16(pc));
		cycles += 5;
		break;

	/* -------- DAA/DAS/AAA/AAS -------- */
	case 0x27: { /* DAA */
		uint8_t old_al = cpu->al;
		int old_cf = cpu->flags & FLAG_CF;
		cpu->flags &= ~FLAG_CF;
		if ((cpu->al & 0x0F) > 9 || (cpu->flags & FLAG_AF)) {
			cpu->al += 6;
			cpu->flags |= FLAG_AF;
			if (old_cf || cpu->al < old_al)
				cpu->flags |= FLAG_CF;
		} else {
			cpu->flags &= ~FLAG_AF;
		}
		if (old_al > 0x99 || old_cf) {
			cpu->al += 0x60;
			cpu->flags |= FLAG_CF;
		}
		/* OF is the signed overflow of the correction add (positive -> negative) */
		cpu->flags &= ~FLAG_OF;
		if (!(old_al & 0x80) && (cpu->al & 0x80))
			cpu->flags |= FLAG_OF;
		set_szp8(cpu, cpu->al);
		cycles += 3;
		break;
	}
	case 0x2F: { /* DAS */
		uint8_t old_al = cpu->al;
		int old_cf = cpu->flags & FLAG_CF;
		cpu->flags &= ~FLAG_CF;
		if ((cpu->al & 0x0F) > 9 || (cpu->flags & FLAG_AF)) {
			cpu->al -= 6;
			cpu->flags |= FLAG_AF;
			if (old_cf || cpu->al > old_al)
				cpu->flags |= FLAG_CF;
		} else {
			cpu->flags &= ~FLAG_AF;
		}
		if (old_al > 0x99 || old_cf) {
			cpu->al -= 0x60;
			cpu->flags |= FLAG_CF;
		}
		/* OF is the signed overflow of the correction subtract (negative -> positive) */
		cpu->flags &= ~FLAG_OF;
		if ((old_al & 0x80) && !(cpu->al & 0x80))
			cpu->flags |= FLAG_OF;
		set_szp8(cpu, cpu->al);
		cycles += 3;
		break;
	}
	case 0x37: { /* AAA */
		uint8_t old = cpu->al;
		cpu->flags &= ~FLAG_OF;
		if ((cpu->al & 0x0F) > 9 || (cpu->flags & FLAG_AF)) {
			/* AX += 0x106 so the carry out of AL+6 reaches AH */
			cpu->ax += 0x106;
			cpu->flags |= (FLAG_AF | FLAG_CF);
			/* OF is the signed overflow of the AL+6 add */
			if (!(old & 0x80) && (cpu->al & 0x80))
				cpu->flags |= FLAG_OF;
		} else {
			cpu->flags &= ~(FLAG_AF | FLAG_CF);
		}
		/* SF/ZF/PF come from AL before the nibble mask */
		set_szp8(cpu, cpu->al);
		cpu->al &= 0x0F;
		cycles += 3;
		break;
	}
	case 0x3F: { /* AAS */
		uint8_t old = cpu->al;
		cpu->flags &= ~FLAG_OF;
		if ((cpu->al & 0x0F) > 9 || (cpu->flags & FLAG_AF)) {
			/* AX -= 0x106 so the borrow out of AL-6 reaches AH */
			cpu->ax -= 0x106;
			cpu->flags |= (FLAG_AF | FLAG_CF);
			/* OF is the signed overflow of the AL-6 subtract */
			if ((old & 0x80) && !(cpu->al & 0x80))
				cpu->flags |= FLAG_OF;
		} else {
			cpu->flags &= ~(FLAG_AF | FLAG_CF);
		}
		/* SF/ZF/PF come from AL before the nibble mask */
		set_szp8(cpu, cpu->al);
		cpu->al &= 0x0F;
		cycles += 3;
		break;
	}

	/* -------- INC/DEC reg16 -------- */
	case 0x40: case 0x41: case 0x42: case 0x43:
	case 0x44: case 0x45: case 0x46: case 0x47: {
		int idx = op & 7;
		uint16_t v = get_reg16(cpu, idx);
		uint32_t r = (uint32_t)v + 1;
		/* INC doesn't affect CF */
		uint16_t save_cf = cpu->flags & FLAG_CF;
		flags_add16(cpu, v, 1, r);
		cpu->flags = (cpu->flags & ~FLAG_CF) | save_cf;
		set_reg16(cpu, idx, (uint16_t)r);
		cycles += 2;
		break;
	}
	case 0x48: case 0x49: case 0x4A: case 0x4B:
	case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
		int idx = op & 7;
		uint16_t v = get_reg16(cpu, idx);
		uint32_t r = (uint32_t)v - 1;
		uint16_t save_cf = cpu->flags & FLAG_CF;
		flags_sub16(cpu, v, 1, r);
		cpu->flags = (cpu->flags & ~FLAG_CF) | save_cf;
		set_reg16(cpu, idx, (uint16_t)r);
		cycles += 2;
		break;
	}

	/* -------- PUSH/POP reg16 -------- */
	case 0x50: case 0x51: case 0x52: case 0x53:
	case 0x54: case 0x55: case 0x56: case 0x57:
		push16(pc, get_reg16(cpu, op & 7));
		cycles += 3;
		break;
	case 0x58: case 0x59: case 0x5A: case 0x5B:
	case 0x5C: case 0x5D: case 0x5E: case 0x5F:
		set_reg16(cpu, op & 7, pop16(pc));
		cycles += 5;
		break;

	/* -------- 286: PUSHA/POPA -------- */
	case 0x60: { /* PUSHA */
		/* A stack fault part way through restores SP to its entry value
		 * before the fault vectors; the words already pushed stay. */
		uint16_t old_sp = cpu->sp;
		jmp_buf outer;
		memcpy(outer, g_fault_env, sizeof(outer));
		if (setjmp(g_fault_env)) {
			memcpy(g_fault_env, outer, sizeof(outer));
			cpu->sp = old_sp;
			longjmp(g_fault_env, 1);
		}
		push16(pc, cpu->ax);
		push16(pc, cpu->cx);
		push16(pc, cpu->dx);
		push16(pc, cpu->bx);
		push16(pc, old_sp);
		push16(pc, cpu->bp);
		push16(pc, cpu->si);
		push16(pc, cpu->di);
		memcpy(g_fault_env, outer, sizeof(outer));
		cycles += 19;
		break;
	}
	case 0x61: { /* POPA */
		/* A fault part way through restores every register POPA touches,
		 * SP included, so the instruction can restart cleanly. */
		uint16_t s_ax = cpu->ax, s_bx = cpu->bx, s_cx = cpu->cx;
		uint16_t s_dx = cpu->dx, s_sp = cpu->sp, s_bp = cpu->bp;
		uint16_t s_si = cpu->si, s_di = cpu->di;
		jmp_buf outer;
		memcpy(outer, g_fault_env, sizeof(outer));
		if (setjmp(g_fault_env)) {
			memcpy(g_fault_env, outer, sizeof(outer));
			cpu->ax = s_ax; cpu->bx = s_bx; cpu->cx = s_cx;
			cpu->dx = s_dx; cpu->sp = s_sp; cpu->bp = s_bp;
			cpu->si = s_si; cpu->di = s_di;
			longjmp(g_fault_env, 1);
		}
		cpu->di = pop16(pc);
		cpu->si = pop16(pc);
		cpu->bp = pop16(pc);
		(void)pop16(pc); /* skip SP */
		cpu->bx = pop16(pc);
		cpu->dx = pop16(pc);
		cpu->cx = pop16(pc);
		cpu->ax = pop16(pc);
		memcpy(g_fault_env, outer, sizeof(outer));
		cycles += 19;
		break;
	}
	case 0x62: { /* BOUND r16, m16&16 */
		modrm_t m = decode_modrm(pc);
		if (!m.is_mem) {
			/* a register source is not a valid BOUND operand: #UD */
			cpu286_fault(pc, 6);
			break;
		}
		int16_t val = (int16_t)get_reg16(cpu, m.reg);
		int16_t lo = (int16_t)read_mem16(pc, m.seg, m.ea);
		int16_t hi = (int16_t)read_mem16(pc, m.seg, m.ea + 2);
		if (val < lo || val > hi)
			cpu286_fault(pc, 5); /* #BR */
		cycles += 13;
		break;
	}
	case 0x63: { /* ARPL r/m16, r16 (protected mode) */
		modrm_t m = decode_modrm(pc);
		uint16_t dst = read_rm16(pc, &m);
		uint16_t src = get_reg16(cpu, m.reg);
		if ((dst & 3) < (src & 3)) {
			dst = (dst & ~3) | (src & 3);
			write_rm16(pc, &m, dst);
			cpu->flags |= FLAG_ZF;
		} else {
			cpu->flags &= ~FLAG_ZF;
		}
		cycles += 10;
		break;
	}

	/* -------- 286: PUSH imm -------- */
	case 0x68: { /* PUSH imm16 */
		uint16_t imm = fetch_u16(pc);
		push16(pc, imm);
		cycles += 3;
		break;
	}
	case 0x6A: { /* PUSH imm8 (sign-extended) */
		int16_t imm = (int8_t)fetch_u8(pc);
		push16(pc, (uint16_t)imm);
		cycles += 3;
		break;
	}

	/* -------- 286: IMUL imm -------- */
	case 0x69: { /* IMUL r16, r/m16, imm16 */
		modrm_t m = decode_modrm(pc);
		int16_t src = (int16_t)read_rm16(pc, &m);
		int16_t imm = (int16_t)fetch_u16(pc);
		int32_t result = (int32_t)src * imm;
		set_reg16(cpu, m.reg, (uint16_t)result);
		cpu->flags &= ~(FLAG_CF | FLAG_OF);
		if (result != (int16_t)result)
			cpu->flags |= FLAG_CF | FLAG_OF;
		/* undefined SF/ZF/PF from the high half of the product; AF is set */
		set_szp16(cpu, (uint16_t)((uint32_t)result >> 16));
		cpu->flags |= FLAG_AF;
		cycles += 21;
		break;
	}
	case 0x6B: { /* IMUL r16, r/m16, imm8 */
		modrm_t m = decode_modrm(pc);
		int16_t src = (int16_t)read_rm16(pc, &m);
		int16_t imm = (int8_t)fetch_u8(pc);
		int32_t result = (int32_t)src * imm;
		set_reg16(cpu, m.reg, (uint16_t)result);
		cpu->flags &= ~(FLAG_CF | FLAG_OF);
		if (result != (int16_t)result)
			cpu->flags |= FLAG_CF | FLAG_OF;
		/* undefined SF/ZF/PF from the high half of the product; AF is set */
		set_szp16(cpu, (uint16_t)((uint32_t)result >> 16));
		cpu->flags |= FLAG_AF;
		cycles += 21;
		break;
	}

	/* -------- 286: INS/OUTS -------- */
	case 0x6C: { /* INSB */
		int dir = (cpu->flags & FLAG_DF) ? -1 : 1;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint8_t val = bus_io_read8(pc, cpu->dx);
				str_write8(pc, SEG_ES, &cpu->di, dir, val);
				cpu->cx--;
				cycles += 4;
			}
		} else {
			uint8_t val = bus_io_read8(pc, cpu->dx);
			str_write8(pc, SEG_ES, &cpu->di, dir, val);
			cycles += 5;
		}
		break;
	}
	case 0x6D: { /* INSW */
		int dir = (cpu->flags & FLAG_DF) ? -2 : 2;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint16_t val = bus_io_read16(pc, cpu->dx);
				str_write16(pc, SEG_ES, &cpu->di, dir, val);
				cpu->cx--;
				cycles += 4;
			}
		} else {
			uint16_t val = bus_io_read16(pc, cpu->dx);
			str_write16(pc, SEG_ES, &cpu->di, dir, val);
			cycles += 5;
		}
		break;
	}
	case 0x6E: { /* OUTSB */
		int sseg = eff_seg(cpu, SEG_DS);
		int dir = (cpu->flags & FLAG_DF) ? -1 : 1;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint8_t val = str_read8(pc, sseg, &cpu->si, dir);
				bus_io_write8(pc, cpu->dx, val);
				cpu->cx--;
				cycles += 4;
			}
		} else {
			uint8_t val = str_read8(pc, sseg, &cpu->si, dir);
			bus_io_write8(pc, cpu->dx, val);
			cycles += 5;
		}
		break;
	}
	case 0x6F: { /* OUTSW */
		int sseg = eff_seg(cpu, SEG_DS);
		int dir = (cpu->flags & FLAG_DF) ? -2 : 2;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint16_t val = str_read16(pc, sseg, &cpu->si, dir);
				bus_io_write16(pc, cpu->dx, val);
				cpu->cx--;
				cycles += 4;
			}
		} else {
			uint16_t val = str_read16(pc, sseg, &cpu->si, dir);
			bus_io_write16(pc, cpu->dx, val);
			cycles += 5;
		}
		break;
	}

	/* -------- Jcc short -------- */
	case 0x70: case 0x71: case 0x72: case 0x73:
	case 0x74: case 0x75: case 0x76: case 0x77:
	case 0x78: case 0x79: case 0x7A: case 0x7B:
	case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
		int8_t disp = (int8_t)fetch_u8(pc);
		if (eval_cc(cpu, op & 0x0F)) {
			cpu->ip += disp;
			cycles += 7;
		} else {
			cycles += 3;
		}
		break;
	}

	/* -------- Group 1: ALU r/m, imm -------- */
	case 0x80: { /* Group 1 r/m8, imm8 */
		modrm_t m = decode_modrm(pc);
		uint8_t a = read_rm8(pc, &m);
		uint8_t b = fetch_u8(pc);
		uint8_t r = alu8(cpu, m.reg, a, b);
		if (m.reg != 7) write_rm8(pc, &m, r);
		cycles += m.is_mem ? 7 : 3;
		break;
	}
	case 0x81: { /* Group 1 r/m16, imm16 */
		modrm_t m = decode_modrm(pc);
		uint16_t a = read_rm16(pc, &m);
		uint16_t b = fetch_u16(pc);
		uint16_t r = alu16(cpu, m.reg, a, b);
		if (m.reg != 7) write_rm16(pc, &m, r);
		cycles += m.is_mem ? 7 : 3;
		break;
	}
	case 0x82: /* Group 1 r/m8, imm8 (alias of 80) */
		goto case_0x80;
	case 0x83: { /* Group 1 r/m16, imm8 (sign-extended) */
		modrm_t m = decode_modrm(pc);
		uint16_t a = read_rm16(pc, &m);
		uint16_t b = (uint16_t)(int16_t)(int8_t)fetch_u8(pc);
		uint16_t r = alu16(cpu, m.reg, a, b);
		if (m.reg != 7) write_rm16(pc, &m, r);
		cycles += m.is_mem ? 7 : 3;
		break;
	}

	/* -------- TEST -------- */
	case 0x84: { /* TEST r/m8, r8 */
		modrm_t m = decode_modrm(pc);
		uint8_t r = read_rm8(pc, &m) & get_reg8(cpu, m.reg);
		flags_logic8(cpu, r);
		cycles += m.is_mem ? 6 : 2;
		break;
	}
	case 0x85: { /* TEST r/m16, r16 */
		modrm_t m = decode_modrm(pc);
		uint16_t r = read_rm16(pc, &m) & get_reg16(cpu, m.reg);
		flags_logic16(cpu, r);
		cycles += m.is_mem ? 6 : 2;
		break;
	}

	/* -------- XCHG -------- */
	case 0x86: { /* XCHG r/m8, r8 */
		modrm_t m = decode_modrm(pc);
		uint8_t a = read_rm8(pc, &m);
		uint8_t b = get_reg8(cpu, m.reg);
		write_rm8(pc, &m, b);
		set_reg8(cpu, m.reg, a);
		cycles += m.is_mem ? 5 : 3;
		break;
	}
	case 0x87: { /* XCHG r/m16, r16 */
		modrm_t m = decode_modrm(pc);
		uint16_t a = read_rm16(pc, &m);
		uint16_t b = get_reg16(cpu, m.reg);
		write_rm16(pc, &m, b);
		set_reg16(cpu, m.reg, a);
		cycles += m.is_mem ? 5 : 3;
		break;
	}

	/* -------- MOV -------- */
	case 0x88: { /* MOV r/m8, r8 */
		modrm_t m = decode_modrm(pc);
		write_rm8(pc, &m, get_reg8(cpu, m.reg));
		cycles += m.is_mem ? 3 : 2;
		break;
	}
	case 0x89: { /* MOV r/m16, r16 */
		modrm_t m = decode_modrm(pc);
		write_rm16(pc, &m, get_reg16(cpu, m.reg));
		cycles += m.is_mem ? 3 : 2;
		break;
	}
	case 0x8A: { /* MOV r8, r/m8 */
		modrm_t m = decode_modrm(pc);
		set_reg8(cpu, m.reg, read_rm8(pc, &m));
		cycles += m.is_mem ? 5 : 2;
		break;
	}
	case 0x8B: { /* MOV r16, r/m16 */
		modrm_t m = decode_modrm(pc);
		set_reg16(cpu, m.reg, read_rm16(pc, &m));
		cycles += m.is_mem ? 5 : 2;
		break;
	}
	case 0x8C: { /* MOV r/m16, Sreg */
		modrm_t m = decode_modrm(pc);
		/* Only ES/CS/SS/DS exist; reg 4-7 (FS/GS are 386+) raise #UD. */
		if (m.reg > SEG_DS) {
			cpu286_fault(pc, 6);
			break;
		}
		write_rm16(pc, &m, cpu->seg[m.reg].sel);
		cycles += m.is_mem ? 3 : 2;
		break;
	}
	case 0x8D: { /* LEA r16, m */
		modrm_t m = decode_modrm(pc);
		if (!m.is_mem) {       /* a register source is invalid: #UD */
			cpu286_fault(pc, 6);
			break;
		}
		set_reg16(cpu, m.reg, m.ea);
		cycles += 3;
		break;
	}
	case 0x8E: { /* MOV Sreg, r/m16 */
		modrm_t m = decode_modrm(pc);
		/*
		 * Only ES/SS/DS are valid destinations. MOV to CS is not a legal
		 * form on the 286, and reg values 4-7 select registers that do
		 * not exist on the 286 (FS/GS are 386+). Both raise #UD.
		 */
		if (m.reg == SEG_CS || m.reg > SEG_DS) {
			cpu286_fault(pc, 6);
			break;
		}
		uint16_t sel = read_rm16(pc, &m);
		load_seg_checked(pc, m.reg, sel);
		cycles += m.is_mem ? 5 : 2;
		break;
	}
	case 0x8F: { /* POP r/m16 */
		modrm_t m = decode_modrm(pc);
		/* only reg field 0 is defined; 1-7 raise #UD on the 286 */
		if (m.reg != 0) {
			cpu286_fault(pc, 6);
			break;
		}
		write_rm16(pc, &m, pop16(pc));
		cycles += m.is_mem ? 5 : 3;
		break;
	}

	/* -------- XCHG AX, r16 / NOP -------- */
	case 0x90: cycles += 3; break; /* NOP */
	case 0x91: case 0x92: case 0x93:
	case 0x94: case 0x95: case 0x96: case 0x97: {
		int idx = op & 7;
		uint16_t tmp = cpu->ax;
		cpu->ax = get_reg16(cpu, idx);
		set_reg16(cpu, idx, tmp);
		cycles += 3;
		break;
	}

	/* -------- CBW/CWD -------- */
	case 0x98: /* CBW */
		cpu->ax = (uint16_t)(int16_t)(int8_t)cpu->al;
		cycles += 2;
		break;
	case 0x99: /* CWD */
		cpu->dx = (cpu->ax & 0x8000) ? 0xFFFF : 0x0000;
		cycles += 2;
		break;

	/* -------- CALL far -------- */
	case 0x9A: {
		uint16_t off = fetch_u16(pc);
		uint16_t seg = fetch_u16(pc);
		far_call(pc, seg, off);
		cycles += 13;
		break;
	}

	case 0x9B: cycles += 3; break; /* WAIT/FWAIT */

	/* -------- PUSHF/POPF -------- */
	case 0x9C: /* PUSHF */
		push16(pc, cpu->flags | FLAGS_ALWAYS_ON);
		cycles += 3;
		break;
	case 0x9D: /* POPF */
		cpu->flags = popf_value(cpu, pop16(pc));
		cycles += 5;
		break;

	/* -------- SAHF/LAHF -------- */
	case 0x9E: /* SAHF */
		cpu->flags = (cpu->flags & 0xFF00) | (cpu->ah & 0xD5) | FLAGS_ALWAYS_ON;
		cycles += 2;
		break;
	case 0x9F: /* LAHF */
		cpu->ah = (uint8_t)(cpu->flags & 0xFF);
		cycles += 2;
		break;

	/* -------- MOV AL/AX, moffs -------- */
	case 0xA0: {
		uint16_t off = fetch_u16(pc);
		cpu->al = read_mem8(pc, eff_seg(cpu, SEG_DS), off);
		cycles += 5;
		break;
	}
	case 0xA1: {
		uint16_t off = fetch_u16(pc);
		cpu->ax = read_mem16(pc, eff_seg(cpu, SEG_DS), off);
		cycles += 5;
		break;
	}
	case 0xA2: {
		uint16_t off = fetch_u16(pc);
		write_mem8(pc, eff_seg(cpu, SEG_DS), off, cpu->al);
		cycles += 3;
		break;
	}
	case 0xA3: {
		uint16_t off = fetch_u16(pc);
		write_mem16(pc, eff_seg(cpu, SEG_DS), off, cpu->ax);
		cycles += 3;
		break;
	}

	/* -------- String operations -------- */
	case 0xA4: { /* MOVSB */
		int sseg = eff_seg(cpu, SEG_DS);
		int dir = (cpu->flags & FLAG_DF) ? -1 : 1;
		/* Read then write at the current offsets; advance SI/DI and the
		 * REP count only once both halves succeed, so a fault leaves the
		 * element to be retried on restart. */
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint8_t v = read_mem8(pc, sseg, cpu->si);
				write_mem8(pc, SEG_ES, cpu->di, v);
				cpu->si += dir;
				cpu->di += dir;
				cpu->cx--;
				cycles += 4;
			}
		} else {
			uint8_t v = read_mem8(pc, sseg, cpu->si);
			write_mem8(pc, SEG_ES, cpu->di, v);
			cpu->si += dir;
			cpu->di += dir;
			cycles += 5;
		}
		break;
	}
	case 0xA5: { /* MOVSW */
		int sseg = eff_seg(cpu, SEG_DS);
		int dir = (cpu->flags & FLAG_DF) ? -2 : 2;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint16_t v = read_mem16(pc, sseg, cpu->si);
				write_mem16(pc, SEG_ES, cpu->di, v);
				cpu->si += dir;
				cpu->di += dir;
				cpu->cx--;
				cycles += 4;
			}
		} else {
			uint16_t v = read_mem16(pc, sseg, cpu->si);
			write_mem16(pc, SEG_ES, cpu->di, v);
			cpu->si += dir;
			cpu->di += dir;
			cycles += 5;
		}
		break;
	}
	case 0xA6: { /* CMPSB */
		int sseg = eff_seg(cpu, SEG_DS);
		int dir = (cpu->flags & FLAG_DF) ? -1 : 1;
		/* Read both operands (the 286 reads the destination ES:DI first),
		 * then advance SI/DI and the REP count, so a fault on either read
		 * leaves the element to be retried on restart. */
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint8_t b = read_mem8(pc, SEG_ES, cpu->di);
				uint8_t a = read_mem8(pc, sseg, cpu->si);
				uint16_t r = (uint16_t)a - b;
				flags_sub8(cpu, a, b, r);
				cpu->si += dir;
				cpu->di += dir;
				cpu->cx--;
				cycles += 9;
				/* REPZ: stop if ZF=0; REPNZ: stop if ZF=1 */
				if (cpu->rep_mode == 1 && !(cpu->flags & FLAG_ZF)) break;
				if (cpu->rep_mode == 2 && (cpu->flags & FLAG_ZF)) break;
			}
		} else {
			uint8_t b = read_mem8(pc, SEG_ES, cpu->di);
			uint8_t a = read_mem8(pc, sseg, cpu->si);
			uint16_t r = (uint16_t)a - b;
			flags_sub8(cpu, a, b, r);
			cpu->si += dir;
			cpu->di += dir;
			cycles += 8;
		}
		break;
	}
	case 0xA7: { /* CMPSW */
		int sseg = eff_seg(cpu, SEG_DS);
		int dir = (cpu->flags & FLAG_DF) ? -2 : 2;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint16_t b = read_mem16(pc, SEG_ES, cpu->di);
				uint16_t a = read_mem16(pc, sseg, cpu->si);
				uint32_t r = (uint32_t)a - b;
				flags_sub16(cpu, a, b, r);
				cpu->si += dir;
				cpu->di += dir;
				cpu->cx--;
				cycles += 9;
				if (cpu->rep_mode == 1 && !(cpu->flags & FLAG_ZF)) break;
				if (cpu->rep_mode == 2 && (cpu->flags & FLAG_ZF)) break;
			}
		} else {
			uint16_t b = read_mem16(pc, SEG_ES, cpu->di);
			uint16_t a = read_mem16(pc, sseg, cpu->si);
			uint32_t r = (uint32_t)a - b;
			flags_sub16(cpu, a, b, r);
			cpu->si += dir;
			cpu->di += dir;
			cycles += 8;
		}
		break;
	}

	/* -------- TEST AL/AX, imm -------- */
	case 0xA8: {
		uint8_t r = cpu->al & fetch_u8(pc);
		flags_logic8(cpu, r);
		cycles += 3;
		break;
	}
	case 0xA9: {
		uint16_t r = cpu->ax & fetch_u16(pc);
		flags_logic16(cpu, r);
		cycles += 3;
		break;
	}

	/* -------- STOSB/STOSW -------- */
	case 0xAA: { /* STOSB */
		int dir = (cpu->flags & FLAG_DF) ? -1 : 1;
		if (cpu->rep_mode) {
			cycles += 4;
			while (cpu->cx) {
				str_write8(pc, SEG_ES, &cpu->di, dir, cpu->al);
				cpu->cx--;
				cycles += 3;
			}
		} else {
			str_write8(pc, SEG_ES, &cpu->di, dir, cpu->al);
			cycles += 3;
		}
		break;
	}
	case 0xAB: { /* STOSW */
		int dir = (cpu->flags & FLAG_DF) ? -2 : 2;
		if (cpu->rep_mode) {
			cycles += 4;
			while (cpu->cx) {
				str_write16(pc, SEG_ES, &cpu->di, dir, cpu->ax);
				cpu->cx--;
				cycles += 3;
			}
		} else {
			str_write16(pc, SEG_ES, &cpu->di, dir, cpu->ax);
			cycles += 3;
		}
		break;
	}

	/* -------- LODSB/LODSW -------- */
	case 0xAC: { /* LODSB */
		int sseg = eff_seg(cpu, SEG_DS);
		int dir = (cpu->flags & FLAG_DF) ? -1 : 1;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				cpu->al = str_read8(pc, sseg, &cpu->si, dir);
				cpu->cx--;
				cycles += 4;
			}
		} else {
			cpu->al = str_read8(pc, sseg, &cpu->si, dir);
			cycles += 5;
		}
		break;
	}
	case 0xAD: { /* LODSW */
		int sseg = eff_seg(cpu, SEG_DS);
		int dir = (cpu->flags & FLAG_DF) ? -2 : 2;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				cpu->ax = str_read16(pc, sseg, &cpu->si, dir);
				cpu->cx--;
				cycles += 4;
			}
		} else {
			cpu->ax = str_read16(pc, sseg, &cpu->si, dir);
			cycles += 5;
		}
		break;
	}

	/* -------- SCASB/SCASW -------- */
	case 0xAE: { /* SCASB */
		int dir = (cpu->flags & FLAG_DF) ? -1 : 1;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint8_t b = str_read8(pc, SEG_ES, &cpu->di, dir);
				uint16_t r = (uint16_t)cpu->al - b;
				flags_sub8(cpu, cpu->al, b, r);
				cpu->cx--;
				cycles += 8;
				if (cpu->rep_mode == 1 && !(cpu->flags & FLAG_ZF)) break;
				if (cpu->rep_mode == 2 && (cpu->flags & FLAG_ZF)) break;
			}
		} else {
			uint8_t b = str_read8(pc, SEG_ES, &cpu->di, dir);
			uint16_t r = (uint16_t)cpu->al - b;
			flags_sub8(cpu, cpu->al, b, r);
			cycles += 7;
		}
		break;
	}
	case 0xAF: { /* SCASW */
		int dir = (cpu->flags & FLAG_DF) ? -2 : 2;
		if (cpu->rep_mode) {
			cycles += 5;
			while (cpu->cx) {
				uint16_t b = str_read16(pc, SEG_ES, &cpu->di, dir);
				uint32_t r = (uint32_t)cpu->ax - b;
				flags_sub16(cpu, cpu->ax, b, r);
				cpu->cx--;
				cycles += 8;
				if (cpu->rep_mode == 1 && !(cpu->flags & FLAG_ZF)) break;
				if (cpu->rep_mode == 2 && (cpu->flags & FLAG_ZF)) break;
			}
		} else {
			uint16_t b = str_read16(pc, SEG_ES, &cpu->di, dir);
			uint32_t r = (uint32_t)cpu->ax - b;
			flags_sub16(cpu, cpu->ax, b, r);
			cycles += 7;
		}
		break;
	}

	/* -------- MOV r8, imm8 -------- */
	case 0xB0: case 0xB1: case 0xB2: case 0xB3:
	case 0xB4: case 0xB5: case 0xB6: case 0xB7:
		set_reg8(cpu, op & 7, fetch_u8(pc));
		cycles += 2;
		break;

	/* -------- MOV r16, imm16 -------- */
	case 0xB8: case 0xB9: case 0xBA: case 0xBB:
	case 0xBC: case 0xBD: case 0xBE: case 0xBF:
		set_reg16(cpu, op & 7, fetch_u16(pc));
		cycles += 2;
		break;

	/* -------- Group 2 shifts with imm8 (286 extension) -------- */
	case 0xC0: { /* shift r/m8, imm8 */
		modrm_t m = decode_modrm(pc);
		uint8_t val = read_rm8(pc, &m);
		int count = fetch_u8(pc);
		write_rm8(pc, &m, shift8(cpu, m.reg, val, count));
		cycles += m.is_mem ? 8 + count : 5 + count;
		break;
	}
	case 0xC1: { /* shift r/m16, imm8 */
		modrm_t m = decode_modrm(pc);
		uint16_t val = read_rm16(pc, &m);
		int count = fetch_u8(pc);
		write_rm16(pc, &m, shift16(cpu, m.reg, val, count));
		cycles += m.is_mem ? 8 + count : 5 + count;
		break;
	}

	/* -------- RET near -------- */
	case 0xC2: { /* RET imm16 */
		uint16_t imm = fetch_u16(pc);
		cpu->ip = pop16(pc);
		cpu->sp += imm;
		cycles += 11;
		break;
	}
	case 0xC3: /* RET */
		cpu->ip = pop16(pc);
		cycles += 11;
		break;

	/* -------- LES/LDS -------- */
	case 0xC4: { /* LES r16, m16:16 */
		modrm_t m = decode_modrm(pc);
		if (!m.is_mem) {       /* a register source is invalid: #UD */
			cpu286_fault(pc, 6);
			break;
		}
		set_reg16(cpu, m.reg, read_mem16(pc, m.seg, m.ea));
		load_seg_checked(pc, SEG_ES, read_mem16(pc, m.seg, m.ea + 2));
		cycles += 7;
		break;
	}
	case 0xC5: { /* LDS r16, m16:16 */
		modrm_t m = decode_modrm(pc);
		if (!m.is_mem) {       /* a register source is invalid: #UD */
			cpu286_fault(pc, 6);
			break;
		}
		set_reg16(cpu, m.reg, read_mem16(pc, m.seg, m.ea));
		load_seg_checked(pc, SEG_DS, read_mem16(pc, m.seg, m.ea + 2));
		cycles += 7;
		break;
	}

	/* -------- MOV r/m, imm -------- */
	case 0xC6: { /* MOV r/m8, imm8 (group 11, only reg 0 defined) */
		modrm_t m = decode_modrm(pc);
		/* Fetch the immediate before rejecting the reserved reg field: the
		 * 286 reads the whole instruction first, so an over-length encoding
		 * raises #GP on the final byte ahead of the #UD. */
		uint8_t imm = fetch_u8(pc);
		if (m.reg != 0) {
			cpu286_fault(pc, 6);
			break;
		}
		write_rm8(pc, &m, imm);
		cycles += m.is_mem ? 3 : 2;
		break;
	}
	case 0xC7: { /* MOV r/m16, imm16 (group 11, only reg 0 defined) */
		modrm_t m = decode_modrm(pc);
		uint16_t imm = fetch_u16(pc);
		if (m.reg != 0) {
			cpu286_fault(pc, 6);
			break;
		}
		write_rm16(pc, &m, imm);
		cycles += m.is_mem ? 3 : 2;
		break;
	}

	/* -------- 286: ENTER/LEAVE -------- */
	case 0xC8: { /* ENTER imm16, imm8 */
		uint16_t size = fetch_u16(pc);
		uint8_t level = fetch_u8(pc) & 0x1F;
		/*
		 * A stack fault during the frame build restores SP and BP to their
		 * pre-instruction values before the fault is delivered (the 286
		 * keeps the instruction restartable). The words already written to
		 * the stack stay written; only the registers roll back. Catch the
		 * fault locally, restore the pair, then re-raise to the step loop.
		 */
		uint16_t sp0 = cpu->sp, bp0 = cpu->bp;
		jmp_buf outer;
		memcpy(outer, g_fault_env, sizeof(outer));
		if (setjmp(g_fault_env)) {
			memcpy(g_fault_env, outer, sizeof(outer));
			cpu->sp = sp0;
			cpu->bp = bp0;
			longjmp(g_fault_env, 1);
		}
		push16(pc, cpu->bp);
		uint16_t frame = cpu->sp;
		if (level > 0) {
			for (int i = 1; i < level; i++) {
				cpu->bp -= 2;
				push16(pc, read_mem16(pc, SEG_SS, cpu->bp));
			}
			push16(pc, frame);
		}
		cpu->bp = frame;
		cpu->sp -= size;
		memcpy(g_fault_env, outer, sizeof(outer));
		cycles += 11; /* approximate */
		break;
	}
	case 0xC9: { /* LEAVE */
		/* Read the saved BP from [SS:BP] before committing SP, so a fault
		 * leaves SP at its original value as the 286 does. */
		uint16_t nbp = read_mem16(pc, SEG_SS, cpu->bp);
		cpu->sp = cpu->bp + 2;
		cpu->bp = nbp;
		cycles += 5;
		break;
	}

	/* -------- RETF -------- */
	case 0xCA: { /* RETF imm16 */
		uint16_t imm = fetch_u16(pc);
		far_return(pc, imm);
		cycles += 15;
		break;
	}
	case 0xCB: /* RETF */
		far_return(pc, 0);
		cycles += 15;
		break;

	/* -------- INT -------- */
	case 0xCC: /* INT 3 */
		g_soft_int = true;
		cpu286_interrupt(pc, 3);
		cycles += 23;
		break;
	case 0xCD: /* INT imm8 */
		{
			uint8_t v = fetch_u8(pc);
			g_soft_int = true;
			cpu286_interrupt(pc, v);
		}
		cycles += 23;
		break;
	case 0xCE: /* INTO */
		if (cpu->flags & FLAG_OF) {
			g_soft_int = true;
			cpu286_interrupt(pc, 4);
			cycles += 24;
		} else {
			cycles += 3;
		}
		break;
	case 0xCF: { /* IRET */
		/* a nested task returns to the task in the current TSS back link */
		if ((cpu->msw & MSW_PE) && (cpu->flags & FLAG_NT)) {
			uint16_t back = bus_read16(&pc->bus,
				cpu->tr.base + TSS_LINK);
			task_switch(pc, back, TS_IRET);
			cycles += 17;
			break;
		}
		uint16_t ip = read_mem16(pc, SEG_SS, cpu->sp);
		uint16_t cs = read_mem16(pc, SEG_SS, cpu->sp + 2);
		uint16_t fl = read_mem16(pc, SEG_SS, cpu->sp + 4);
		/*
		 * Resolve the new FLAGS against the privilege level in force now,
		 * before any CS change, so the IOPL/IF write rules see the old CPL.
		 */
		uint16_t newfl = popf_value(cpu, fl);
		if (!(cpu->msw & MSW_PE)) {
			set_seg(pc, SEG_CS, cs);
			cpu->sp += 6;
			cpu->ip = ip;
			cpu->flags = newfl;
			cycles += 17;
			break;
		}

		int cpl = cpu->seg[SEG_CS].sel & 3;
		int rpl = cs & 3;
		uint16_t ec = cs & 0xFFFC;
		if (rpl < cpl)
			raise_pm_fault(pc, 13, ec);     /* cannot IRET to more privilege */
		if ((cs & 0xFFFC) == 0)
			raise_pm_fault(pc, 13, 0);
		uint32_t cbase; uint16_t climit; uint8_t cacc;
		if (read_descriptor(pc, cs, &cbase, &climit, &cacc) != 0)
			raise_pm_fault(pc, 13, ec);
		if (!(cacc & ACC_S) || !(cacc & ACC_E))
			raise_pm_fault(pc, 13, ec);
		int cdpl = (cacc & ACC_DPL) >> ACC_DPL_SHIFT;
		if (cacc & ACC_DC) {
			if (cdpl > rpl)
				raise_pm_fault(pc, 13, ec);
		} else {
			if (cdpl != rpl)
				raise_pm_fault(pc, 13, ec);
		}
		if (!(cacc & ACC_P))
			raise_pm_fault(pc, 11, ec);

		if (rpl == cpl) {
			commit_cs(pc, cs, cbase, climit, cacc);
			cpu->sp += 6;
			cpu->ip = ip;
			cpu->flags = newfl;
		} else {
			/* return to a less privileged level: SP:SS follow FLAGS */
			uint16_t nsp = read_mem16(pc, SEG_SS, cpu->sp + 6);
			uint16_t nss = read_mem16(pc, SEG_SS, cpu->sp + 8);
			uint16_t ssec = nss & 0xFFFC;
			if ((nss & 0xFFFC) == 0)
				raise_pm_fault(pc, 13, ssec);
			uint32_t sb; uint16_t sl; uint8_t sa;
			if (read_descriptor(pc, nss, &sb, &sl, &sa) != 0)
				raise_pm_fault(pc, 13, ssec);
			int sdpl = (sa & ACC_DPL) >> ACC_DPL_SHIFT;
			if (!(sa & ACC_S) || (sa & ACC_E) || !(sa & ACC_WR) ||
			    (nss & 3) != rpl || sdpl != rpl)
				raise_pm_fault(pc, 13, ssec);
			if (!(sa & ACC_P))
				raise_pm_fault(pc, 12, ssec);
			commit_cs(pc, cs, cbase, climit, cacc);
			cpu->ip = ip;
			cpu->flags = newfl;
			cpu->seg[SEG_SS].sel = nss;
			cpu->seg[SEG_SS].base = sb;
			cpu->seg[SEG_SS].limit = sl;
			cpu->seg[SEG_SS].access = sa;
			set_accessed(pc, nss);
			cpu->sp = nsp;
			null_outer_data_segs(pc, rpl);
		}
		cycles += 17;
		break;
	}

	/* -------- Group 2 shifts -------- */
	case 0xD0: { /* shift r/m8, 1 */
		modrm_t m = decode_modrm(pc);
		uint8_t val = read_rm8(pc, &m);
		write_rm8(pc, &m, shift8(cpu, m.reg, val, 1));
		cycles += m.is_mem ? 7 : 2;
		break;
	}
	case 0xD1: { /* shift r/m16, 1 */
		modrm_t m = decode_modrm(pc);
		uint16_t val = read_rm16(pc, &m);
		write_rm16(pc, &m, shift16(cpu, m.reg, val, 1));
		cycles += m.is_mem ? 7 : 2;
		break;
	}
	case 0xD2: { /* shift r/m8, CL */
		modrm_t m = decode_modrm(pc);
		uint8_t val = read_rm8(pc, &m);
		int count = cpu->cl;
		write_rm8(pc, &m, shift8(cpu, m.reg, val, count));
		cycles += m.is_mem ? 8 + count : 5 + count;
		break;
	}
	case 0xD3: { /* shift r/m16, CL */
		modrm_t m = decode_modrm(pc);
		uint16_t val = read_rm16(pc, &m);
		int count = cpu->cl;
		write_rm16(pc, &m, shift16(cpu, m.reg, val, count));
		cycles += m.is_mem ? 8 + count : 5 + count;
		break;
	}

	/* -------- AAM/AAD -------- */
	case 0xD4: { /* AAM imm8 */
		uint8_t base = fetch_u8(pc);
		if (base == 0) {
			cpu286_fault(pc, 0); /* #DE */
			cycles += 23;
		} else {
			cpu->ah = cpu->al / base;
			cpu->al = cpu->al % base;
			/* SF/ZF/PF from the AL remainder; the 286 clears
			 * AF, CF and OF. */
			set_szp8(cpu, cpu->al);
			cpu->flags &= ~(FLAG_CF | FLAG_OF | FLAG_AF);
			cycles += 16;
		}
		break;
	}
	case 0xD5: { /* AAD imm8 */
		uint8_t base = fetch_u8(pc);
		/* AAD is an internal 8-bit ADD of AL and AH*imm; every flag,
		 * including AF, CF and OF, follows that addition. */
		uint8_t mul = (uint8_t)(cpu->ah * base);
		uint8_t old_al = cpu->al;
		uint16_t r = (uint16_t)old_al + mul;
		cpu->al = (uint8_t)r;
		cpu->ah = 0;
		flags_add8(cpu, old_al, mul, r);
		cycles += 14;
		break;
	}

	case 0xD6: /* SALC (undocumented: set AL to FF if CF, else 00) */
		cpu->al = (cpu->flags & FLAG_CF) ? 0xFF : 0x00;
		cycles += 3;
		break;

	case 0xD7: { /* XLAT */
		int seg = eff_seg(cpu, SEG_DS);
		cpu->al = read_mem8(pc, seg, cpu->bx + cpu->al);
		cycles += 5;
		break;
	}

	/* -------- ESC (FPU) -------- */
	case 0xD8: case 0xD9: case 0xDA: case 0xDB:
	case 0xDC: case 0xDD: case 0xDE: case 0xDF: {
		modrm_t m = decode_modrm(pc);
		(void)read_rm16(pc, &m); /* read operand but ignore (no FPU) */
		/* If EM bit set in MSW, trap */
		if (cpu->msw & MSW_EM) {
			cpu286_fault(pc, 7); /* #NM */
			cycles += 23;
		} else {
			cycles += 2;
		}
		break;
	}

	/* -------- LOOPcc / JCXZ -------- */
	case 0xE0: { /* LOOPNZ/LOOPNE */
		int8_t disp = (int8_t)fetch_u8(pc);
		cpu->cx--;
		if (cpu->cx != 0 && !(cpu->flags & FLAG_ZF)) {
			cpu->ip += disp;
			cycles += 8;
		} else {
			cycles += 4;
		}
		break;
	}
	case 0xE1: { /* LOOPZ/LOOPE */
		int8_t disp = (int8_t)fetch_u8(pc);
		cpu->cx--;
		if (cpu->cx != 0 && (cpu->flags & FLAG_ZF)) {
			cpu->ip += disp;
			cycles += 8;
		} else {
			cycles += 4;
		}
		break;
	}
	case 0xE2: { /* LOOP */
		int8_t disp = (int8_t)fetch_u8(pc);
		cpu->cx--;
		if (cpu->cx != 0) {
			cpu->ip += disp;
			cycles += 8;
		} else {
			cycles += 4;
		}
		break;
	}
	case 0xE3: { /* JCXZ */
		int8_t disp = (int8_t)fetch_u8(pc);
		if (cpu->cx == 0) {
			cpu->ip += disp;
			cycles += 8;
		} else {
			cycles += 4;
		}
		break;
	}

	/* -------- IN/OUT imm8 -------- */
	case 0xE4: { /* IN AL, imm8 */
		uint8_t port = fetch_u8(pc);
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		cpu->al = bus_io_read8(pc, port);
		cycles += 5;
		break;
	}
	case 0xE5: { /* IN AX, imm8 */
		uint8_t port = fetch_u8(pc);
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		cpu->ax = bus_io_read16(pc, port);
		cycles += 5;
		break;
	}
	case 0xE6: { /* OUT imm8, AL */
		uint8_t port = fetch_u8(pc);
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		bus_io_write8(pc, port, cpu->al);
		cycles += 3;
		break;
	}
	case 0xE7: { /* OUT imm8, AX */
		uint8_t port = fetch_u8(pc);
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		bus_io_write16(pc, port, cpu->ax);
		cycles += 3;
		break;
	}

	/* -------- CALL/JMP near -------- */
	case 0xE8: { /* CALL near */
		int16_t disp = (int16_t)fetch_u16(pc);
		push16(pc, cpu->ip);
		cpu->ip += disp;
		cycles += 7;
		break;
	}
	case 0xE9: { /* JMP near */
		int16_t disp = (int16_t)fetch_u16(pc);
		cpu->ip += disp;
		cycles += 7;
		break;
	}
	case 0xEA: { /* JMP far */
		uint16_t off = fetch_u16(pc);
		uint16_t seg = fetch_u16(pc);
		far_jump(pc, seg, off);
		cycles += 11;
		break;
	}
	case 0xEB: { /* JMP short */
		int8_t disp = (int8_t)fetch_u8(pc);
		cpu->ip += disp;
		cycles += 7;
		break;
	}

	/* -------- IN/OUT DX -------- */
	case 0xEC: /* IN AL, DX */
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		cpu->al = bus_io_read8(pc, cpu->dx);
		cycles += 5;
		break;
	case 0xED: /* IN AX, DX */
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		cpu->ax = bus_io_read16(pc, cpu->dx);
		cycles += 5;
		break;
	case 0xEE: /* OUT DX, AL */
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		bus_io_write8(pc, cpu->dx, cpu->al);
		cycles += 3;
		break;
	case 0xEF: /* OUT DX, AX */
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		bus_io_write16(pc, cpu->dx, cpu->ax);
		cycles += 3;
		break;

	/* -------- HLT / CMC -------- */
	case 0xF4: /* HLT */
		/* HLT is privileged: #GP(0) outside ring 0 in protected mode. */
		if ((cpu->msw & MSW_PE) && cpu_cpl(cpu) != 0)
			raise_pm_fault(pc, 13, 0);
		cpu->halted = true;
		cycles += 2;
		break;
	case 0xF5: /* CMC */
		cpu->flags ^= FLAG_CF;
		cycles += 2;
		break;

	/* -------- Group 3: unary/TEST/MUL/DIV -------- */
	case 0xF6: { /* Group 3 r/m8 */
		modrm_t m = decode_modrm(pc);
		uint8_t val = read_rm8(pc, &m);
		switch (m.reg) {
		case 0: /* TEST r/m8, imm8 */
		case 1: { /* (alias) */
			uint8_t imm = fetch_u8(pc);
			flags_logic8(cpu, val & imm);
			cycles += m.is_mem ? 6 : 3;
			break;
		}
		case 2: /* NOT */
			write_rm8(pc, &m, ~val);
			cycles += m.is_mem ? 7 : 2;
			break;
		case 3: { /* NEG */
			uint16_t r = (uint16_t)0 - val;
			flags_sub8(cpu, 0, val, r);
			if (val) cpu->flags |= FLAG_CF;
			else cpu->flags &= ~FLAG_CF;
			write_rm8(pc, &m, (uint8_t)r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 4: { /* MUL r/m8 */
			uint16_t result = (uint16_t)cpu->al * val;
			cpu->ax = result;
			cpu->flags &= ~(FLAG_CF | FLAG_OF);
			if (cpu->ah) cpu->flags |= FLAG_CF | FLAG_OF;
			/* officially-undefined SF/ZF/PF come from the high half
			 * (AH) on the 286, and AF is set */
			set_szp8(cpu, cpu->ah);
			cpu->flags |= FLAG_AF;
			cycles += 13;
			break;
		}
		case 5: { /* IMUL r/m8 */
			int16_t result = (int16_t)(int8_t)cpu->al * (int8_t)val;
			cpu->ax = (uint16_t)result;
			cpu->flags &= ~(FLAG_CF | FLAG_OF);
			if (result != (int8_t)result)
				cpu->flags |= FLAG_CF | FLAG_OF;
			/* undefined SF/ZF/PF from the high half (AH); AF is set */
			set_szp8(cpu, cpu->ah);
			cpu->flags |= FLAG_AF;
			cycles += 13;
			break;
		}
		case 6: { /* DIV r/m8 */
			if (val == 0) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			uint16_t num = cpu->ax;
			uint16_t quot = num / val;
			uint8_t rem = num % val;
			if (quot > 0xFF) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			cpu->al = (uint8_t)quot;
			cpu->ah = rem;
			set_div_flags(cpu, 8, cpu->ah, num, val, false);
			cycles += 14;
			break;
		}
		case 7: { /* IDIV r/m8 */
			if (val == 0) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			int16_t num = (int16_t)cpu->ax;
			int16_t divisor = (int8_t)val;
			int16_t quot = num / divisor;
			int8_t rem = num % divisor;
			if (quot > 127 || quot < -128) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			cpu->al = (uint8_t)(int8_t)quot;
			cpu->ah = (uint8_t)rem;
			set_div_flags(cpu, 8, cpu->ah, (uint16_t)num, val, true);
			cycles += 17;
			break;
		}
		}
		break;
	}
	case 0xF7: { /* Group 3 r/m16 */
		modrm_t m = decode_modrm(pc);
		uint16_t val = read_rm16(pc, &m);
		switch (m.reg) {
		case 0: /* TEST r/m16, imm16 */
		case 1: {
			uint16_t imm = fetch_u16(pc);
			flags_logic16(cpu, val & imm);
			cycles += m.is_mem ? 6 : 3;
			break;
		}
		case 2: /* NOT */
			write_rm16(pc, &m, ~val);
			cycles += m.is_mem ? 7 : 2;
			break;
		case 3: { /* NEG */
			uint32_t r = (uint32_t)0 - val;
			flags_sub16(cpu, 0, val, r);
			if (val) cpu->flags |= FLAG_CF;
			else cpu->flags &= ~FLAG_CF;
			write_rm16(pc, &m, (uint16_t)r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 4: { /* MUL r/m16 */
			uint32_t result = (uint32_t)cpu->ax * val;
			cpu->ax = (uint16_t)result;
			cpu->dx = (uint16_t)(result >> 16);
			cpu->flags &= ~(FLAG_CF | FLAG_OF);
			if (cpu->dx) cpu->flags |= FLAG_CF | FLAG_OF;
			/* undefined SF/ZF/PF from the high half (DX); AF is set */
			set_szp16(cpu, cpu->dx);
			cpu->flags |= FLAG_AF;
			cycles += 21;
			break;
		}
		case 5: { /* IMUL r/m16 */
			int32_t result = (int32_t)(int16_t)cpu->ax * (int16_t)val;
			cpu->ax = (uint16_t)result;
			cpu->dx = (uint16_t)((uint32_t)result >> 16);
			cpu->flags &= ~(FLAG_CF | FLAG_OF);
			if (result != (int16_t)result)
				cpu->flags |= FLAG_CF | FLAG_OF;
			/* undefined SF/ZF/PF from the high half (DX); AF is set */
			set_szp16(cpu, cpu->dx);
			cpu->flags |= FLAG_AF;
			cycles += 21;
			break;
		}
		case 6: { /* DIV r/m16 */
			if (val == 0) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			uint32_t num = ((uint32_t)cpu->dx << 16) | cpu->ax;
			uint32_t quot = num / val;
			uint16_t rem = num % val;
			if (quot > 0xFFFF) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			cpu->ax = (uint16_t)quot;
			cpu->dx = rem;
			set_div_flags(cpu, 16, cpu->dx, num, val, false);
			cycles += 22;
			break;
		}
		case 7: { /* IDIV r/m16 */
			if (val == 0) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			int32_t num = (int32_t)(((uint32_t)cpu->dx << 16) | cpu->ax);
			int32_t divisor = (int16_t)val;
			/* INT32_MIN / -1 overflows and is undefined in C; it is a
			 * quotient overflow, which raises #DE like any other. */
			if (divisor == -1 && num == INT32_MIN) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			int32_t quot = num / divisor;
			int16_t rem = num % divisor;
			if (quot > 32767 || quot < -32768) {
				cpu286_fault(pc, 0);
				cycles += 23;
				break;
			}
			cpu->ax = (uint16_t)(int16_t)quot;
			cpu->dx = (uint16_t)rem;
			set_div_flags(cpu, 16, cpu->dx, (uint32_t)num, val, true);
			cycles += 25;
			break;
		}
		}
		break;
	}

	/* -------- flag manipulation -------- */
	case 0xF8: cpu->flags &= ~FLAG_CF; cycles += 2; break; /* CLC */
	case 0xF9: cpu->flags |= FLAG_CF; cycles += 2; break;  /* STC */
	case 0xFA: /* CLI */
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		cpu->flags &= ~FLAG_IF;
		cycles += 2;
		break;
	case 0xFB: /* STI */
		if (io_not_allowed(cpu))
			raise_pm_fault(pc, 13, 0);
		cpu->flags |= FLAG_IF;
		cycles += 2;
		break;
	case 0xFC: cpu->flags &= ~FLAG_DF; cycles += 2; break; /* CLD */
	case 0xFD: cpu->flags |= FLAG_DF; cycles += 2; break;  /* STD */

	/* -------- Group 4/5: INC/DEC/CALL/JMP/PUSH -------- */
	case 0xFE: { /* Group 4 r/m8 (INC/DEC only) */
		modrm_t m = decode_modrm(pc);
		/* only /0 INC and /1 DEC are defined; /2-7 raise #UD */
		if (m.reg > 1) {
			cpu286_fault(pc, 6);
			break;
		}
		uint8_t val = read_rm8(pc, &m);
		switch (m.reg) {
		case 0: { /* INC r/m8 */
			uint16_t r = (uint16_t)val + 1;
			uint16_t save_cf = cpu->flags & FLAG_CF;
			flags_add8(cpu, val, 1, r);
			cpu->flags = (cpu->flags & ~FLAG_CF) | save_cf;
			write_rm8(pc, &m, (uint8_t)r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 1: { /* DEC r/m8 */
			uint16_t r = (uint16_t)val - 1;
			uint16_t save_cf = cpu->flags & FLAG_CF;
			flags_sub8(cpu, val, 1, r);
			cpu->flags = (cpu->flags & ~FLAG_CF) | save_cf;
			write_rm8(pc, &m, (uint8_t)r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		default:
			fprintf(stderr, "lilpc: bad FE /%d at %04X:%04X\n",
				m.reg, cpu->seg[SEG_CS].sel, cpu->ip);
			break;
		}
		break;
	}
	case 0xFF: { /* Group 5 r/m16 */
		modrm_t m = decode_modrm(pc);
		switch (m.reg) {
		case 0: { /* INC r/m16 */
			uint16_t val = read_rm16(pc, &m);
			uint32_t r = (uint32_t)val + 1;
			uint16_t save_cf = cpu->flags & FLAG_CF;
			flags_add16(cpu, val, 1, r);
			cpu->flags = (cpu->flags & ~FLAG_CF) | save_cf;
			write_rm16(pc, &m, (uint16_t)r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 1: { /* DEC r/m16 */
			uint16_t val = read_rm16(pc, &m);
			uint32_t r = (uint32_t)val - 1;
			uint16_t save_cf = cpu->flags & FLAG_CF;
			flags_sub16(cpu, val, 1, r);
			cpu->flags = (cpu->flags & ~FLAG_CF) | save_cf;
			write_rm16(pc, &m, (uint16_t)r);
			cycles += m.is_mem ? 7 : 2;
			break;
		}
		case 2: { /* CALL r/m16 (near indirect) */
			uint16_t target = read_rm16(pc, &m);
			push16(pc, cpu->ip);
			cpu->ip = target;
			cycles += m.is_mem ? 11 : 7;
			break;
		}
		case 3: { /* CALL m16:16 (far indirect) */
			if (!m.is_mem) {       /* a far pointer needs memory: #UD */
				cpu286_fault(pc, 6);
				break;
			}
			uint16_t off = read_mem16(pc, m.seg, m.ea);
			uint16_t seg = read_mem16(pc, m.seg, m.ea + 2);
			far_call(pc, seg, off);
			cycles += 16;
			break;
		}
		case 4: { /* JMP r/m16 (near indirect) */
			cpu->ip = read_rm16(pc, &m);
			cycles += m.is_mem ? 11 : 7;
			break;
		}
		case 5: { /* JMP m16:16 (far indirect) */
			if (!m.is_mem) {       /* a far pointer needs memory: #UD */
				cpu286_fault(pc, 6);
				break;
			}
			uint16_t off = read_mem16(pc, m.seg, m.ea);
			uint16_t seg = read_mem16(pc, m.seg, m.ea + 2);
			far_jump(pc, seg, off);
			cycles += 15;
			break;
		}
		case 6: /* PUSH r/m16 */
			push16(pc, read_rm16(pc, &m));
			cycles += m.is_mem ? 5 : 3;
			break;
		case 7: /* undefined on the 286: #UD */
			cpu286_fault(pc, 6);
			break;
		}
		break;
	}

	default: {
		/*
		 * An opcode the 286 does not define raises #UD (INT 6). Treating it
		 * as a NOP, as this once did, is not just imprecise: software that
		 * probes the CPU type by executing a 386-only opcode (such as the
		 * 64h-67h segment and size prefixes) and catching the fault would
		 * mistake the 286 for a 386 and then run code the 286 cannot execute.
		 */
		if (pc->debug & DBG_CPU) {
			uint32_t addr = cpu->seg[SEG_CS].base + cpu->ip - 1;
			fprintf(stderr, "lilpc: #UD opcode %02Xh at %04X:%04X bytes:",
				op, cpu->seg[SEG_CS].sel, cpu->ip - 1);
			for (int i = 0; i < 16; i++)
				fprintf(stderr, " %02X", bus_read8(&pc->bus, addr + i));
			fprintf(stderr, "\n");
		}
		cpu286_fault(pc, 6);
		break;
	}

	case_0x80: { /* aliased from 0x82 */
		modrm_t m = decode_modrm(pc);
		uint8_t a = read_rm8(pc, &m);
		uint8_t b = fetch_u8(pc);
		uint8_t r = alu8(cpu, m.reg, a, b);
		if (m.reg != 7) write_rm8(pc, &m, r);
		cycles += m.is_mem ? 7 : 3;
		break;
	}
	} /* end switch */

done:
	g_fault_armed = false;
	cpu->cycles += cycles;

	/* single-step trap */
	if (cpu->trap_after) {
		cpu->trap_after = 0;
		cpu286_interrupt(pc, 1);
		cycles += 23;
	}
	if (cpu->flags & FLAG_TF)
		cpu->trap_after = 1;

	return cycles;
}
