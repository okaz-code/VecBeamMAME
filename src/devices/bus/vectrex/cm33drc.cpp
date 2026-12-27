// license:BSD-3-Clause
// copyright-holders:okaz
/***************************************************************************

    ARM Cortex-M33 dynamic recompiler

    Translates straight-line pieces of code for the interpreter in cm33.cpp
    with MAME's universal machine language. The results have to be the same
    to the cycle, so the interpreter stays in charge of everything unusual:

    - Every few instructions a block compares the time left in the slice with
      what the next ones take at most. If it is not enough, it returns and the
      interpreter runs the rest.
    - A load or store outside of the SRAM, and any instruction not translated,
      runs in the interpreter as a single step in the middle of the block. The
      block goes on if nothing but the expected happened.
    - Each block compares the code it was made from with what is in memory now.

    All registers stay in memory; the back-ends reach them with one
    instruction because the cores are allocated in the near part of the cache.

***************************************************************************/

#include "emu.h"
#include "cm33drc.h"

#include "emuopts.h"

#include <bit>

using namespace uml;

namespace {

enum { ADD_ADD, ADD_SUB, ADD_RSB, ADD_ADC, ADD_SBC };
enum { FUSED_NONE, FUSED_CMP, FUSED_RESULT };
enum { FP_OTHER, FP_FROM_S32, FP_FROM_U32, FP_TO_S32, FP_TO_U32, FP_PAIR };

// the more frequent ones of what the interpreter decodes in exec_fp()
int fp_kind(uint32_t raw)
{
	uint16_t const h1 = raw, h2 = raw >> 16;
	if ((h1 & 0xffe0) == 0xec40 && (h1 & 15) != 15 && (h2 >> 12) != 15)
		return FP_PAIR;                         // two core registers and two singles
	if ((h1 & 0xffb0) != 0xeeb0 || BIT(h2, 8) || BIT(h2, 4) || !BIT(h2, 6))
		return FP_OTHER;
	switch (h1 & 15)
	{
	case 8: return BIT(h2, 7) ? FP_FROM_S32 : FP_FROM_U32;
	case 12: return BIT(h2, 7) ? FP_TO_U32 : FP_OTHER;
	case 13: return BIT(h2, 7) ? FP_TO_S32 : FP_OTHER;
	}
	return FP_OTHER;
}

} // anonymous namespace


/***************************************************************************
    set-up
***************************************************************************/

cm33_drc::cm33_drc(device_t &device) :
	m_cache(CACHE_BYTES), m_core{ nullptr, nullptr }, m_cores(0), m_ready(false),
	m_nblocks(0), m_nflush(0)
{
	m_cache.allocate_cache(device.machine().options().drc_rwx());
	m_exit = m_cache.alloc_near<uint32_t>();
	m_uml = std::make_unique<drcuml_state>(device, m_cache, 0, 2, 32, 1, MAX_INSNS * 4 + 16);
	m_init = m_uml->handle_alloc("init");
	for (int i = 0; i < 2; i++)
	{
		m_entry[i] = m_uml->handle_alloc(i ? "entry1" : "entry0");
		m_none[i] = m_uml->handle_alloc(i ? "none1" : "none0");
		m_count[i].resize(COUNTERS);
	}
}

cm33_drc::~cm33_drc()
{
	for (int i = 0; i < m_cores; i++)
		m_core[i]->~cm33_core();
}

cm33_core &cm33_drc::create_core(cm33_host &host)
{
	void *const p = m_cache.alloc_near(sizeof(cm33_core), std::align_val_t(alignof(cm33_core)));
	if (!p)
		throw emu_fatalerror("UVMC2: no room for the cores in the code cache");
	m_core[m_cores] = new (p) cm33_core(host, m_cores);
	m_core[m_cores]->set_jit(this);
	return *m_core[m_cores++];
}

void cm33_drc::flush()
{
	m_uml->reset();
	m_steps.clear();
	m_jumps.clear();
	for (auto &c : m_count)
		std::fill(c.begin(), c.end(), 0);
	try
	{
		drcuml_block &init = m_uml->begin_block(8);
		init.append().handle(*m_init);
		init.append().setfmod(ROUND_ROUND);
		init.append().exit(EXIT_LEFT);
		init.end();
		for (int i = 0; i < m_cores; i++)
		{
			drcuml_block &b = m_uml->begin_block(16);
			b.append().handle(*m_none[i]);
			b.append().getexp(I0);
			b.append().mov(mem(&m_core[i]->m_npc), I0);
			b.append().exit(EXIT_NONE);
			b.append().handle(*m_entry[i]);
			b.append().hashjmp(i, mem(&m_core[i]->m_npc), *m_none[i]);
			b.end();
		}
	}
	catch (drcuml_block::abort_compilation &)
	{
		throw emu_fatalerror("UVMC2: cannot generate code");
	}
	m_uml->execute(*m_init);
	m_ready = true;
	m_nflush++;
}

cm33_jit::result cm33_drc::execute(cm33_core &core)
{
	if (UNEXPECTED(!m_ready))
		flush();
	int const id = core.m_id;
	while (true)
	{
		int const e = m_uml->execute(*m_entry[id]);
		if (e == EXIT_LEFT)
			return LEFT;
		if (e == EXIT_TAIL || core.m_icount <= 0)
			return TAIL;
		uint8_t &n = m_count[id][(core.m_npc >> 1) & (COUNTERS - 1)];
		if (++n < HOT || !core.fetch_region(core.m_npc))
			return NONE;
		n = 0;
		compile(core, core.m_npc);
	}
}


/***************************************************************************
    called from generated code
***************************************************************************/

void cm33_drc::run_step(void *param)
{
	step const &s = *reinterpret_cast<step const *>(param);
	cm33_core &c = *s.core;
	uint32_t const stores = c.m_stores;
	c.m_icount -= s.spent;
	c.m_ninstr += s.done;
	c.m_npc = s.pc;
	c.m_it = s.it;
	int const before = c.m_icount;
	c.interpret<cm33_core::RUN_ONE>();
	if (EXPECTED(c.m_npc == s.npc && c.m_icount == before - s.cost && !c.m_attn && !c.m_sleeping && c.m_running))
	{
		c.m_icount = before + s.spent;
		c.m_ninstr -= s.done + 1;
		c.m_it = 0;
		if (s.counted)
			c.m_stores = stores;
		*s.exit = 0;
	}
	else
	{
		c.m_stores += s.stores;
		*s.exit = 1;
	}
}

void cm33_drc::run_idle(void *param)
{
	jump const &j = *reinterpret_cast<jump const *>(param);
	j.core->m_pc = j.pc;
	j.core->idle_loop(j.target);
}


/***************************************************************************
    analysis
***************************************************************************/

bool cm33_drc::analyse(cm33_core &core, insn &i)
{
	dec const &d = i.d;
	i.cost = 1;
	i.use = i.set = 0;
	i.native = true;
	i.ends = false;
	i.sf = (d.s & (i.it ? 1 : 3)) != 0;
	bool const flags = i.sf;
	bool nopc = true;                           // register 15 as a destination would be odd: leave it alone

	switch (d.op)
	{
#define DP(n) case cm33_core::OP_##n##_I: case cm33_core::OP_##n##_R: case cm33_core::OP_##n##_S
#define IS_S(n) (d.op == cm33_core::OP_##n##_S)
	DP(AND): DP(BIC): DP(ORR): DP(ORN): DP(EOR): DP(MOV): DP(MVN): DP(TST): DP(TEQ):
		{
			bool const test = (d.op >= cm33_core::OP_TST_I);
			int const form = (d.op - cm33_core::OP_AND_I) % 3;
			if (flags || test)
			{
				i.set = FL_NZ;
				if ((form == 0 && d.sh) || (form == 2 && (d.ra || d.sh == cm33_core::RRX)))
					i.set |= FL_C;
			}
			if (form == 2 && d.sh == cm33_core::RRX)
				i.use = FL_C;
			nopc = !test;
		}
		break;
	DP(ADD): DP(SUB): DP(RSB):
		if (flags) i.set = FL_ALL;
		if ((IS_S(ADD) || IS_S(SUB) || IS_S(RSB)) && d.sh == cm33_core::RRX) i.use = FL_C;
		break;
	DP(ADC): DP(SBC):
		if (flags) i.set = FL_ALL;
		i.use = FL_C;
		break;
	DP(CMP): DP(CMN):
		i.set = FL_ALL;
		if ((IS_S(CMP) || IS_S(CMN)) && d.sh == cm33_core::RRX) i.use = FL_C;
		nopc = false;
		break;
#undef DP
#undef IS_S

	case cm33_core::OP_SHIFT: i.native = !flags; if (flags) i.use = FL_ALL; break;
	case cm33_core::OP_MUL: if (flags) i.set = FL_NZ; break;
	case cm33_core::OP_MLA: case cm33_core::OP_MLS: case cm33_core::OP_MOVT:
	case cm33_core::OP_SXTB: case cm33_core::OP_SXTH: case cm33_core::OP_UXTB: case cm33_core::OP_UXTH:
	case cm33_core::OP_REV: case cm33_core::OP_REV16: case cm33_core::OP_REVSH: case cm33_core::OP_CLZ:
	case cm33_core::OP_UBFX: case cm33_core::OP_SBFX: case cm33_core::OP_BFI:
	case cm33_core::OP_SMULL: case cm33_core::OP_UMULL: case cm33_core::OP_SMLAL: case cm33_core::OP_UMLAL:
		break;
	case cm33_core::OP_SDIV: case cm33_core::OP_UDIV: i.cost = 6; break;
	case cm33_core::OP_IT: case cm33_core::OP_NOP: nopc = false; break;

	case cm33_core::OP_ADDPC: case cm33_core::OP_MOVPC: case cm33_core::OP_BX: case cm33_core::OP_BLX:
	case cm33_core::OP_B: case cm33_core::OP_BL:
		i.cost = 2; i.ends = true; nopc = false;
		break;
	case cm33_core::OP_BCC: i.use = FL_ALL; i.ends = true; nopc = false; break;
	case cm33_core::OP_CBZ: case cm33_core::OP_CBNZ: i.ends = true; nopc = false; break;
	case cm33_core::OP_TBB: case cm33_core::OP_TBH: i.cost = 3; i.ends = true; nopc = false; break;

#define LS(n) case cm33_core::OP_##n##_I: case cm33_core::OP_##n##_R: case cm33_core::OP_##n##_W
	LS(LDR): case cm33_core::OP_LDRLIT:
		i.cost = 2;
		if (d.rd == 15) { i.cost = 3; i.ends = true; nopc = false; }
		break;
	LS(LDRH): LS(LDRB): LS(LDRSH): LS(LDRSB): i.cost = 2; break;
	LS(STR): LS(STRH): LS(STRB): break;
#undef LS
	case cm33_core::OP_LDM:
		i.cost = 1 + std::popcount(d.imm);
		nopc = false;
		if (BIT(d.imm, 15)) { i.cost++; i.ends = true; }
		i.native = d.imm != 0;
		break;
	case cm33_core::OP_STM: i.cost = 1 + std::popcount(d.imm); nopc = false; i.native = d.imm != 0 && !BIT(d.imm, 15); break;
	case cm33_core::OP_LDRD: i.cost = 3; i.native = d.ra != 15 && d.rn != 16; break;
	case cm33_core::OP_STRD: i.cost = 2; i.native = d.ra != 15 && d.rn != 16; break;
	case cm33_core::OP_LDREX: case cm33_core::OP_LDA: i.cost = 2; i.native = false; break;

	case cm33_core::OP_VLDR: i.cost = 1 + d.ra; nopc = false; break;
	case cm33_core::OP_VSTR: nopc = false; break;
	case cm33_core::OP_VLDM: case cm33_core::OP_VSTM: i.cost = 1 + d.imm; nopc = false; i.native = d.imm != 0 && d.imm <= 32; break;
	case cm33_core::OP_VMUL: case cm33_core::OP_VADD: case cm33_core::OP_VSUB: case cm33_core::OP_VMOV:
	case cm33_core::OP_VABS: case cm33_core::OP_VNEG: case cm33_core::OP_VMOVI: case cm33_core::OP_VCMP: case cm33_core::OP_VCMPZ:
		nopc = false;
		break;
	case cm33_core::OP_VMLA: case cm33_core::OP_VMLS: i.cost = 3; nopc = false; break;
	case cm33_core::OP_VFMA: case cm33_core::OP_VFMS: i.cost = 3; nopc = false; i.native = false; break;
	case cm33_core::OP_VDIV: case cm33_core::OP_VSQRT: i.cost = 14; nopc = false; break;
	case cm33_core::OP_VMOV_SR: case cm33_core::OP_VMOV_RS: break;
	case cm33_core::OP_FP:
		nopc = false;
		if (fp_kind(d.raw) == FP_OTHER)
		{
			i.native = false;
			i.use = FL_ALL;
		}
		break;
	case cm33_core::OP_VMRS_APSR: i.set = FL_ALL; nopc = false; break;

	default:
		i.native = false;
		i.use = FL_ALL;
		break;
	}

	// what may change the flow in the interpreter
	switch (d.op)
	{
	case cm33_core::OP_UNDEF: case cm33_core::OP_SVC: case cm33_core::OP_BKPT: case cm33_core::OP_WFI:
	case cm33_core::OP_WFE: case cm33_core::OP_CPS: case cm33_core::OP_MSR:
		i.ends = true;
		break;
	}
	if (nopc && d.rd == 15)
	{
		i.native = false;
		i.use = FL_ALL;
	}
	if (i.it)
		i.use |= FL_ALL;
	return true;
}


/***************************************************************************
    translation
***************************************************************************/

void cm33_drc::compile(cm33_core &core, uint32_t pc)
{
	for (int tries = 0; ; tries++)
	{
		try
		{
			drcuml_block &block = m_uml->begin_block(4096);
			generate(block, core, pc);
			block.end();
			m_nblocks++;
			return;
		}
		catch (drcuml_block::abort_compilation &)
		{
			if (tries)
				throw emu_fatalerror("UVMC2: code at %08x does not fit into the cache", pc);
			flush();
		}
	}
}

#define UML(...) m_b->append().__VA_ARGS__

inline parameter cm33_drc::r(int n) const { return (n == 15) ? parameter(m_pc + 4) : mem(&m_c->m_r[n]); }
inline parameter cm33_drc::s(int n) const { return mem(&m_c->m_s[n].u); }

void cm33_drc::generate(drcuml_block &block, cm33_core &core, uint32_t pc)
{
	m_b = &block;
	m_c = &core;
	m_spent = m_done = m_stores = 0;
	m_label = 1;
	m_fused = FUSED_NONE;
	m_fpu = false;
	m_slow.clear();

	// decode
	insn list[MAX_INSNS + 4];
	int n = 0;
	uint32_t at = pc, it = 0;
	while (n < MAX_INSNS || (it && n < MAX_INSNS + 4))
	{
		if (at - core.m_fbase >= core.m_fsize - 4)
			break;
		insn &i = list[n];
		uint32_t raw;
		memcpy(&raw, core.m_fptr + (at - core.m_fbase), 4);
		core.decode(i.d, at, raw);
		i.it = it;
		analyse(core, i);
		at += i.d.len;
		n++;
		if (it)
			it = (it & 7) ? (it & 0xe0) | ((it << 1) & 0x1f) : 0;
		if (i.d.op == cm33_core::OP_IT)
			it = i.d.imm;
		if (i.ends)
			break;
	}
	uint32_t const end = at;

	// which flags are looked at before they are set again; all, after the end
	uint8_t live = FL_ALL;
	for (int k = n - 1; k >= 0; k--)
	{
		insn &i = list[k];
		i.live = live & i.set;
		if (!i.it)
			live &= ~i.set;
		live |= i.use;
	}

	UML(hash(core.m_id, pc));
	code_label const stale = label();
	struct tail { code_label l; uint32_t pc; int spent, done, stores; };
	std::vector<tail> tails;

	int next = 0;
	for (int k = 0; k < n; k++)
	{
		insn const &i = list[k];
		m_pc = i.d.pc;
		if (k == next)
		{
			// the interpreter looks at the time before each instruction, so the last one may overrun
			int e = k, need = m_spent;
			while (true)
			{
				bool const last = e + 1 >= n || (e + 1 - k >= CHUNK && !list[e + 1].it);
				if (last)
					break;
				need += list[e++].cost;
			}
			next = e + 1;
			tails.push_back(tail{ label(), i.d.pc, m_spent, m_done, m_stores });
			UML(cmp(mem(&core.m_icount), need));
			UML(jmp(COND_LE, tails.back().l));
			if (!k)
			{
				const uint8_t *const p = core.m_fptr + (pc - core.m_fbase);
				uint32_t o = 0;
				uint32_t const len = end - pc;
				for ( ; len - o >= 8; o += 8)
				{
					uint64_t v;
					memcpy(&v, p + o, 8);
					UML(dload(I0, p + o, 0, SIZE_QWORD, SCALE_x1));
					UML(dcmp(I0, v));
					UML(jmp(COND_NZ, stale));
				}
				if (len - o >= 4)
				{
					uint32_t v;
					memcpy(&v, p + o, 4);
					UML(load(I0, p + o, 0, SIZE_DWORD, SCALE_x1));
					UML(cmp(I0, v));
					UML(jmp(COND_NZ, stale));
					o += 4;
				}
				if (len - o >= 2)
				{
					UML(load(I0, p + o, 0, SIZE_WORD, SCALE_x1));
					UML(cmp(I0, p[o] | (p[o + 1] << 8)));
					UML(jmp(COND_NZ, stale));
				}
			}
		}

		code_label skip = 0, join = 0;
		if (i.it && (i.it >> 5) != 7)
		{
			skip = label();
			emit_skip_unless(i.it >> 4, skip);
			m_fused = FUSED_NONE;
		}
		if (i.native)
			emit(i);
		else
			emit_step(i);
		if (skip)
		{
			if (i.ends)
			{
				if (!i.native)
				{
					m_done++;
					emit_goto(i.d.pc + i.d.len, i.cost);
					m_done--;
				}
				// not taken: one cycle, and on with the next instruction
				UML(label(skip));
				int const cost = m_spent;
				m_spent += 1;
				m_done++;
				emit_goto(i.d.pc + i.d.len, 0);
				m_spent = cost;
				m_done--;
			}
			else if (i.cost > 1)
			{
				join = label();
				UML(jmp(join));
				UML(label(skip));
				UML(add(mem(&core.m_icount), mem(&core.m_icount), i.cost - 1));
				UML(label(join));
			}
			else
				UML(label(skip));
			m_fused = FUSED_NONE;
			m_fpu = false;
		}
		m_spent += i.cost;
		m_done++;
	}
	if (!list[n - 1].ends || !list[n - 1].native)
	{
		if (it)
			UML(mov(mem(&core.m_it), it));
		emit_goto(end, 0);
	}

	// out of line
	for (slow const &s : m_slow)
	{
		UML(label(s.from));
		UML(callc(run_step, s.s));
		UML(cmp(mem(m_exit), 0));
		UML(jmp(COND_Z, s.to));
		UML(exit(EXIT_LEFT));
	}
	for (tail const &t : tails)
	{
		UML(label(t.l));
		m_spent = t.spent;
		m_done = t.done;
		m_stores = t.stores;
		emit_exit(t.pc, EXIT_TAIL);
	}
	UML(label(stale));
	m_spent = m_done = m_stores = 0;
	emit_exit(pc, EXIT_STALE);
}

void cm33_drc::emit_commit(int extra)
{
	if (m_spent + extra)
		UML(sub(mem(&m_c->m_icount), mem(&m_c->m_icount), m_spent + extra));
	if (m_done)
		UML(dadd(mem(&m_c->m_ninstr), mem(&m_c->m_ninstr), m_done));
	if (m_stores)
		UML(add(mem(&m_c->m_stores), mem(&m_c->m_stores), m_stores));
}

void cm33_drc::emit_exit(uint32_t pc, int code)
{
	emit_commit(0);
	UML(mov(mem(&m_c->m_npc), pc));
	UML(exit(code));
}

void cm33_drc::emit_goto(uint32_t target, int extra)
{
	emit_commit(extra);
	UML(hashjmp(m_c->m_id, target, *m_none[m_c->m_id]));
}

// to the address in I2
void cm33_drc::emit_goto_dynamic(int extra)
{
	UML(_and(I2, I2, ~uint32_t(1)));
	emit_commit(extra);
	UML(hashjmp(m_c->m_id, I2, *m_none[m_c->m_id]));
}

cm33_drc::step *cm33_drc::new_step(insn const &i, bool slow)
{
	// the slow way of a branch never comes back
	m_steps.push_back(step{ m_c, i.d.pc, i.d.pc + i.d.len, i.it, m_spent, m_done, m_stores,
			(slow && i.ends) ? -1 : i.cost, slow && !i.it, m_exit });
	return &m_steps.back();
}

void cm33_drc::emit_step(insn const &i)
{
	UML(callc(run_step, new_step(i, false)));
	UML(cmp(mem(m_exit), 0));
	code_label const go = label();
	UML(jmp(COND_Z, go));
	UML(exit(EXIT_LEFT));
	UML(label(go));
	if (i.set || i.use)
		m_fused = FUSED_NONE;
}

// if the condition holds, this instruction is one for the interpreter
void cm33_drc::emit_slow(insn const &i, condition_t cond)
{
	// all slow ways of one instruction come back to the same place, set by emit()
	if (m_slow.empty() || m_slow.back().s->pc != i.d.pc)
		m_slow.push_back(slow{ label(), label(), new_step(i, true) });
	UML(jmp(cond, m_slow.back().from));
}

// I0 = address: I1 = offset into the SRAM
void cm33_drc::emit_range(insn const &i, int bytes)
{
	UML(sub(I1, I0, cm33_host::SRAM_BASE));
	UML(cmp(I1, cm33_host::SRAM_SIZE - ((bytes > 4) ? bytes - 1 : 0)));
	emit_slow(i, COND_AE);
}

void cm33_drc::emit_stores(insn const &i, int n)
{
	if (i.it)
		UML(add(mem(&m_c->m_stores), mem(&m_c->m_stores), n));
	else
		m_stores += n;
}

void cm33_drc::emit_fpu()
{
	if (!m_fpu)
		UML(_or(mem(&m_c->m_control), mem(&m_c->m_control), 4));
	m_fpu = true;
}

// leave for the label if the condition does not hold
void cm33_drc::emit_skip_unless(int c, code_label l)
{
	bool const inv = BIT(c, 0);
	c >>= 1;
	auto const go = [this, l, inv] (condition_t yes, condition_t no) { UML(jmp(inv ? yes : no, l)); };
	if (m_fused == FUSED_CMP)
	{
		UML(cmp(I3, I4));
		switch (c)
		{
		case 0: go(COND_Z, COND_NZ); return;
		case 1: go(COND_NC, COND_C); return;    // (carry is the opposite of borrow)
		case 2: go(COND_S, COND_NS); return;
		case 3: go(COND_V, COND_NV); return;
		case 4: go(COND_A, COND_BE); return;
		case 5: go(COND_GE, COND_L); return;
		case 6: go(COND_G, COND_LE); return;
		}
	}
	parameter const fz = mem(&m_c->m_fz), fc = mem(&m_c->m_fc), fn = mem(&m_c->m_fn), fv = mem(&m_c->m_fv);
	switch (c)
	{
	case 0: if (m_fused == FUSED_RESULT) UML(cmp(I3, 0)); else UML(cmp(fz, 0)); go(COND_Z, COND_NZ); break;
	case 1: UML(cmp(fc, 0)); go(COND_NZ, COND_Z); break;
	case 2: if (m_fused == FUSED_RESULT) UML(cmp(I3, 0)); else UML(cmp(fn, 0)); go(COND_S, COND_NS); break;
	case 3: UML(cmp(fv, 0)); go(COND_S, COND_NS); break;
	case 4:                                     // C and not Z
		if (!inv)
		{
			UML(cmp(fc, 0)); UML(jmp(COND_Z, l));
			UML(cmp(fz, 0)); UML(jmp(COND_Z, l));
		}
		else
		{
			code_label const stay = label();
			UML(cmp(fc, 0)); UML(jmp(COND_Z, stay));
			UML(cmp(fz, 0)); UML(jmp(COND_NZ, l));
			UML(label(stay));
		}
		break;
	case 5:
		UML(_xor(I0, fn, fv));
		UML(cmp(I0, 0));
		go(COND_NS, COND_S);
		break;
	case 6:                                     // not Z, and N = V
		UML(_xor(I0, fn, fv));
		if (!inv)
		{
			UML(cmp(fz, 0)); UML(jmp(COND_Z, l));
			UML(cmp(I0, 0)); UML(jmp(COND_S, l));
		}
		else
		{
			code_label const stay = label();
			UML(cmp(fz, 0)); UML(jmp(COND_Z, stay));
			UML(cmp(I0, 0)); UML(jmp(COND_NS, l));
			UML(label(stay));
		}
		break;
	case 7: if (inv) UML(jmp(l)); break;
	}
}

// What idle_loop() does for a branch back, without the call where that cannot come to anything: the account of
// time and instructions is up to date already
void cm33_drc::emit_backward(uint32_t pc, uint32_t target)
{
	cm33_core &c = *m_c;
	if (pc - target > 512)
		return;
	uint32_t const keep = c.m_pc;
	c.m_pc = pc;
	c.m_w = cm33_core::wait_info();
	bool const wait = target - c.m_fbase < c.m_fsize && c.find_wait(target, target, 0, 0, 0);
	c.m_pc = keep;
	if (!wait && pc - target > 64)
		return;
	m_jumps.push_back(jump{ &c, pc, target });
	if (wait)
	{
		UML(callc(run_idle, &m_jumps.back()));
		return;
	}
	code_label const first = label(), done = label();
	UML(mov(I0, mem(&c.m_stores)));
	UML(cmp(mem(&c.m_loop_pc), pc));
	UML(jmp(COND_NZ, first));
	UML(cmp(mem(&c.m_loop_stores), I0));
	UML(jmp(COND_NZ, first));
	UML(callc(run_idle, &m_jumps.back()));
	UML(jmp(done));
	UML(label(first));
	UML(mov(mem(&c.m_loop_pc), pc));
	UML(mov(mem(&c.m_loop_stores), I0));
	UML(mov(mem(&c.m_loop_valid), 0));
	UML(mov(mem(&c.m_loop_whole), 1));
	UML(label(done));
}

void cm33_drc::emit_logic_flags(insn const &i, parameter res)
{
	if (!(i.set & FL_NZ))
		return;
	UML(mov(I3, res));
	if (i.live & FL_NZ)
	{
		UML(mov(mem(&m_c->m_fn), I3));
		UML(mov(mem(&m_c->m_fz), I3));
	}
	m_fused = FUSED_RESULT;
}

// dst = a + b, a - b and so on, with flags if the instruction sets them. a and b may be I0 and I1.
void cm33_drc::emit_add(insn const &i, parameter dst, parameter a, parameter b, int kind)
{
	bool const none = dst.is_int_register();    // (a comparison)
	parameter const fc = mem(&m_c->m_fc);
	if (!i.set)
	{
		switch (kind)
		{
		case ADD_ADD: UML(add(dst, a, b)); break;
		case ADD_SUB: UML(sub(dst, a, b)); break;
		case ADD_RSB: UML(sub(dst, b, a)); break;
		case ADD_ADC: UML(add(I2, a, b)); UML(add(dst, I2, fc)); break;
		case ADD_SBC: UML(sub(I2, a, b)); UML(sub(I2, I2, 1)); UML(add(dst, I2, fc)); break;
		}
		return;
	}
	bool const rsb = kind == ADD_RSB;
	UML(mov(I3, rsb ? b : a));
	UML(mov(I4, rsb ? a : b));
	bool const need = !none || i.live;
	if (!need)
	{
		m_fused = FUSED_NONE;
		return;
	}
	switch (kind)
	{
	case ADD_ADD: UML(add(I2, I3, I4)); break;
	case ADD_SUB: case ADD_RSB: UML(sub(I2, I3, I4)); break;
	case ADD_ADC: UML(carry(fc, 0)); UML(addc(I2, I3, I4)); break;
	case ADD_SBC: UML(_xor(I4, I4, ~uint32_t(0))); UML(carry(fc, 0)); UML(addc(I2, I3, I4)); break;
	}
	if (i.live & FL_C)
		UML(set((kind == ADD_SUB || rsb) ? COND_NC : COND_C, fc));
	if (i.live & FL_V)
	{
		// V in bit 31, the others the same as the interpreter leaves there
		UML(_xor(I0, I3, I4));
		if (rsb)
		{
			UML(_xor(I1, I4, I2));
			UML(_xor(I1, I1, ~uint32_t(0)));
		}
		else
			UML(_xor(I1, I3, I2));
		if (kind != ADD_SUB && !rsb)
			UML(_xor(I0, I0, ~uint32_t(0)));
		UML(_and(mem(&m_c->m_fv), I0, I1));
	}
	if (i.live & FL_NZ)
	{
		UML(mov(mem(&m_c->m_fn), I2));
		UML(mov(mem(&m_c->m_fz), I2));
	}
	if (!none)
		UML(mov(dst, I2));
	if (kind == ADD_SUB || rsb)
		m_fused = FUSED_CMP;
	else
	{
		UML(mov(I3, I2));
		m_fused = FUSED_RESULT;
	}
}

// I1 = shifted rm, I2 = carry out
void cm33_drc::emit_shift(dec const &d, bool carry)
{
	parameter const v = r(d.rm);
	int const n = d.ra;
	if (d.sh == cm33_core::RRX)
	{
		UML(shl(I2, mem(&m_c->m_fc), 31));
		UML(shr(I1, v, 1));
		UML(_or(I1, I1, I2));
		if (carry)
			UML(_and(I2, v, 1));
		return;
	}
	if (!n)
	{
		UML(mov(I1, v));
		return;
	}
	if (carry)
		UML(bfxu(I2, v, (d.sh == cm33_core::LSL) ? 32 - n : n - 1, 1));
	switch (d.sh)
	{
	case cm33_core::LSL: if (n > 31) UML(mov(I1, 0)); else UML(shl(I1, v, n)); break;
	case cm33_core::LSR: if (n > 31) UML(mov(I1, 0)); else UML(shr(I1, v, n)); break;
	case cm33_core::ASR: UML(sar(I1, v, std::min(n, 31))); break;
	default: UML(ror(I1, v, n)); break;
	}
}

void cm33_drc::emit(insn const &i)
{
	dec const &d = i.d;
	cm33_core &c = *m_c;
	parameter const rd = r(d.rd), rn = r((d.rn == 16) ? 0 : d.rn), rm = r(d.rm & 15), ra = r(d.ra & 15);
	uint8_t *const sram = c.m_sram;
	parameter const fc = mem(&c.m_fc);

	// come back here from the interpreter
	auto const resume = [this, &i] ()
	{
		if (!m_slow.empty() && m_slow.back().s->pc == i.d.pc)
			UML(label(m_slow.back().to));
	};

	switch (d.op)
	{
#define DP(n) case cm33_core::OP_##n##_I: case cm33_core::OP_##n##_R: case cm33_core::OP_##n##_S
	DP(AND): DP(BIC): DP(ORR): DP(ORN): DP(EOR): DP(MOV): DP(MVN): DP(TST): DP(TEQ):
		{
			int const form = (d.op - cm33_core::OP_AND_I) % 3;
			int const op = d.op - form;
			bool const test = op >= cm33_core::OP_TST_I;
			parameter b = rm;
			if (form == 0)
				b = d.imm;
			else if (form == 2)
			{
				emit_shift(d, (i.live & FL_C) != 0);
				b = I1;
			}
			bool const flags = i.set != 0;
			parameter const dst = (flags || test) ? parameter(I3) : rd;
			switch (op)
			{
			case cm33_core::OP_AND_I: case cm33_core::OP_TST_I: UML(_and(dst, rn, b)); break;
			case cm33_core::OP_BIC_I:
				if (form == 0)
					UML(_and(dst, rn, ~d.imm));
				else
				{
					UML(_xor(I1, b, ~uint32_t(0)));
					UML(_and(dst, rn, I1));
				}
				break;
			case cm33_core::OP_ORR_I: UML(_or(dst, rn, b)); break;
			case cm33_core::OP_ORN_I:
				if (form == 0)
					UML(_or(dst, rn, ~d.imm));
				else
				{
					UML(_xor(I1, b, ~uint32_t(0)));
					UML(_or(dst, rn, I1));
				}
				break;
			case cm33_core::OP_EOR_I: case cm33_core::OP_TEQ_I: UML(_xor(dst, rn, b)); break;
			case cm33_core::OP_MOV_I: UML(mov(dst, b)); break;
			case cm33_core::OP_MVN_I: if (form == 0) UML(mov(dst, ~d.imm)); else UML(_xor(dst, b, ~uint32_t(0))); break;
			}
			if (flags)
			{
				emit_logic_flags(i, I3);
				if (i.live & FL_C)
				{
					if (form == 0)
						UML(mov(fc, d.imm >> 31));
					else
						UML(mov(fc, I2));
				}
				if (!test)
					UML(mov(rd, I3));
			}
		}
		break;

#define ARITH(n, kind, dst) \
	case cm33_core::OP_##n##_I: emit_add(i, dst, rn, d.imm, kind); break; \
	case cm33_core::OP_##n##_R: emit_add(i, dst, rn, rm, kind); break; \
	case cm33_core::OP_##n##_S: emit_shift(d, false); emit_add(i, dst, rn, I1, kind); break;
	ARITH(ADD, ADD_ADD, rd)
	ARITH(SUB, ADD_SUB, rd)
	ARITH(RSB, ADD_RSB, rd)
	ARITH(ADC, ADD_ADC, rd)
	ARITH(SBC, ADD_SBC, rd)
	ARITH(CMP, ADD_SUB, I2)
	ARITH(CMN, ADD_ADD, I2)
#undef ARITH
#undef DP

	case cm33_core::OP_SHIFT:
		UML(_and(I1, rm, 0xff));
		if (d.sh == cm33_core::ROR)
		{
			UML(_and(I1, I1, 31));
			UML(ror(rd, rn, I1));
			break;
		}
		UML(mov(I0, rn));
		if (d.sh == cm33_core::ASR)
		{
			UML(cmp(I1, 31));
			UML(mov(COND_A, I1, 31));
			UML(sar(rd, I0, I1));
			break;
		}
		if (d.sh == cm33_core::LSL)
			UML(shl(I0, I0, I1));
		else
			UML(shr(I0, I0, I1));
		UML(mov(I2, 0));
		UML(cmp(I1, 31));
		UML(mov(COND_A, I0, I2));
		UML(mov(rd, I0));
		break;

	case cm33_core::OP_MUL:
		UML(mululw(I0, rn, rm));
		UML(mov(rd, I0));
		emit_logic_flags(i, I0);
		break;
	case cm33_core::OP_MLA:
		UML(mululw(I0, rn, rm));
		UML(add(rd, I0, ra));
		break;
	case cm33_core::OP_MLS:
		UML(mululw(I0, rn, rm));
		UML(sub(rd, ra, I0));
		break;
	case cm33_core::OP_MOVT:
		UML(_and(I0, rd, 0xffff));
		UML(_or(rd, I0, d.imm));
		break;
	case cm33_core::OP_SMULL: UML(muls(I0, I1, rn, rm)); UML(mov(ra, I0)); UML(mov(rd, I1)); break;
	case cm33_core::OP_UMULL: UML(mulu(I0, I1, rn, rm)); UML(mov(ra, I0)); UML(mov(rd, I1)); break;
	case cm33_core::OP_SMLAL:
	case cm33_core::OP_UMLAL:
		if (d.op == cm33_core::OP_SMLAL)
			UML(muls(I0, I1, rn, rm));
		else
			UML(mulu(I0, I1, rn, rm));
		UML(add(I0, I0, ra));
		UML(addc(I1, I1, rd));
		UML(mov(ra, I0));
		UML(mov(rd, I1));
		break;
	case cm33_core::OP_SDIV:
	case cm33_core::OP_UDIV:
		{
			code_label const zero = label(), done = label();
			UML(mov(I0, rn));
			UML(mov(I1, rm));
			UML(mov(I2, 0));
			UML(cmp(I1, 0));
			UML(jmp(COND_Z, zero));
			if (d.op == cm33_core::OP_SDIV)
			{
				code_label const ok = label();
				UML(cmp(I1, ~uint32_t(0)));
				UML(jmp(COND_NZ, ok));
				UML(sub(I2, 0, I0));
				UML(jmp(done));
				UML(label(ok));
				UML(divs(I2, I2, I0, I1));
			}
			else
				UML(divu(I2, I2, I0, I1));
			UML(label(done));
			UML(label(zero));
			UML(mov(rd, I2));
		}
		break;

	case cm33_core::OP_SXTB: case cm33_core::OP_SXTH: case cm33_core::OP_UXTB: case cm33_core::OP_UXTH:
		{
			parameter v = rm;
			if (d.ra)
			{
				UML(ror(I0, rm, d.ra));
				v = I0;
			}
			if (d.op == cm33_core::OP_SXTB) UML(sext(I0, v, SIZE_BYTE));
			else if (d.op == cm33_core::OP_SXTH) UML(sext(I0, v, SIZE_WORD));
			else UML(_and(I0, v, (d.op == cm33_core::OP_UXTB) ? 0xff : 0xffff));
			if (d.rn == 15)
				UML(mov(rd, I0));
			else
				UML(add(rd, I0, rn));
		}
		break;
	case cm33_core::OP_REV: UML(bswap(I0, rm)); UML(mov(rd, I0)); break;
	case cm33_core::OP_REV16: UML(bswap(I0, rm)); UML(ror(I0, I0, 16)); UML(mov(rd, I0)); break;
	case cm33_core::OP_REVSH: UML(bswap(I0, rm)); UML(sar(I0, I0, 16)); UML(mov(rd, I0)); break;
	case cm33_core::OP_CLZ: UML(lzcnt(I0, rm)); UML(mov(rd, I0)); break;
	case cm33_core::OP_UBFX:
		UML(shr(I0, rn, d.sh));
		UML(_and(rd, I0, make_bitmask<uint32_t>(d.ra)));
		break;
	case cm33_core::OP_SBFX:
		UML(shl(I0, rn, (32 - d.sh - d.ra) & 31));
		UML(sar(rd, I0, 32 - d.ra));
		break;
	case cm33_core::OP_BFI:
		UML(_and(I0, rd, ~d.imm));
		if (d.rn != 15)
		{
			UML(shl(I1, rn, d.sh));
			UML(_and(I1, I1, d.imm));
			UML(_or(I0, I0, I1));
		}
		UML(mov(rd, I0));
		break;
	case cm33_core::OP_NOP: case cm33_core::OP_IT: break;

	// branches: the last instruction of a block
	case cm33_core::OP_ADDPC: UML(add(I2, rm, d.pc + 4)); m_done++; emit_goto_dynamic(2); m_done--; break;
	case cm33_core::OP_MOVPC: UML(mov(I2, rm)); m_done++; emit_goto_dynamic(2); m_done--; break;
	case cm33_core::OP_BLX: UML(mov(I2, rm)); UML(mov(r(14), (d.pc + d.len) | 1)); m_done++; emit_goto_dynamic(2); m_done--; break;
	case cm33_core::OP_BX:
		UML(mov(I2, rm));
		UML(cmp(I2, 0xff000000));
		emit_slow(i, COND_AE);
		m_done++;
		emit_goto_dynamic(2);
		m_done--;
		resume();
		break;
	case cm33_core::OP_BL: UML(mov(r(14), (d.pc + d.len) | 1)); m_done++; emit_goto(d.imm, 2); m_done--; break;
	case cm33_core::OP_B:
	case cm33_core::OP_BCC:
	case cm33_core::OP_CBZ:
	case cm33_core::OP_CBNZ:
		{
			code_label const no = label();
			if (d.op == cm33_core::OP_BCC)
				emit_skip_unless(d.ra, no);
			else if (d.op != cm33_core::OP_B)
			{
				UML(cmp(rn, 0));
				UML(jmp((d.op == cm33_core::OP_CBZ) ? COND_NZ : COND_Z, no));
			}
			m_done++;
			emit_commit(2);
			if ((d.op == cm33_core::OP_B || d.op == cm33_core::OP_BCC) && d.imm <= d.pc)
				emit_backward(d.pc, d.imm);
			UML(hashjmp(c.m_id, d.imm, *m_none[c.m_id]));
			UML(label(no));
			if (d.op != cm33_core::OP_B)
				emit_goto(d.pc + d.len, 1);
			m_done--;
		}
		break;
	case cm33_core::OP_TBB:
	case cm33_core::OP_TBH:
		{
			bool const half = d.op == cm33_core::OP_TBH;
			if (half)
			{
				UML(shl(I0, rm, 1));
				UML(add(I0, I0, rn));
			}
			else
				UML(add(I0, rn, rm));
			emit_range(i, 4);
			UML(load(I2, sram, I1, half ? SIZE_WORD : SIZE_BYTE, SCALE_x1));
			UML(shl(I2, I2, 1));
			UML(add(I2, I2, d.pc + 4));
			m_done++;
			emit_goto_dynamic(3);
			m_done--;
			resume();
		}
		break;

	// loads and stores
#define LS(n) case cm33_core::OP_##n##_I: case cm33_core::OP_##n##_R: case cm33_core::OP_##n##_W
	LS(LDR): LS(LDRH): LS(LDRB): LS(LDRSH): LS(LDRSB): LS(STR): LS(STRH): LS(STRB):
	case cm33_core::OP_LDRLIT:
		{
			bool const lit = d.op == cm33_core::OP_LDRLIT;
			int const form = lit ? 0 : (d.op - cm33_core::OP_LDR_I) % 3;
			int const op = lit ? int(cm33_core::OP_LDR_I) : d.op - form;
			bool const store = op >= cm33_core::OP_STR_I;
			bool const fixed = form == 0 && (lit || d.rn >= 15);
			operand_size const size = (op == cm33_core::OP_LDR_I || op == cm33_core::OP_STR_I) ? SIZE_DWORD :
					(op == cm33_core::OP_LDRB_I || op == cm33_core::OP_LDRSB_I || op == cm33_core::OP_STRB_I) ? SIZE_BYTE : SIZE_WORD;
			uint8_t *base = sram;
			parameter index = I1;
			if (fixed)
			{
				uint32_t const off = d.imm + ((!lit && d.rn == 15) ? d.pc + 4 : 0) - cm33_host::SRAM_BASE;
				if (off >= cm33_host::SRAM_SIZE)
				{
					emit_step(i);
					if (d.rd == 15)
					{
						m_done++;
						emit_goto(d.pc + d.len, i.cost);
						m_done--;
					}
					break;
				}
				base = sram + off;
				index = 0;
			}
			else
			{
				if (form == 1)
				{
					if (d.ra)
					{
						UML(shl(I0, rm, d.ra));
						UML(add(I0, I0, rn));
					}
					else
						UML(add(I0, rn, rm));
				}
				else if (form == 2 && !d.sh)
					UML(mov(I0, rn));
				else
					UML(add(I0, rn, d.imm));
				emit_range(i, 4);
			}
			if (store)
			{
				UML(store(base, index, rd, size, SCALE_x1));
				emit_stores(i, 1);
				if (form == 2)
					UML(add(rn, rn, d.imm));
			}
			else if (d.rd == 15)
			{
				UML(load(I2, base, index, SIZE_DWORD, SCALE_x1));
				UML(cmp(I2, 0xff000000));
				emit_slow(i, COND_AE);
				if (form == 2)
					UML(add(rn, rn, d.imm));
				m_done++;
				emit_goto_dynamic(3);
				m_done--;
			}
			else
			{
				if (op == cm33_core::OP_LDRSH_I || op == cm33_core::OP_LDRSB_I)
					UML(loads(I2, base, index, size, SCALE_x1));
				else
					UML(load(I2, base, index, size, SCALE_x1));
				if (form == 2)
					UML(add(rn, rn, d.imm));
				UML(mov(rd, I2));
			}
			resume();
		}
		break;
#undef LS

	case cm33_core::OP_LDM:
		{
			int const cnt = std::popcount(d.imm);
			bool const pc = BIT(d.imm, 15);
			if (d.sh)
				UML(sub(I0, rn, 4 * cnt));
			else
				UML(mov(I0, rn));
			emit_range(i, 4 * cnt);
			if (pc)
			{
				UML(load(I2, sram + 4 * (cnt - 1), I1, SIZE_DWORD, SCALE_x1));
				UML(cmp(I2, 0xff000000));
				emit_slow(i, COND_AE);
			}
			int k = 0;
			for (uint32_t l = d.imm & 0x7fff; l; l &= l - 1, k++)
			{
				int const n = std::countr_zero(l);
				if (n != d.rn || !d.s)
					UML(load(r(n), sram + 4 * k, I1, SIZE_DWORD, SCALE_x1));
			}
			if (d.s)
			{
				if (d.sh)
					UML(mov(rn, I0));
				else
					UML(add(rn, I0, 4 * cnt));
			}
			if (pc)
			{
				m_done++;
				emit_goto_dynamic(i.cost);
				m_done--;
			}
			resume();
		}
		break;
	case cm33_core::OP_STM:
		{
			int const cnt = std::popcount(d.imm);
			if (d.sh)
				UML(sub(I0, rn, 4 * cnt));
			else
				UML(mov(I0, rn));
			emit_range(i, 4 * cnt);
			int k = 0;
			for (uint32_t l = d.imm; l; l &= l - 1, k++)
				UML(store(sram + 4 * k, I1, r(std::countr_zero(l)), SIZE_DWORD, SCALE_x1));
			emit_stores(i, cnt);
			if (d.s)
			{
				if (d.sh)
					UML(mov(rn, I0));
				else
					UML(add(rn, I0, 4 * cnt));
			}
			resume();
		}
		break;
	case cm33_core::OP_LDRD:
		if (d.sh)
			UML(add(I0, rn, d.imm));
		else
			UML(mov(I0, rn));
		emit_range(i, 8);
		UML(load(I2, sram, I1, SIZE_DWORD, SCALE_x1));
		UML(load(I0, sram + 4, I1, SIZE_DWORD, SCALE_x1));
		if (d.s)
			UML(add(rn, rn, d.imm));
		UML(mov(rd, I2));
		UML(mov(ra, I0));
		resume();
		break;
	case cm33_core::OP_STRD:
		if (d.sh)
			UML(add(I0, rn, d.imm));
		else
			UML(mov(I0, rn));
		emit_range(i, 8);
		UML(store(sram, I1, rd, SIZE_DWORD, SCALE_x1));
		UML(store(sram + 4, I1, ra, SIZE_DWORD, SCALE_x1));
		emit_stores(i, 2);
		if (d.s)
			UML(add(rn, rn, d.imm));
		resume();
		break;

	// floating point
	case cm33_core::OP_VLDR:
	case cm33_core::OP_VSTR:
		if (d.rn == 16)
			UML(mov(I0, d.imm));
		else
			UML(add(I0, rn, d.imm));
		[[fallthrough]];
	case cm33_core::OP_VLDM:
	case cm33_core::OP_VSTM:
		{
			bool const multi = d.op == cm33_core::OP_VLDM || d.op == cm33_core::OP_VSTM;
			bool const load = d.op == cm33_core::OP_VLDR || d.op == cm33_core::OP_VLDM;
			int const cnt = multi ? d.imm : d.ra;
			emit_fpu();
			if (multi)
			{
				if (d.sh)
					UML(sub(I0, rn, 4 * cnt));
				else
					UML(mov(I0, rn));
			}
			emit_range(i, 4 * cnt);
			for (int k = 0; k < cnt; k++)
				if (load)
					UML(load(s((d.rd + k) & 31), sram + 4 * k, I1, SIZE_DWORD, SCALE_x1));
				else
					UML(store(sram + 4 * k, I1, s((d.rd + k) & 31), SIZE_DWORD, SCALE_x1));
			if (!load)
				emit_stores(i, cnt);
			if (multi && d.s)
			{
				if (d.sh)
					UML(mov(rn, I0));
				else
					UML(add(rn, I0, 4 * cnt));
			}
			resume();
		}
		break;
	case cm33_core::OP_VMUL: emit_fpu(); UML(fsmul(F0, s(d.rn), s(d.rm))); UML(fsmov(s(d.rd), F0)); break;
	case cm33_core::OP_VADD: emit_fpu(); UML(fsadd(F0, s(d.rn), s(d.rm))); UML(fsmov(s(d.rd), F0)); break;
	case cm33_core::OP_VSUB: emit_fpu(); UML(fssub(F0, s(d.rn), s(d.rm))); UML(fsmov(s(d.rd), F0)); break;
	case cm33_core::OP_VDIV: emit_fpu(); UML(fsdiv(F0, s(d.rn), s(d.rm))); UML(fsmov(s(d.rd), F0)); break;
	case cm33_core::OP_VSQRT: emit_fpu(); UML(fssqrt(F0, s(d.rm))); UML(fsmov(s(d.rd), F0)); break;
	case cm33_core::OP_VMLA:
	case cm33_core::OP_VMLS:
		emit_fpu();
		UML(fsmul(F0, s(d.rn), s(d.rm)));
		if (d.op == cm33_core::OP_VMLA)
			UML(fsadd(F0, s(d.rd), F0));
		else
			UML(fssub(F0, s(d.rd), F0));
		UML(fsmov(s(d.rd), F0));
		break;
	case cm33_core::OP_VMOV: emit_fpu(); UML(mov(s(d.rd), s(d.rm))); break;
	case cm33_core::OP_VABS: emit_fpu(); UML(_and(s(d.rd), s(d.rm), 0x7fffffff)); break;
	case cm33_core::OP_VNEG: emit_fpu(); UML(_xor(s(d.rd), s(d.rm), 0x80000000)); break;
	case cm33_core::OP_VMOVI: emit_fpu(); UML(mov(s(d.rd), d.imm)); break;
	case cm33_core::OP_VMOV_SR: emit_fpu(); UML(mov(s(d.rn), rd)); break;
	case cm33_core::OP_VMOV_RS: emit_fpu(); UML(mov(rd, s(d.rn))); break;
	case cm33_core::OP_VCMP:
	case cm33_core::OP_VCMPZ:
		{
			code_label const set = label();
			emit_fpu();
			UML(_and(I0, mem(&c.m_fpscr), 0x0fffffff));
			UML(fsmov(F0, s(d.rd)));
			if (d.op == cm33_core::OP_VCMP)
				UML(fsmov(F1, s(d.rm)));
			else
			{
				UML(mov(I1, 0));
				UML(fscopyi(F1, I1));
			}
			UML(mov(I2, 0x30000000));
			UML(fscmp(F0, F1));
			UML(jmp(COND_U, set));
			UML(mov(I2, 0x60000000));
			UML(jmp(COND_Z, set));
			UML(mov(I2, 0x80000000));
			UML(jmp(COND_C, set));
			UML(mov(I2, 0x20000000));
			UML(label(set));
			UML(_or(mem(&c.m_fpscr), I0, I2));
		}
		break;
	case cm33_core::OP_FP:
		{
			uint32_t const h1 = d.raw & 0xffff, h2 = d.raw >> 16;
			int const sd = ((h2 >> 11) & 0x1e) | BIT(h1, 6);
			int const sm = ((h2 << 1) & 0x1e) | BIT(h2, 5);
			int const kind = fp_kind(d.raw);
			emit_fpu();
			if (kind == FP_PAIR)
			{
				int const n = BIT(h2, 8) ? (h2 << 1) & 0x1e : sm;
				parameter const rt = r(h2 >> 12), rt2 = r(h1 & 15);
				if (BIT(h1, 4))
				{
					UML(mov(rt, s(n)));
					UML(mov(rt2, s((n + 1) & 31)));
				}
				else
				{
					UML(mov(s(n), rt));
					UML(mov(s((n + 1) & 31), rt2));
				}
				break;
			}
			if (kind == FP_FROM_S32 || kind == FP_FROM_U32)
			{
				UML(mov(I0, s(sm)));
				if (kind == FP_FROM_U32)
				{
					UML(cmp(I0, 0));
					emit_slow(i, COND_S);
				}
				UML(fsfrint(F0, I0, SIZE_DWORD));
				UML(fsmov(s(sd), F0));
			}
			else
			{
				// what does not fit saturates, and hosts disagree about that: compare the bits
				UML(mov(I0, s(sm)));
				if (kind == FP_TO_S32)
					UML(_and(I0, I0, 0x7fffffff));
				UML(cmp(I0, 0x4f000000));       // 2^31, or for unsigned anything negative
				emit_slow(i, COND_AE);
				UML(fsmov(F0, s(sm)));
				UML(fstoint(I0, F0, SIZE_DWORD, ROUND_TRUNC));
				UML(mov(s(sd), I0));
			}
			resume();
		}
		break;
	case cm33_core::OP_VMRS_APSR:
		UML(mov(I0, mem(&c.m_fpscr)));
		if (i.live & FL_NZ)
		{
			UML(mov(mem(&c.m_fn), I0));
			UML(bfxu(I1, I0, 30, 1));
			UML(_xor(mem(&c.m_fz), I1, 1));
		}
		if (i.live & FL_C)
			UML(bfxu(fc, I0, 29, 1));
		if (i.live & FL_V)
			UML(shl(mem(&c.m_fv), I0, 3));
		m_fused = FUSED_NONE;
		break;

	default:
		throw emu_fatalerror("UVMC2: operation %d has no translation", d.op);
	}
}
