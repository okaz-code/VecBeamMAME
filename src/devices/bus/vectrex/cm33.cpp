// license:BSD-3-Clause
// copyright-holders:okaz
/***************************************************************************

    ARM Cortex-M33 interpreter - see cm33.h

    Instructions are decoded once into a direct-mapped cache indexed by the
    address. An entry is only used if the instruction word in memory is still
    the one it was decoded from, so code that is overwritten needs no
    invalidation.

    Timing is approximate: one cycle an instruction, plus one for a load or a
    taken branch, plus the documented cost of divides and square roots.

***************************************************************************/

#include "emu.h"
#include "cm33.h"

#include <bit>
#include <utility>

#include <cmath>
#include <cstring>


namespace {

constexpr uint32_t CACHE_SIZE = 1 << 18;

#if defined(__GNUC__)
#define KEEP_BRANCH asm volatile ("")
#else
#define KEEP_BRANCH do { } while (0)
#endif

enum : uint8_t { LSL = 0, LSR, ASR, ROR, RRX };

enum : uint8_t
{
	OP_UNDEF = 0, OP_NOP, OP_DSP, OP_FP, OP_COPROC,
#define DP(n) OP_##n##_I, OP_##n##_R, OP_##n##_S
	DP(AND), DP(BIC), DP(ORR), DP(ORN), DP(EOR), DP(ADD), DP(ADC), DP(SBC), DP(SUB), DP(RSB),
	DP(MOV), DP(MVN), DP(TST), DP(TEQ), DP(CMP), DP(CMN),
#undef DP
	OP_SHIFT, OP_MUL, OP_MLA, OP_MLS, OP_MOVT, OP_ADDPC, OP_MOVPC,
	OP_BX, OP_BLX, OP_B, OP_BCC, OP_BL, OP_CBZ, OP_CBNZ, OP_TBB, OP_TBH, OP_IT,
	OP_SXTB, OP_SXTH, OP_UXTB, OP_UXTH, OP_REV, OP_REV16, OP_REVSH, OP_RBIT, OP_CLZ,
	OP_UBFX, OP_SBFX, OP_BFI, OP_PKH, OP_SSAT, OP_USAT,
	OP_SMULL, OP_UMULL, OP_SMLAL, OP_UMLAL, OP_UMAAL, OP_SDIV, OP_UDIV,
	// loads and stores: _I = [rn, #imm], _R = [rn, rm, lsl #ra], _W = with writeback (sh bit 0: pre-indexed)
#define LS(n) OP_##n##_I, OP_##n##_R, OP_##n##_W
	LS(LDR), LS(LDRH), LS(LDRB), LS(LDRSH), LS(LDRSB), LS(STR), LS(STRH), LS(STRB),
#undef LS
	OP_LDRLIT, OP_LDM, OP_STM, OP_LDRD, OP_STRD,
	OP_LDREX, OP_STREX, OP_CLREX, OP_LDA, OP_STL, OP_TT,
	OP_SVC, OP_BKPT, OP_CPS, OP_MRS, OP_MSR, OP_WFI, OP_WFE, OP_SEV,
	OP_VLDR, OP_VSTR, OP_VLDM, OP_VSTM, OP_VMUL, OP_VADD, OP_VSUB, OP_VMLA, OP_VMLS, OP_VFMA, OP_VFMS, OP_VDIV,
	OP_VMOV, OP_VABS, OP_VNEG, OP_VSQRT, OP_VMOVI, OP_VCMP, OP_VCMPZ, OP_VMOV_SR, OP_VMOV_RS, OP_VMRS_APSR
};

inline uint32_t ror32(uint32_t v, int n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }

inline int32_t sat_signed(int64_t v, int bits, bool &q)
{
	int64_t const hi = (int64_t(1) << (bits - 1)) - 1, lo = -(int64_t(1) << (bits - 1));
	if (v > hi) { q = true; return int32_t(hi); }
	if (v < lo) { q = true; return int32_t(lo); }
	return int32_t(v);
}

inline uint32_t sat_unsigned(int64_t v, int bits, bool &q)
{
	int64_t const hi = (int64_t(1) << bits) - 1;
	if (v > hi) { q = true; return uint32_t(hi); }
	if (v < 0) { q = true; return 0; }
	return uint32_t(v);
}

inline int32_t f_to_s32(double v)
{
	if (std::isnan(v)) return 0;
	if (v >= 2147483647.0) return 0x7fffffff;
	if (v <= -2147483648.0) return int32_t(0x80000000);
	return int32_t(v);
}

inline uint32_t f_to_u32(double v)
{
	if (std::isnan(v) || v <= 0.0) return 0;
	if (v >= 4294967295.0) return 0xffffffff;
	return uint32_t(v);
}

inline float half_to_float(uint16_t h)
{
	uint32_t const s = uint32_t(h & 0x8000) << 16;
	int const e = (h >> 10) & 31;
	uint32_t const m = h & 0x3ff;
	uint32_t u;
	float f;
	if (e == 31)
		u = s | 0x7f800000 | (m << 13);
	else if (e)
		u = s | uint32_t(e + 112) << 23 | (m << 13);
	else
	{
		f = std::ldexp(float(m), -24);
		return s ? -f : f;
	}
	memcpy(&f, &u, 4);
	return f;
}

inline uint16_t float_to_half(float f)
{
	uint16_t const s = std::signbit(f) ? 0x8000 : 0;
	double a = std::fabs(double(f));
	if (std::isnan(f)) return s | 0x7e00;
	if (a >= 65520.0) return s | 0x7c00;
	if (a < 6.103515625e-05) return s | uint16_t(std::nearbyint(std::ldexp(a, 24)));
	int e;
	a = std::frexp(a, &e);                      // 0.5 <= a < 1
	uint32_t const m = uint32_t(std::nearbyint(std::ldexp(a, 11)));   // 1024..2048
	return s | uint16_t(((e + 14) << 10) + (m - 1024));
}

} // anonymous namespace


cm33_core::cm33_core(cm33_host &host, int id) :
	m_host(host), m_sram(host.m_sram.get()), m_psram(host.m_psram.get()), m_id(id),
	m_cache(std::make_unique<dec []>(CACHE_SIZE))
{
	m_total = m_ninstr = 0;
	m_running = false;
	reset(cm33_host::SRAM_BASE);
	m_running = false;
}

void cm33_core::reset(uint32_t vtor)
{
	memset(m_r, 0, sizeof(m_r));
	memset(m_s, 0, sizeof(m_s));
	memset(m_shpr, 0, sizeof(m_shpr));
	memset(m_ipr, 0, sizeof(m_ipr));
	m_fn = m_fv = m_fc = m_q = m_ge = 0;
	m_fz = 1;
	m_it = 0;
	m_pc = m_npc = 0;
	m_icount = 0;
	m_attn = m_sleeping = m_wfe = m_event = false;
	m_fpscr = 0;
	m_fptr = nullptr;
	m_fbase = m_fsize = 0;
	m_ipsr = m_primask = m_faultmask = m_basepri = m_control = m_other_sp = m_msplim = m_psplim = 0;
	m_vtor = vtor;
	m_scr = 0;
	m_ccr = 0x201;
	m_shcsr = 0;
	m_cpacr = 0x00f0ffff;
	m_fpccr = 0xc0000000;
	m_irq_enable = m_irq_pend = m_irq_active = m_irq_level = 0;
	m_sys_pend = m_sys_active = 0;
	m_syst_csr = m_syst_rvr = m_syst_cvr = 0;
	m_syst_last = m_total;
	m_dwt_ctrl = m_dwt_base = m_demcr = 0;
	m_ex_valid = false;
	m_ex_addr = m_ex_val = 0;
	m_poll_addr = m_poll_pc = m_poll_val = 0;
	m_poll_count = m_poll_icount = 0;
	m_loop_pc = m_stores = m_loop_stores = 0;
	m_loop_valid = m_loop_whole = m_lc_ok = false;
	m_loop_icount = m_loop_len = m_loop_cost = m_lc_reg = m_lc_step = 0;
	m_lc_pc = m_lc_target = 0;
	memset(m_loop_r, 0, sizeof(m_loop_r));
	memset(m_loop_flags, 0, sizeof(m_loop_flags));
	std::fill(std::begin(m_waits), std::end(m_waits), wait_info());
	m_wait_pc = m_wait_stores = 0;
	m_wait_cycles = m_wait_instr = 0;
	m_wait_known = false;
}

void cm33_core::start(uint32_t vtor, uint32_t sp, uint32_t entry)
{
	m_vtor = vtor;
	m_r[13] = sp & ~3;
	m_r[14] = 0xffffffff;
	m_pc = m_npc = entry & ~1;
	m_running = true;
	m_sleeping = false;
}


/***************************************************************************
    memory
***************************************************************************/

template <int N> inline uint32_t cm33_core::rd(uint32_t addr)
{
	uint32_t const off = addr - cm33_host::SRAM_BASE;
	if (EXPECTED(off < cm33_host::SRAM_SIZE))
	{
		if (N == 4) { uint32_t v; memcpy(&v, m_sram + off, 4); return v; }
		if (N == 2) { uint16_t v; memcpy(&v, m_sram + off, 2); return v; }
		return m_sram[off];
	}
	return slow_read(addr, N);
}

template <int N> inline void cm33_core::wr(uint32_t addr, uint32_t data)
{
	uint32_t const off = addr - cm33_host::SRAM_BASE;
	m_stores++;
	if (EXPECTED(off < cm33_host::SRAM_SIZE))
	{
		if (N == 4) memcpy(m_sram + off, &data, 4);
		else if (N == 2) { uint16_t const v = data; memcpy(m_sram + off, &v, 2); }
		else m_sram[off] = data;
		return;
	}
	slow_write(addr, data, N);
}

uint32_t cm33_core::read(uint32_t addr, int size) { return (size == 4) ? rd<4>(addr) : (size == 2) ? rd<2>(addr) : rd<1>(addr); }
void cm33_core::write(uint32_t addr, uint32_t data, int size)
{
	if (size == 4) wr<4>(addr, data);
	else if (size == 2) wr<2>(addr, data);
	else wr<1>(addr, data);
}

uint32_t cm33_core::slow_read(uint32_t addr, int size)
{
	// PSRAM: the XIP window of chip select 1, and its uncached alias
	if ((addr & 0xf9000000) == 0x11000000)
	{
		uint32_t const off = addr & 0xffffff;
		if (off + size > cm33_host::PSRAM_SIZE)
			return 0;
		uint32_t v = 0;
		memcpy(&v, m_psram + off, size);
		return v;
	}
	if ((addr & 0xf0000000) == 0xe0000000)
		return scs_read(addr, size);

	uint32_t const v = m_host.cm33_io_read(*this, addr, size);

	// The same instruction reading the same value from the same register again and again with nothing else
	// in between is waiting for something that cannot happen before the end of the slice: skip there.
	if (addr == m_poll_addr && m_pc == m_poll_pc && v == m_poll_val && (m_poll_icount - m_icount) <= 24)
	{
		m_poll_icount = m_icount;
		if (++m_poll_count >= 3 && m_icount > 0)
		{
			m_icount = 0;
			m_poll_icount = 0;              // (still waiting when the next slice starts)
		}
	}
	else
	{
		m_poll_addr = addr;
		m_poll_pc = m_pc;
		m_poll_val = v;
		m_poll_count = 0;
		m_poll_icount = m_icount;
	}
	return v;
}

void cm33_core::slow_write(uint32_t addr, uint32_t data, int size)
{
	if ((addr & 0xf9000000) == 0x11000000)
	{
		uint32_t const off = addr & 0xffffff;
		if (off + size <= cm33_host::PSRAM_SIZE)
			memcpy(m_psram + off, &data, size);
		return;
	}
	if ((addr & 0xf0000000) == 0xe0000000)
	{
		scs_write(addr, data, size);
		return;
	}
	m_poll_addr = 0;
	m_host.cm33_io_write(*this, addr, data, size);
}

bool cm33_core::fetch_region(uint32_t pc)
{
	if (pc - cm33_host::SRAM_BASE < cm33_host::SRAM_SIZE)
	{
		m_fptr = m_sram;
		m_fbase = cm33_host::SRAM_BASE;
		m_fsize = cm33_host::SRAM_SIZE;
		return true;
	}
	if ((pc & 0xf9000000) == 0x11000000 && (pc & 0xffffff) < cm33_host::PSRAM_SIZE)
	{
		m_fptr = m_psram;
		m_fbase = pc & 0xff000000;
		m_fsize = cm33_host::PSRAM_SIZE;
		return true;
	}
	return false;
}


/***************************************************************************
    system control space
***************************************************************************/

void cm33_core::update_systick()
{
	uint64_t const now = cycles();
	uint64_t const d = now - m_syst_last;
	m_syst_last = now;
	if (!BIT(m_syst_csr, 0) || !m_syst_rvr)
		return;
	uint64_t const period = uint64_t(m_syst_rvr) + 1;
	if (d >= m_syst_cvr)
	{
		if (m_syst_cvr || d)
		{
			m_syst_csr |= 1 << 16;
			if (BIT(m_syst_csr, 1))
			{
				m_sys_pend |= 1 << 15;
				m_attn = true;
			}
		}
		m_syst_cvr = uint32_t(period - 1 - ((d - m_syst_cvr) % period));
	}
	else
		m_syst_cvr -= uint32_t(d);
}

uint32_t cm33_core::scs_read(uint32_t addr, int size)
{
	uint32_t v = 0;
	uint32_t const a = addr & ~3;
	switch (a)
	{
	case 0xe0001000: v = m_dwt_ctrl | 0x40000000; break;
	case 0xe0001004: v = uint32_t(cycles()) - m_dwt_base; break;
	case 0xe000e004: v = 1; break;
	case 0xe000e010: update_systick(); v = m_syst_csr | 4; m_syst_csr &= ~0x10000; break;
	case 0xe000e014: v = m_syst_rvr; break;
	case 0xe000e018: update_systick(); v = m_syst_cvr; break;
	case 0xe000ed00: v = 0x411fd210; break;
	case 0xe000ed04:
		{
			int prio;
			int const p = pending_exception(prio);
			v = m_ipsr | (std::max(p, 0) << 12) | (m_irq_pend ? 1 << 22 : 0) | (BIT(m_sys_pend, 15) << 26) | (BIT(m_sys_pend, 14) << 28);
		}
		break;
	case 0xe000ed08: v = m_vtor; break;
	case 0xe000ed0c: v = 0xfa050000; break;
	case 0xe000ed10: v = m_scr; break;
	case 0xe000ed14: v = m_ccr; break;
	case 0xe000ed18: case 0xe000ed1c: case 0xe000ed20: memcpy(&v, &m_shpr[a - 0xe000ed14], 4); break;
	case 0xe000ed24: v = m_shcsr; break;
	case 0xe000ed88: v = m_cpacr; break;
	case 0xe000edf0: v = 0; break;
	case 0xe000edfc: v = m_demcr; break;
	case 0xe000ef34: v = m_fpccr; break;
	default:
		if (a >= 0xe000e100 && a < 0xe000e400)
		{
			int const w = (a >> 2) & 0x1f;
			uint64_t s = 0;
			switch ((a >> 7) & 7)
			{
			case 2: case 3: s = m_irq_enable; break;
			case 4: case 5: s = m_irq_pend; break;
			case 6: s = m_irq_active; break;
			}
			v = (w < 2) ? uint32_t(s >> (32 * w)) : 0;
		}
		else if (a >= 0xe000e400 && a < 0xe000e440)
			memcpy(&v, &m_ipr[a - 0xe000e400], 4);
		break;
	}
	v >>= 8 * (addr & 3);
	return (size == 4) ? v : (size == 2) ? (v & 0xffff) : (v & 0xff);
}

void cm33_core::scs_write(uint32_t addr, uint32_t data, int size)
{
	uint32_t const a = addr & ~3;
	if (a >= 0xe000e400 && a < 0xe000e440)
	{
		for (int i = 0; i < size; i++)
			m_ipr[(addr - 0xe000e400 + i) & 63] = (data >> (8 * i)) & 0xf0;
		m_attn = true;
		return;
	}
	if (a >= 0xe000ed18 && a <= 0xe000ed20)
	{
		for (int i = 0; i < size; i++)
			m_shpr[(addr - 0xe000ed14 + i) & 15] = (data >> (8 * i)) & 0xf0;
		m_attn = true;
		return;
	}
	if (a >= 0xe000e100 && a < 0xe000e300)
	{
		int const w = (a >> 2) & 0x1f;
		if (w > 1)
			return;
		uint64_t const bits = uint64_t(data) << (32 * w + 8 * (addr & 3));
		switch ((a >> 7) & 7)
		{
		case 2: m_irq_enable |= bits; break;
		case 3: m_irq_enable &= ~bits; break;
		case 4: m_irq_pend |= bits; break;
		case 5: m_irq_pend &= ~bits; m_irq_pend |= m_irq_level & ~m_irq_active & bits; break;
		}
		m_attn = true;
		return;
	}
	switch (a)
	{
	case 0xe0001000: m_dwt_ctrl = data; break;
	case 0xe0001004: m_dwt_base = uint32_t(cycles()) - data; break;
	case 0xe000e010: update_systick(); m_syst_csr = data & 7; break;
	case 0xe000e014: update_systick(); m_syst_rvr = data & 0xffffff; break;
	case 0xe000e018: update_systick(); m_syst_cvr = 0; m_syst_csr &= ~0x10000; break;
	case 0xe000ed04:
		if (BIT(data, 28)) m_sys_pend |= 1 << 14;
		if (BIT(data, 27)) m_sys_pend &= ~(1 << 14);
		if (BIT(data, 26)) m_sys_pend |= 1 << 15;
		if (BIT(data, 25)) m_sys_pend &= ~(1 << 15);
		m_attn = true;
		break;
	case 0xe000ed08: m_vtor = data & ~0x7f; break;
	case 0xe000ed0c:
		if ((data & 0xffff0004) == 0x05fa0004)
			m_host.cm33_fault(*this, "system reset requested (AIRCR)");
		break;
	case 0xe000ed10: m_scr = data; break;
	case 0xe000ed14: m_ccr = data; break;
	case 0xe000ed24: m_shcsr = data; break;
	case 0xe000ed88: m_cpacr = data; break;
	case 0xe000edfc: m_demcr = data; break;
	case 0xe000ef00: if ((data & 0x1ff) < 64) m_irq_pend |= uint64_t(1) << (data & 63); m_attn = true; break;
	case 0xe000ef34: m_fpccr = data; break;
	}
}


/***************************************************************************
    exceptions
***************************************************************************/

void cm33_core::set_irq_line(int irq, bool state)
{
	uint64_t const bit = uint64_t(1) << irq;
	if (state)
	{
		if (!(m_irq_level & bit))
		{
			m_irq_level |= bit;
			m_irq_pend |= bit;
			m_attn = true;
		}
	}
	else
		m_irq_level &= ~bit;
}

int cm33_core::exc_priority(int n) const
{
	if (n >= 16) return m_ipr[n - 16];
	if (n == 2) return -2;
	if (n == 3) return -1;
	return (n >= 4) ? m_shpr[n] : -3;
}

int cm33_core::exec_priority() const
{
	int p = 256;
	for (uint32_t s = m_sys_active; s; s &= s - 1)
		p = std::min(p, exc_priority(std::countr_zero(s)));
	for (int w = 0; w < 2; w++)
		for (uint32_t s = uint32_t(m_irq_active >> (32 * w)); s; s &= s - 1)
			p = std::min(p, exc_priority(16 + 32 * w + std::countr_zero(s)));
	if (m_basepri) p = std::min(p, int(m_basepri));
	if (m_primask) p = std::min(p, 0);
	if (m_faultmask) p = std::min(p, -1);
	return p;
}

int cm33_core::pending_exception(int &prio) const
{
	int best = -1;
	prio = 256;
	for (int n = 2; n < 16; n++)
		if (BIT(m_sys_pend, n) && exc_priority(n) < prio)
		{
			prio = exc_priority(n);
			best = n;
		}
	uint64_t const pend = m_irq_pend & m_irq_enable;
	if (pend)
		for (int n = 0; n < 64; n++)
			if (BIT(pend, n) && m_ipr[n] < prio)
			{
				prio = m_ipr[n];
				best = 16 + n;
			}
	return best;
}

bool cm33_core::attention()
{
	int prio;
	m_attn = false;
	int const n = pending_exception(prio);
	if (m_sleeping)
	{
		bool wake = false;
		if (n >= 0)
		{
			// WFI wakes for an interrupt PRIMASK holds back, too
			uint32_t const pm = m_primask;
			m_primask = 0;
			wake = prio < exec_priority();
			m_primask = pm;
		}
		if (m_wfe && m_event)
		{
			m_event = false;
			wake = true;
		}
		if (!wake)
			return false;
		m_sleeping = false;
	}
	if (n >= 0 && prio < exec_priority())
		take_exception(n);
	return true;
}

void cm33_core::take_exception(int n)
{
	bool const psp = use_psp();
	bool const fp = BIT(m_control, 2);
	uint32_t sp = m_r[13];
	uint32_t const frame = fp ? 0x68 : 0x20;
	uint32_t const align = ((sp - frame) & 4) ? 1 : 0;
	sp = (sp - frame) & ~7;
	uint32_t const psr = (xpsr() & ~0x200) | (align << 9);
	for (int i = 0; i < 4; i++)
		wr<4>(sp + 4 * i, m_r[i]);
	wr<4>(sp + 0x10, m_r[12]);
	wr<4>(sp + 0x14, m_r[14]);
	wr<4>(sp + 0x18, m_npc);
	wr<4>(sp + 0x1c, psr);
	if (fp)
	{
		for (int i = 0; i < 16; i++)
			wr<4>(sp + 0x20 + 4 * i, m_s[i].u);
		wr<4>(sp + 0x60, m_fpscr);
	}
	uint32_t const ret = 0xffffffe1 | (fp ? 0 : 0x10) | (m_ipsr ? 0 : 8) | (psp ? 4 : 0);
	if (psp)
	{
		m_r[13] = m_other_sp;
		m_other_sp = sp;
	}
	else
		m_r[13] = sp;
	m_r[14] = ret;
	m_control &= ~4;
	m_ipsr = n;
	m_it = 0;
	if (n < 16)
	{
		m_sys_pend &= ~(1 << n);
		m_sys_active |= 1 << n;
	}
	else
	{
		uint64_t const bit = uint64_t(1) << (n - 16);
		m_irq_pend &= ~bit;
		m_irq_active |= bit;
	}
	m_npc = rd<4>(m_vtor + 4 * n) & ~1;
	m_ex_valid = false;
	m_loop_pc = 0;
	m_poll_addr = 0;
	m_icount -= 12;
}

void cm33_core::exception_return(uint32_t ret)
{
	int const n = m_ipsr;
	if (n < 16)
		m_sys_active &= ~(1 << n);
	else
	{
		uint64_t const bit = uint64_t(1) << (n - 16);
		m_irq_active &= ~bit;
		if (m_irq_level & bit)
			m_irq_pend |= bit;
	}
	if (n != 2)
		m_faultmask = 0;
	bool const thread = BIT(ret, 3);
	bool const psp = thread && BIT(ret, 2);
	bool const fp = !BIT(ret, 4);
	if (thread)
		m_control = (m_control & ~2) | (psp ? 2 : 0);
	if (psp)
		std::swap(m_r[13], m_other_sp);
	uint32_t sp = m_r[13];
	for (int i = 0; i < 4; i++)
		m_r[i] = rd<4>(sp + 4 * i);
	m_r[12] = rd<4>(sp + 0x10);
	m_r[14] = rd<4>(sp + 0x14);
	m_npc = rd<4>(sp + 0x18) & ~1;
	uint32_t const psr = rd<4>(sp + 0x1c);
	if (fp)
	{
		for (int i = 0; i < 16; i++)
			m_s[i].u = rd<4>(sp + 0x20 + 4 * i);
		m_fpscr = rd<4>(sp + 0x60);
	}
	m_control = (m_control & ~4) | (fp ? 4 : 0);
	sp += fp ? 0x68 : 0x20;
	if (BIT(psr, 9))
		sp |= 4;
	m_r[13] = sp;
	m_ipsr = psr & 0x1ff;
	set_apsr(psr);
	m_ge = (psr >> 16) & 15;
	m_it = ((psr >> 25) & 3) | ((psr >> 8) & 0xfc);
	m_event = true;
	m_attn = true;
	m_ex_valid = false;
	m_loop_pc = 0;
	m_icount -= 12;
}

void cm33_core::branch_exchange(uint32_t addr)
{
	if (addr >= 0xff000000 && m_ipsr)
		exception_return(addr);
	else
		m_npc = addr & ~1;
	m_icount--;
}

// A short backward branch. If a whole round changed no register and no memory, the loop waits for the other core,
// an interrupt or a peripheral - none of which moves before the end of the slice, so skip there. If all it did was
// step a counter (a wait with a time-out), run the counter through the rest of the slice at once.
void cm33_core::idle_loop(uint32_t target)
{
	if (m_pc - target > 512 || wait_loop(target))
		return;
	if (m_pc - target > 64)
		return;
	// what the round read is only current if all of it ran in this slice
	bool const whole = std::exchange(m_loop_whole, true);
	if (m_loop_pc != m_pc || m_loop_stores != m_stores)
	{
		m_loop_pc = m_pc;
		m_loop_stores = m_stores;
		m_loop_valid = false;
		return;
	}
	if (m_loop_valid && whole)
	{
		int diff = -1, n = 0;
		for (int i = 0; i < 15; i++)
			if (m_loop_r[i] != m_r[i])
			{
				diff = i;
				n++;
			}
		if (!n)
		{
			if (m_loop_flags[0] == m_fn && m_loop_flags[1] == m_fz && m_loop_flags[2] == m_fc && m_loop_flags[3] == m_fv)
			{
				m_icount = std::min(m_icount, 0);
				return;
			}
		}
		// The same loop may have been left and entered again since the last look, so the difference must be the step
		// found in the code, and two rounds in a row must have taken the same time.
		else if (n == 1 && m_loop_icount > m_icount && loop_counts(target, diff) &&
				m_lc_step && m_r[diff] - m_loop_r[diff] == uint32_t(m_lc_step) &&
				std::exchange(m_loop_cost, m_loop_icount - m_icount) == m_loop_icount - m_icount && m_icount > 0)
		{
			int const cost = m_loop_cost;
			int64_t const step = m_lc_step;
			int64_t k = m_icount / cost;
			// stay clear of anything the counter may be compared with: the other registers, zero, a wrap-around
			for (int i = 0; i < 15 && k > 0; i++)
			{
				uint32_t const other = (i == diff) ? 0 : m_r[i];
				uint32_t const dist = (step > 0) ? other - m_r[diff] : m_r[diff] - other;
				uint32_t const sdist = (step > 0) ? 0x80000000 - m_r[diff] : m_r[diff] - 0x80000000;
				k = std::min<int64_t>(k, int64_t(std::min(dist, sdist)) / std::abs(step) - 2);
			}
			if (k > 0)
			{
				m_r[diff] += uint32_t(k * step);
				m_icount -= int(k * cost);
				m_ninstr += k * m_loop_len;
			}
		}
	}
	m_loop_valid = true;
	m_loop_icount = m_icount;
	memcpy(m_loop_r, m_r, sizeof(m_loop_r));
	m_loop_flags[0] = m_fn;
	m_loop_flags[1] = m_fz;
	m_loop_flags[2] = m_fc;
	m_loop_flags[3] = m_fv;
}

// The common case of the above, found by reading the code: a loop that only loads from SRAM, computes with what it
// loaded and steps at most one counter that nothing in it looks at. As long as the loads return the same values, every
// round is the same as the last, so whole rounds can be skipped without a trial. The rest of a round at the end of
// the slice is still executed, which keeps the timing exact.
bool cm33_core::wait_loop(uint32_t target)
{
	wait_info &w = m_waits[(m_pc >> 1) & 15];
	if (UNEXPECTED(w.pc != m_pc || w.target != target))
	{
		m_w = wait_info();
		if (target - m_fbase < m_fsize && m_pc - m_fbase < m_fsize)
			m_w.ok = find_wait(target, target, 0, 0, 0);
		m_w.pc = m_pc;
		m_w.target = target;
		w = m_w;
		m_wait_pc = 0;
	}
	if (!w.ok)
		return false;

	// was the last thing that ran exactly one round of it?
	uint64_t const now = cycles();
	bool const whole = std::exchange(m_loop_whole, true);
	bool const again = m_wait_pc == m_pc && m_wait_stores == m_stores &&
			now - m_wait_cycles == uint64_t(w.cost) && m_ninstr - m_wait_instr == uint64_t(w.len);
	if (!again)
		m_wait_known = false;
	m_wait_pc = m_pc;
	m_wait_stores = m_stores;
	if (again)
	{
		uint64_t val[4] = { 0, 0, 0, 0 };
		bool same = m_wait_known;
		for (int i = 0; i < w.loads; i++)
		{
			uint32_t const off = ((w.base[i] == 15) ? 0 : m_r[w.base[i]]) + w.offs[i] - cm33_host::SRAM_BASE;
			if (off > cm33_host::SRAM_SIZE - 8)
			{
				m_loop_whole = whole;
				return m_wait_known = false;
			}
			memcpy(&val[i], m_sram + off, 8);       // (as much as any load takes, or more)
			same = same && val[i] == m_wait_val[i];
		}
		// Values the loop is known to go on with, or those the last round has just gone on with
		if (same || whole)
		{
			memcpy(m_wait_val, val, sizeof(val));
			m_wait_known = true;
			int const k = (m_icount - 1) / w.cost;
			if (m_icount > 0 && k > 0)
			{
				m_icount -= k * w.cost;
				m_ninstr += k * w.len;
				if (w.counter >= 0)
				{
					m_r[w.counter] += uint32_t(k * w.step);
					if (w.flags)
					{
						uint32_t const v = m_r[w.counter] - w.step;
						if (w.step > 0) add_flags(v, w.step, 0); else add_flags(v, ~uint32_t(-w.step), 1);
					}
				}
			}
		}
		else
			m_wait_known = false;
	}
	m_wait_cycles = cycles();
	m_wait_instr = m_ninstr;
	return true;
}

// follow the code from pc until it closes the loop: written = registers set so far, early = read before they were
bool cm33_core::find_wait(uint32_t pc, uint32_t target, uint32_t written, uint32_t early, int depth)
{
	for ( ; depth < 16; depth++)
	{
		if (pc - m_fbase >= m_fsize)
			return false;
		uint32_t raw;
		memcpy(&raw, m_fptr + (pc - m_fbase), 4);
		dec d;
		decode(d, pc, raw);
		m_w.len++;
		m_w.cost++;
		uint32_t in = 0, out = 0;
		bool flags = d.s != 0, logic = false;
		switch (d.op)
		{
		case OP_ADD_I: case OP_SUB_I:
			if (d.rd == d.rn && !BIT(written, d.rd) && !BIT(early, d.rd) && m_w.counter < 0 && d.imm - 1 < 0xffff)
			{
				// either the counter or something set again in every round; the latter is not worth telling apart
				m_w.counter = d.rd;
				m_w.step = (d.op == OP_ADD_I) ? int32_t(d.imm) : -int32_t(d.imm);
				m_w.flags = m_w.flags || flags;
				pc += d.len;
				continue;
			}
			in = 1 << d.rn; out = 1 << d.rd;
			break;
		case OP_AND_I: case OP_UBFX:
			in = 1 << d.rn; out = 1 << d.rd; logic = true;
			break;
		case OP_ADD_R: case OP_SUB_R:
			in = 1 << d.rn | 1 << d.rm; out = 1 << d.rd;
			break;
		case OP_AND_R:
			in = 1 << d.rn | 1 << d.rm; out = 1 << d.rd; logic = true;
			break;
		case OP_MOV_S:
			if (d.sh == RRX)
				return false;
			[[fallthrough]];
		case OP_MOV_R:
			in = 1 << d.rm; out = 1 << d.rd; logic = true;
			break;
		case OP_MOV_I: out = 1 << d.rd; logic = true; break;
		case OP_TST_I: in = 1 << d.rn; flags = logic = true; break;
		case OP_TST_R: in = 1 << d.rn | 1 << d.rm; flags = logic = true; break;
		case OP_CMP_I: case OP_CMN_I: in = 1 << d.rn; flags = true; break;
		case OP_CMP_R: in = 1 << d.rn | 1 << d.rm; flags = true; break;
		case OP_LDR_I: case OP_LDRH_I: case OP_LDRB_I: case OP_LDRLIT:
			if (m_w.loads >= 4 || (d.op != OP_LDRLIT && (d.rn == 15 || (d.rn < 15 && BIT(written, d.rn)))))
				return false;
			m_w.base[m_w.loads] = (d.op == OP_LDRLIT || d.rn > 15) ? 15 : d.rn;
			m_w.offs[m_w.loads++] = d.imm;
			if (m_w.base[m_w.loads - 1] != 15) in = 1 << d.rn;
			out = 1 << d.rd;
			m_w.cost++;
			break;
		case OP_NOP: break;
		case OP_B:
		case OP_BCC:
			// not if the counter decides, or flags of the round before (logic leaves C and V alone)
			if (d.op == OP_BCC && (m_w.flags || !BIT(written, 16) || ((d.ra & ~5) && !BIT(written, 17))))
				return false;
			if (pc == m_pc)
			{
				m_w.cost++;
				return d.imm == target && (m_w.counter < 0 || !BIT(early | written, m_w.counter)) && !(early & written);
			}
			if (d.op == OP_BCC)
			{
				// one of the two ways may be the loop
				wait_info const keep = m_w;
				if (find_wait(pc + d.len, target, written, early, depth + 1))
					return true;
				m_w = keep;
			}
			m_w.cost++;
			pc = d.imm;
			continue;
		default:
			return false;
		}
		if ((in | out) & 0xffff8000)
			return false;
		early |= in & ~written;
		written |= out;
		if (flags)
		{
			if (logic && m_w.flags)
				return false;
			written |= logic ? 1 << 16 : 3 << 16;
			m_w.flags = false;
		}
		pc += d.len;
	}
	return false;
}

// Whether the loop from target to here uses a register for nothing but counting: stepped by a constant, compared
// with other registers. Only simple instructions qualify; the answer is kept for the last loop asked about.
bool cm33_core::loop_counts(uint32_t target, int r)
{
	if (m_lc_pc == m_pc && m_lc_target == target && m_lc_reg == r)
		return m_lc_ok;
	m_lc_pc = m_pc;
	m_lc_target = target;
	m_lc_reg = r;
	m_lc_ok = false;
	m_loop_len = 0;
	m_lc_step = 0;
	if (target - m_fbase >= m_fsize)
		return false;
	for (uint32_t pc = target; pc <= m_pc; m_loop_len++)
	{
		uint32_t raw;
		memcpy(&raw, m_fptr + (pc - m_fbase), 4);
		dec d;
		decode(d, pc, raw);
		switch (d.op)
		{
		case OP_ADD_I: case OP_SUB_I:
			if ((d.rn == r) != (d.rd == r)) return false;
			if (d.rd == r) m_lc_step += (d.op == OP_ADD_I) ? int32_t(d.imm) : -int32_t(d.imm);
			break;
		case OP_CMP_R:
			break;
		case OP_CMP_I: case OP_CMN_I: case OP_TST_I:
			if (d.rn == r) return false;
			break;
		case OP_LDR_I: case OP_LDRH_I: case OP_LDRB_I: case OP_AND_I: case OP_UBFX:
			if (d.rn == r || d.rd == r) return false;
			break;
		case OP_MOV_S: case OP_MOV_R:
			if (d.rm == r || d.rd == r) return false;
			break;
		case OP_ADD_R: case OP_SUB_R: case OP_AND_R: case OP_TST_R:
			if (d.rn == r || d.rm == r || (d.rd == r && d.op != OP_TST_R)) return false;
			break;
		case OP_LDRLIT: case OP_MOV_I:
			if (d.rd == r) return false;
			break;
		case OP_B: case OP_BCC: case OP_NOP:
			break;
		default:
			return false;
		}
		pc += d.len;
	}
	m_lc_ok = true;
	return true;
}


/***************************************************************************
    status registers
***************************************************************************/

uint32_t cm33_core::xpsr() const
{
	return (m_fn & 0x80000000) | (m_fz ? 0 : 0x40000000) | (m_fc << 29) | ((m_fv >> 31) << 28) | (m_q << 27) |
			(m_ge << 16) | 0x01000000 | ((m_it & 3) << 25) | ((m_it & 0xfc) << 8) | m_ipsr;
}

void cm33_core::set_apsr(uint32_t v)
{
	m_fn = v;
	m_fz = BIT(v, 30) ? 0 : 1;
	m_fc = BIT(v, 29);
	m_fv = v << 3;
	m_q = BIT(v, 27);
}

uint32_t cm33_core::mrs(int sysm)
{
	switch (sysm)
	{
	case 0: case 1: case 2: case 3: return xpsr() & (BIT(sysm, 0) ? 0xf80f01ff : 0xf80f0000);
	case 5: case 6: case 7: return BIT(sysm, 0) ? m_ipsr : 0;
	case 8: return use_psp() ? m_other_sp : m_r[13];
	case 9: return use_psp() ? m_r[13] : m_other_sp;
	case 10: return m_msplim;
	case 11: return m_psplim;
	case 16: return m_primask;
	case 17: case 18: return m_basepri;
	case 19: return m_faultmask;
	case 20: return m_control;
	}
	return 0;
}

void cm33_core::msr(int sysm, int mask, uint32_t v)
{
	switch (sysm)
	{
	case 0: case 1: case 2: case 3:
		if (BIT(mask, 1)) set_apsr(v);
		if (BIT(mask, 0)) m_ge = (v >> 16) & 15;
		break;
	case 8: (use_psp() ? m_other_sp : m_r[13]) = v & ~3; break;
	case 9: (use_psp() ? m_r[13] : m_other_sp) = v & ~3; break;
	case 10: m_msplim = v & ~7; break;
	case 11: m_psplim = v & ~7; break;
	case 16: m_primask = v & 1; m_attn = true; break;
	case 17: m_basepri = v & 0xf0; m_attn = true; break;
	case 18: if ((v & 0xf0) && (!m_basepri || (v & 0xf0) < m_basepri)) m_basepri = v & 0xf0; m_attn = true; break;
	case 19: m_faultmask = v & 1; m_attn = true; break;
	case 20:
		{
			bool const was = use_psp();
			m_control = m_ipsr ? ((m_control & 2) | (v & ~2 & 0xf)) : (v & 0xf);
			if (use_psp() != was)
				std::swap(m_r[13], m_other_sp);
		}
		break;
	}
}

inline bool cm33_core::cond(int c) const
{
	bool r;
	switch (c >> 1)
	{
	case 0: r = !m_fz; break;
	case 1: r = m_fc; break;
	case 2: r = m_fn >> 31; break;
	case 3: r = m_fv >> 31; break;
	case 4: r = m_fc && m_fz; break;
	case 5: r = !((m_fn ^ m_fv) >> 31); break;
	case 6: r = m_fz && !((m_fn ^ m_fv) >> 31); break;
	default: return true;
	}
	return r != bool(c & 1);
}

inline uint32_t cm33_core::add_flags(uint32_t a, uint32_t b, uint32_t c)
{
	uint64_t const r = uint64_t(a) + b + c;
	uint32_t const res = uint32_t(r);
	m_fc = uint32_t(r >> 32);
	m_fv = ~(a ^ b) & (a ^ res);
	m_fn = m_fz = res;
	return res;
}

inline uint32_t cm33_core::shift(uint32_t v, int type, int n, uint32_t &carry) const
{
	// n = 0 leaves value and carry alone (LSR / ASR #32 come as 32); RRX is a type of its own
	if (type == RRX)
	{
		carry = v & 1;
		return (v >> 1) | (m_fc << 31);
	}
	if (!n)
		return v;
	switch (type)
	{
	case LSL:
		if (n > 32) { carry = 0; return 0; }
		carry = BIT(v, 32 - n);
		return (n == 32) ? 0 : v << n;
	case LSR:
		if (n > 32) { carry = 0; return 0; }
		carry = BIT(v, n - 1);
		return (n == 32) ? 0 : v >> n;
	case ASR:
		if (n > 31) { carry = v >> 31; return uint32_t(int32_t(v) >> 31); }
		carry = BIT(v, n - 1);
		return uint32_t(int32_t(v) >> n);
	default:
		v = ror32(v, n);
		carry = v >> 31;
		return v;
	}
}


/***************************************************************************
    decoding
***************************************************************************/

void cm33_core::decode(dec &d, uint32_t pc, uint32_t raw)
{
	d = dec();
	d.pc = pc;
	d.raw = raw;
	uint16_t const h1 = raw & 0xffff;
	if ((h1 & 0xf800) >= 0xe800)
	{
		d.len = 4;
		decode32(d, pc, h1, raw >> 16);
	}
	else
	{
		d.len = 2;
		decode16(d, pc, h1);
	}
}

void cm33_core::decode16(dec &d, uint32_t pc, uint16_t op)
{
	int const r0 = op & 7, r3 = (op >> 3) & 7, r6 = (op >> 6) & 7, r8 = (op >> 8) & 7;
	uint32_t const imm8 = op & 0xff, imm5 = (op >> 6) & 31;
	uint32_t const pc4 = (pc + 4) & ~3;

	auto const set = [&d] (uint8_t o, int rd, int rn, int rm, uint32_t imm, int s = 0) { d.op = o; d.rd = rd; d.rn = rn; d.rm = rm; d.imm = imm; d.s = s; };

	switch (op >> 11)
	{
	case 0: case 1: case 2:
		if (!(op >> 6))
			set(OP_MOV_R, r0, 0, r3, 0, 2);
		else
		{
			set(OP_MOV_S, r0, 0, r3, 0, 2);
			d.sh = op >> 11;
			d.ra = (imm5 || !d.sh) ? imm5 : 32;
		}
		break;
	case 3:
		switch ((op >> 9) & 3)
		{
		case 0: set(OP_ADD_R, r0, r3, r6, 0, 2); break;
		case 1: set(OP_SUB_R, r0, r3, r6, 0, 2); break;
		case 2: set(OP_ADD_I, r0, r3, 0, r6, 2); break;
		case 3: set(OP_SUB_I, r0, r3, 0, r6, 2); break;
		}
		break;
	case 4: set(OP_MOV_I, r8, 0, 0, imm8, 2); break;
	case 5: set(OP_CMP_I, 0, r8, 0, imm8, 1); break;
	case 6: set(OP_ADD_I, r8, r8, 0, imm8, 2); break;
	case 7: set(OP_SUB_I, r8, r8, 0, imm8, 2); break;
	case 8:
		if (op & 0x400)
		{
			int const rd = r0 | ((op >> 4) & 8), rm = (op >> 3) & 15;
			switch ((op >> 8) & 3)
			{
			case 0: set((rd == 15) ? OP_ADDPC : OP_ADD_R, rd, rd, rm, 0); break;
			case 1: set(OP_CMP_R, 0, rd, rm, 0, 1); break;
			case 2: set((rd == 15) ? OP_MOVPC : OP_MOV_R, rd, 0, rm, 0); break;
			case 3: set((op & 0x80) ? OP_BLX : OP_BX, 0, 0, rm, 0); break;
			}
		}
		else
			switch ((op >> 6) & 15)
			{
			case 0: set(OP_AND_R, r0, r0, r3, 0, 2); break;
			case 1: set(OP_EOR_R, r0, r0, r3, 0, 2); break;
			case 2: set(OP_SHIFT, r0, r0, r3, 0, 2); d.sh = LSL; break;
			case 3: set(OP_SHIFT, r0, r0, r3, 0, 2); d.sh = LSR; break;
			case 4: set(OP_SHIFT, r0, r0, r3, 0, 2); d.sh = ASR; break;
			case 5: set(OP_ADC_R, r0, r0, r3, 0, 2); break;
			case 6: set(OP_SBC_R, r0, r0, r3, 0, 2); break;
			case 7: set(OP_SHIFT, r0, r0, r3, 0, 2); d.sh = ROR; break;
			case 8: set(OP_TST_R, 0, r0, r3, 0, 1); break;
			case 9: set(OP_RSB_I, r0, r3, 0, 0, 2); break;
			case 10: set(OP_CMP_R, 0, r0, r3, 0, 1); break;
			case 11: set(OP_CMN_R, 0, r0, r3, 0, 1); break;
			case 12: set(OP_ORR_R, r0, r0, r3, 0, 2); break;
			case 13: set(OP_MUL, r0, r3, r0, 0, 2); break;
			case 14: set(OP_BIC_R, r0, r0, r3, 0, 2); break;
			case 15: set(OP_MVN_R, r0, 0, r3, 0, 2); break;
			}
		break;
	case 9: set(OP_LDRLIT, r8, 0, 0, pc4 + imm8 * 4); break;
	case 10: case 11:
		{
			static const uint8_t ops[8] = { OP_STR_R, OP_STRH_R, OP_STRB_R, OP_LDRSB_R, OP_LDR_R, OP_LDRH_R, OP_LDRB_R, OP_LDRSH_R };
			set(ops[(op >> 9) & 7], r0, r3, r6, 0);
		}
		break;
	case 12: set(OP_STR_I, r0, r3, 0, imm5 * 4); break;
	case 13: set(OP_LDR_I, r0, r3, 0, imm5 * 4); break;
	case 14: set(OP_STRB_I, r0, r3, 0, imm5); break;
	case 15: set(OP_LDRB_I, r0, r3, 0, imm5); break;
	case 16: set(OP_STRH_I, r0, r3, 0, imm5 * 2); break;
	case 17: set(OP_LDRH_I, r0, r3, 0, imm5 * 2); break;
	case 18: set(OP_STR_I, r8, 13, 0, imm8 * 4); break;
	case 19: set(OP_LDR_I, r8, 13, 0, imm8 * 4); break;
	case 20: set(OP_MOV_I, r8, 0, 0, pc4 + imm8 * 4); break;
	case 21: set(OP_ADD_I, r8, 13, 0, imm8 * 4); break;
	case 22: case 23:
		switch ((op >> 8) & 15)
		{
		case 0: set((op & 0x80) ? OP_SUB_I : OP_ADD_I, 13, 13, 0, (op & 0x7f) * 4); break;
		case 1: case 3: case 9: case 11:
			set(BIT(op, 11) ? OP_CBNZ : OP_CBZ, 0, r0, 0, pc + 4 + (((op >> 3) & 0x1f) << 1 | (op >> 9 & 1) << 6));
			break;
		case 2:
			{
				static const uint8_t ops[4] = { OP_SXTH, OP_SXTB, OP_UXTH, OP_UXTB };
				set(ops[(op >> 6) & 3], r0, 15, r3, 0);
			}
			break;
		case 4: case 5: set(OP_STM, 0, 13, 0, (op & 0xff) | (BIT(op, 8) << 14)); d.s = 1; d.sh = 1; break;    // PUSH = STMDB SP!
		case 12: case 13: set(OP_LDM, 0, 13, 0, (op & 0xff) | (BIT(op, 8) << 15)); d.s = 1; break;            // POP = LDMIA SP!
		case 6: if ((op & 0xffe8) == 0xb660) set(OP_CPS, BIT(op, 4), 0, op & 3, 0); break;
		case 10:
			switch ((op >> 6) & 3)
			{
			case 0: set(OP_REV, r0, 0, r3, 0); break;
			case 1: set(OP_REV16, r0, 0, r3, 0); break;
			case 3: set(OP_REVSH, r0, 0, r3, 0); break;
			}
			break;
		case 14: set(OP_BKPT, 0, 0, 0, imm8); break;
		case 15:
			if (op & 15)
				set(OP_IT, 0, 0, 0, imm8);
			else
				switch ((op >> 4) & 15)
				{
				case 2: d.op = OP_WFE; break;
				case 3: d.op = OP_WFI; break;
				case 4: d.op = OP_SEV; break;
				default: d.op = OP_NOP; break;
				}
			break;
		}
		break;
	case 24: set(OP_STM, 0, r8, 0, imm8); d.s = 1; break;
	case 25: set(OP_LDM, 0, r8, 0, imm8); d.s = !BIT(op, r8); break;
	case 26: case 27:
		if (((op >> 8) & 15) == 15)
			set(OP_SVC, 0, 0, 0, imm8);
		else if (((op >> 8) & 15) != 14)
		{
			set(OP_BCC, 0, 0, 0, pc + 4 + (int32_t(int8_t(imm8)) << 1));
			d.ra = (op >> 8) & 15;
		}
		break;
	case 28: set(OP_B, 0, 0, 0, pc + 4 + (util::sext(op & 0x7ff, 11) << 1)); break;
	}
}

void cm33_core::decode32(dec &d, uint32_t pc, uint16_t h1, uint16_t h2)
{
	int const rn = h1 & 15, rd = (h2 >> 8) & 15, rt = (h2 >> 12) & 15, rm = h2 & 15;
	d.rd = rd;
	d.rn = rn;
	d.rm = rm;
	uint32_t const pc4 = (pc + 4) & ~3;

	// data processing opcode -> the _I form (0 = none)
	auto const dpop = [rn, rd] (int op, bool s) -> uint8_t
	{
		switch (op)
		{
		case 0: return (rd == 15 && s) ? OP_TST_I : OP_AND_I;
		case 1: return OP_BIC_I;
		case 2: return (rn == 15) ? OP_MOV_I : OP_ORR_I;
		case 3: return (rn == 15) ? OP_MVN_I : OP_ORN_I;
		case 4: return (rd == 15 && s) ? OP_TEQ_I : OP_EOR_I;
		case 8: return (rd == 15 && s) ? OP_CMN_I : OP_ADD_I;
		case 10: return OP_ADC_I;
		case 11: return OP_SBC_I;
		case 13: return (rd == 15 && s) ? OP_CMP_I : OP_SUB_I;
		case 14: return OP_RSB_I;
		}
		return OP_UNDEF;
	};

	switch ((h1 >> 11) & 3)
	{
	case 1:
		if (h1 & 0x400)
		{
			decode_fp(d, h1, h2);
			return;
		}
		if (h1 & 0x200)
		{
			// data processing, shifted register
			bool const s = BIT(h1, 4);
			int const op = (h1 >> 5) & 15;
			int const n = ((h2 >> 10) & 0x1c) | ((h2 >> 6) & 3);
			int type = (h2 >> 4) & 3;
			if (op == 6)
			{
				d.op = OP_PKH;
				d.sh = BIT(h2, 5);
				d.ra = n;
				return;
			}
			uint8_t const o = dpop(op, s);
			if (o == OP_UNDEF)
				return;
			d.s = s ? 1 : 0;
			if (!n && type == LSL)
				d.op = o + 1;
			else
			{
				if (!n && type == ROR) type = RRX;
				d.op = o + 2;
				d.sh = type;
				d.ra = n ? n : 32;
			}
			return;
		}
		if (!(h1 & 0x40))
		{
			// LDM / STM
			int const mode = (h1 >> 7) & 3;
			if (mode != 1 && mode != 2)
				return;
			d.op = BIT(h1, 4) ? OP_LDM : OP_STM;
			d.s = BIT(h1, 5);
			d.sh = (mode == 2);
			d.imm = h2;
			if (BIT(h1, 4) && BIT(h2, rn))
				d.s = 0;
			return;
		}
		if (h1 == 0xe97f && h2 == 0xe97f)
		{
			d.op = OP_NOP;      // SG
			return;
		}
		if (h1 & 0x0120)
		{
			// LDRD / STRD: rd = rt, ra = rt2; sh bit 0 = pre-indexed, s = writeback
			d.op = BIT(h1, 4) ? OP_LDRD : OP_STRD;
			d.rd = rt;
			d.ra = rd;
			d.imm = (h2 & 0xff) * 4;
			if (!BIT(h1, 7)) d.imm = -d.imm;
			d.sh = BIT(h1, 8);
			d.s = BIT(h1, 5);
			if (rn == 15)
			{
				d.imm += pc4;
				d.rn = 16;
			}
			return;
		}
		// exclusives, load-acquire / store-release, table branches: ra = size, sh = result register
		if (!BIT(h1, 7))
		{
			d.imm = (h2 & 0xff) * 4;
			d.ra = 4;
			d.rd = rt;
			d.sh = rd;
			if (BIT(h1, 4))
				d.op = OP_LDREX;
			else if (rt == 15)
			{
				d.op = OP_TT;
				d.rd = rd;
			}
			else
				d.op = OP_STREX;
			return;
		}
		if (BIT(h1, 4) && (h2 & 0xe0) == 0)
		{
			d.op = BIT(h2, 4) ? OP_TBH : OP_TBB;
			return;
		}
		d.rd = rt;
		d.sh = rm;
		d.ra = 1 << ((h2 >> 4) & 3);
		if (d.ra == 8)
			return;
		switch ((h2 >> 6) & 3)
		{
		case 1: case 3: d.op = BIT(h1, 4) ? OP_LDREX : OP_STREX; break;
		case 2: d.op = BIT(h1, 4) ? OP_LDA : OP_STL; break;
		}
		return;

	case 2:
		if (!(h2 & 0x8000))
		{
			uint32_t const imm12 = ((h1 & 0x400) << 1) | ((h2 >> 4) & 0x700) | (h2 & 0xff);
			if (!(h1 & 0x200))
			{
				// modified immediate; sh = 1: the logical operations take their carry from bit 31
				bool const s = BIT(h1, 4);
				d.op = dpop((h1 >> 5) & 15, s);
				d.s = s ? 1 : 0;
				uint32_t const b = imm12 & 0xff;
				if (!(imm12 & 0xc00))
					switch ((imm12 >> 8) & 3)
					{
					case 0: d.imm = b; break;
					case 1: d.imm = b | b << 16; break;
					case 2: d.imm = b << 8 | b << 24; break;
					case 3: d.imm = b * 0x01010101; break;
					}
				else
				{
					d.imm = ror32(0x80 | (imm12 & 0x7f), imm12 >> 7);
					d.sh = 1;
				}
				return;
			}
			int const lsb = ((h2 >> 10) & 0x1c) | ((h2 >> 6) & 3), w = h2 & 31;
			switch ((h1 >> 4) & 31)
			{
			case 0x00: if (rn == 15) { d.op = OP_MOV_I; d.imm = pc4 + imm12; } else { d.op = OP_ADD_I; d.imm = imm12; } break;
			case 0x0a: if (rn == 15) { d.op = OP_MOV_I; d.imm = pc4 - imm12; } else { d.op = OP_SUB_I; d.imm = imm12; } break;
			case 0x04: d.op = OP_MOV_I; d.imm = imm12 | (rn << 12); break;
			case 0x0c: d.op = OP_MOVT; d.imm = (imm12 | (rn << 12)) << 16; break;
			case 0x10: case 0x12: case 0x18: case 0x1a:
				d.op = BIT(h1, 7) ? OP_USAT : OP_SSAT;
				d.imm = BIT(h1, 7) ? w : w + 1;
				d.rm = lsb;
				d.sh = BIT(h1, 5) ? (lsb ? ASR : 16) : LSL;
				break;
			case 0x14: d.op = OP_SBFX; d.sh = lsb; d.ra = w + 1; break;
			case 0x1c: d.op = OP_UBFX; d.sh = lsb; d.ra = w + 1; break;
			case 0x16: d.op = OP_BFI; d.sh = lsb; d.ra = w; d.imm = (w >= lsb) ? make_bitmask<uint32_t>(w - lsb + 1) << lsb : 0; break;
			}
			return;
		}
		if (h2 & 0x1000)
		{
			// B.W / BL
			uint32_t const s = BIT(h1, 10), i1 = !(BIT(h2, 13) ^ s), i2 = !(BIT(h2, 11) ^ s);
			uint32_t const o = (s << 24) | (i1 << 23) | (i2 << 22) | ((h1 & 0x3ff) << 12) | ((h2 & 0x7ff) << 1);
			d.imm = pc + 4 + util::sext(o, 25);
			d.op = BIT(h2, 14) ? OP_BL : OP_B;
			return;
		}
		if (h2 & 0x4000)
			return;
		if ((h1 & 0x380) != 0x380)
		{
			uint32_t const o = (BIT(h1, 10) << 20) | (BIT(h2, 11) << 19) | (BIT(h2, 13) << 18) | ((h1 & 0x3f) << 12) | ((h2 & 0x7ff) << 1);
			d.op = OP_BCC;
			d.ra = (h1 >> 6) & 15;
			d.imm = pc + 4 + util::sext(o, 21);
			return;
		}
		switch ((h1 >> 4) & 0x7f)
		{
		case 0x38: case 0x39: d.op = OP_MSR; d.imm = h2 & 0xff; d.ra = (h2 >> 10) & 3; break;
		case 0x3a:
			d.op = OP_NOP;
			switch (h2 & 0xff) { case 2: d.op = OP_WFE; break; case 3: d.op = OP_WFI; break; case 4: d.op = OP_SEV; break; }
			break;
		case 0x3b: d.op = (((h2 >> 4) & 15) == 2) ? OP_CLREX : OP_NOP; break;
		case 0x3e: case 0x3f: d.op = OP_MRS; d.imm = h2 & 0xff; break;
		}
		return;

	case 3:
		if (h1 & 0x400)
		{
			decode_fp(d, h1, h2);
			return;
		}
		if (!(h1 & 0x200))
		{
			// single loads and stores
			int const size = (h1 >> 5) & 3;
			bool const load = BIT(h1, 4), sgn = BIT(h1, 8);
			static const uint8_t lops[2][4] = { { OP_LDRB_I, OP_LDRH_I, OP_LDR_I, 0 }, { OP_LDRSB_I, OP_LDRSH_I, 0, 0 } };
			static const uint8_t sops[4] = { OP_STRB_I, OP_STRH_I, OP_STR_I, 0 };
			uint8_t const o = load ? lops[sgn][size] : sgn ? 0 : sops[size];
			d.rd = rt;
			if (!o)
				return;
			if (load && rt == 15 && size != 2)
			{
				d.op = OP_NOP;      // PLD / PLI
				return;
			}
			if (rn == 15)
			{
				if (!load) return;
				d.imm = pc4 + (BIT(h1, 7) ? (h2 & 0xfff) : -(h2 & 0xfff));
				if (o == OP_LDR_I)
					d.op = OP_LDRLIT;
				else
				{
					d.op = o;
					d.rn = 16;      // (reads as 0)
				}
			}
			else if (BIT(h1, 7))
			{
				d.op = o;
				d.imm = h2 & 0xfff;
			}
			else if (!(h2 & 0x800))
			{
				d.op = o + 1;
				d.ra = (h2 >> 4) & 3;
			}
			else
			{
				uint32_t const imm = BIT(h2, 9) ? (h2 & 0xff) : -(h2 & 0xff);
				d.imm = imm;
				if (BIT(h2, 8))
				{
					d.op = o + 2;
					d.sh = BIT(h2, 10);
				}
				else
					d.op = o;
			}
			return;
		}
		if (!(h1 & 0x100))
		{
			int const op1 = (h1 >> 4) & 15, op2 = (h2 >> 4) & 15;
			if (rt != 15)
				return;
			if (op1 < 8 && op2 == 0)
			{
				d.op = OP_SHIFT;
				d.sh = op1 >> 1;
				d.s = op1 & 1;
			}
			else if (op1 < 6 && op2 >= 8)
			{
				static const uint8_t ops[6] = { OP_SXTH, OP_UXTH, OP_DSP, OP_DSP, OP_SXTB, OP_UXTB };
				d.op = ops[op1];
				d.ra = (op2 & 3) * 8;
			}
			else if (op1 >= 8 && (op2 & 0xc) == 8)
			{
				if (op1 == 9)
				{
					static const uint8_t ops[4] = { OP_REV, OP_REV16, OP_RBIT, OP_REVSH };
					d.op = ops[op2 & 3];
				}
				else if (op1 == 11 && op2 == 8)
					d.op = OP_CLZ;
				else if (op1 == 8 || (op1 == 10 && op2 == 8))
					d.op = OP_DSP;
			}
			else if (op1 >= 8 && op2 < 8)
				d.op = OP_DSP;
			return;
		}
		if (!(h1 & 0x80))
		{
			int const op1 = (h1 >> 4) & 7, op2 = (h2 >> 4) & 15;
			d.ra = rt;
			if (op1 == 0 && op2 == 0) d.op = (rt == 15) ? OP_MUL : OP_MLA;
			else if (op1 == 0 && op2 == 1) d.op = OP_MLS;
			else d.op = OP_DSP;
			return;
		}
		{
			// long multiplies and divides: ra = the low register, rd = the high one
			int const op1 = (h1 >> 4) & 7, op2 = (h2 >> 4) & 15;
			d.ra = rt;
			switch (op1)
			{
			case 0: d.op = OP_SMULL; break;
			case 1: d.op = OP_SDIV; break;
			case 2: d.op = OP_UMULL; break;
			case 3: d.op = OP_UDIV; break;
			case 4: d.op = (op2 == 0) ? OP_SMLAL : OP_DSP; break;
			case 5: d.op = OP_DSP; break;
			case 6: d.op = (op2 == 0) ? OP_UMLAL : (op2 == 6) ? OP_UMAAL : OP_UNDEF; break;
			}
		}
		return;
	}
}

void cm33_core::decode_fp(dec &d, uint16_t h1, uint16_t h2)
{
	int const cp = (h2 >> 8) & 15;
	if (cp != 10 && cp != 11)
	{
		d.op = OP_COPROC;
		return;
	}
	int const sd = ((h2 >> 11) & 0x1e) | BIT(h1, 6);
	int const sn = ((h1 << 1) & 0x1e) | BIT(h2, 7);
	int const sm = ((h2 << 1) & 0x1e) | BIT(h2, 5);
	d.op = OP_FP;
	if ((h1 & 0xfe00) == 0xec00)
	{
		if ((h1 & 0x1a0) == 0)
			return;                         // two core registers: exec_fp
		bool const load = BIT(h1, 4), up = BIT(h1, 7);
		int const imm8 = h2 & 0xff;
		d.rn = h1 & 15;
		d.rd = (cp == 11) ? (h2 >> 11) & 0x1e : sd;
		if (BIT(h1, 8) && !BIT(h1, 5))
		{
			d.op = load ? OP_VLDR : OP_VSTR;
			d.ra = (cp == 11) ? 2 : 1;
			d.imm = up ? imm8 * 4 : -(imm8 * 4);
			if (d.rn == 15)
			{
				d.imm += (d.pc + 4) & ~3;
				d.rn = 16;
			}
		}
		else
		{
			d.op = load ? OP_VLDM : OP_VSTM;
			d.imm = imm8 & ((cp == 11) ? 0xfe : 0xff);
			d.s = BIT(h1, 5);
			d.sh = BIT(h1, 8);              // decrement before
		}
		return;
	}
	if ((h1 & 0xff00) != 0xee00 || cp != 10)
		return;
	if (BIT(h2, 4))
	{
		int const rt = (h2 >> 12) & 15;
		if ((h1 & 0xe0) == 0)
		{
			d.op = BIT(h1, 4) ? OP_VMOV_RS : OP_VMOV_SR;
			d.rd = rt;
			d.rn = sn;
		}
		else if (h1 == 0xeef1 && rt == 15)
			d.op = OP_VMRS_APSR;
		return;
	}
	d.rd = sd;
	d.rn = sn;
	d.rm = sm;
	bool const op = BIT(h2, 6);
	switch ((h1 >> 4) & 0xb)
	{
	case 0x0: d.op = op ? OP_VMLS : OP_VMLA; break;
	case 0x2: if (!op) d.op = OP_VMUL; break;
	case 0x3: d.op = op ? OP_VSUB : OP_VADD; break;
	case 0x8: if (!op) d.op = OP_VDIV; break;
	case 0xa: d.op = op ? OP_VFMS : OP_VFMA; break;
	case 0xb:
		if (!op)
		{
			uint32_t const imm8 = ((h1 & 15) << 4) | (h2 & 15);
			d.op = OP_VMOVI;
			d.imm = (BIT(imm8, 7) << 31) | ((BIT(imm8, 6) ? 0x1f : 0x20) << 25) | ((imm8 & 0x3f) << 19);
		}
		else
			switch (((h1 & 15) << 1) | BIT(h2, 7))
			{
			case 0x00: d.op = OP_VMOV; break;
			case 0x01: d.op = OP_VABS; break;
			case 0x02: d.op = OP_VNEG; break;
			case 0x03: d.op = OP_VSQRT; break;
			case 0x08: case 0x09: d.op = OP_VCMP; break;
			case 0x0a: case 0x0b: d.op = OP_VCMPZ; break;
			}
		break;
	}
}


/***************************************************************************
    less frequent instructions, decoded as they run
***************************************************************************/

void cm33_core::undefined(uint32_t raw)
{
	m_host.cm33_fault(*this, util::string_format("undefined instruction %04x %04x at %08x (lr %08x)", raw & 0xffff, raw >> 16, m_pc, m_r[14]));
	m_running = false;
	m_icount = 0;
}

void cm33_core::exec_dsp(uint32_t raw)
{
	uint16_t const h1 = raw, h2 = raw >> 16;
	int const rn = h1 & 15, rm = h2 & 15, rd = (h2 >> 8) & 15, ra = (h2 >> 12) & 15;
	uint32_t const n = m_r[rn], m = m_r[rm];
	int const op1 = (h1 >> 4) & 15, op2 = (h2 >> 4) & 15;
	bool q = false;

	auto const half = [] (uint32_t v, int top) -> int32_t { return int16_t(top ? v >> 16 : v); };
	auto const acc = [this, ra] (int64_t v) -> uint32_t
	{
		int64_t const r = v + ((ra == 15) ? 0 : int64_t(int32_t(m_r[ra])));
		if (r != int32_t(r)) m_q = 1;
		return uint32_t(r);
	};

	if ((h1 & 0xff00) == 0xfa00)
	{
		if (op1 < 8)
		{
			// SXTAB16 / UXTAB16
			uint32_t const v = ror32(m, (op2 & 3) * 8), a = (rn == 15) ? 0 : n;
			uint32_t const lo = BIT(op1, 0) ? (v & 0xff) : uint32_t(int32_t(int8_t(v)));
			uint32_t const hi = BIT(op1, 0) ? ((v >> 16) & 0xff) : uint32_t(int32_t(int8_t(v >> 16)));
			m_r[rd] = ((a + lo) & 0xffff) | (((a >> 16) + hi) << 16);
			return;
		}
		if (op2 >= 8)
		{
			if (op1 == 10)
			{
				uint32_t r = 0;     // SEL
				for (int i = 0; i < 4; i++)
					r |= (BIT(m_ge, i) ? n : m) & (0xff << (8 * i));
				m_r[rd] = r;
				return;
			}
			int64_t b = int32_t(n);
			if (BIT(op2, 0)) b = sat_signed(b * 2, 32, q);
			m_r[rd] = sat_signed(BIT(op2, 1) ? int32_t(m) - b : int32_t(m) + b, 32, q);
			if (q) m_q = 1;
			return;
		}

		// parallel add and subtract: 0 plain (sets GE), 1 saturating, 2 halving; bit 2: unsigned
		int const mode = op2 & 3;
		bool const uns = BIT(op2, 2);
		uint32_t r = 0, ge = 0;
		if (op1 == 8 || op1 == 12)
		{
			for (int i = 0; i < 4; i++)
			{
				int const x = uns ? int(uint8_t(n >> (8 * i))) : int(int8_t(n >> (8 * i)));
				int const y = uns ? int(uint8_t(m >> (8 * i))) : int(int8_t(m >> (8 * i)));
				int v = (op1 == 8) ? x + y : x - y;
				if (mode == 0) { if (uns && op1 == 8 ? v >= 0x100 : v >= 0) ge |= 1 << i; }
				else if (mode == 1) v = uns ? int(sat_unsigned(v, 8, q)) : sat_signed(v, 8, q);
				else v >>= 1;
				r |= uint32_t(v & 0xff) << (8 * i);
			}
		}
		else
		{
			// 9: add16, 13: sub16, 10: ASX, 14: SAX
			for (int i = 0; i < 2; i++)
			{
				bool const cross = (op1 == 10 || op1 == 14);
				bool const add = (op1 == 9) || (op1 == 10 && i == 1) || (op1 == 14 && i == 0);
				int const j = cross ? 1 - i : i;
				int const x = uns ? int(uint16_t(n >> (16 * i))) : int(int16_t(n >> (16 * i)));
				int const y = uns ? int(uint16_t(m >> (16 * j))) : int(int16_t(m >> (16 * j)));
				int v = add ? x + y : x - y;
				if (mode == 0) { if (uns && add ? v >= 0x10000 : v >= 0) ge |= 3 << (2 * i); }
				else if (mode == 1) v = uns ? int(sat_unsigned(v, 16, q)) : sat_signed(v, 16, q);
				else v >>= 1;
				r |= uint32_t(v & 0xffff) << (16 * i);
			}
		}
		if (mode == 0) m_ge = ge;
		m_r[rd] = r;
		return;
	}

	if (!BIT(h1, 7))
	{
		switch (op1 & 7)
		{
		case 1: m_r[rd] = acc(int64_t(half(n, BIT(op2, 1))) * half(m, BIT(op2, 0))); return;
		case 2:
		case 4:
			{
				int64_t const p1 = int64_t(half(n, 0)) * half(m, BIT(op2, 0)), p2 = int64_t(half(n, 1)) * half(m, !BIT(op2, 0));
				m_r[rd] = acc(((op1 & 7) == 2) ? p1 + p2 : p1 - p2);
				return;
			}
		case 3: m_r[rd] = acc((int64_t(int32_t(n)) * half(m, BIT(op2, 0))) >> 16); return;
		case 5:
		case 6:
			{
				int64_t const a = (ra == 15) ? 0 : int64_t(uint64_t(m_r[ra]) << 32);
				int64_t const p = int64_t(int32_t(n)) * int32_t(m);
				int64_t v = ((op1 & 7) == 5) ? a + p : a - p;
				if (BIT(op2, 0)) v += 0x80000000;
				m_r[rd] = uint32_t(uint64_t(v) >> 32);
				return;
			}
		case 7:
			{
				uint32_t s = (ra == 15) ? 0 : m_r[ra];
				for (int i = 0; i < 4; i++)
					s += abs(int(uint8_t(n >> (8 * i))) - int(uint8_t(m >> (8 * i))));
				m_r[rd] = s;
				return;
			}
		}
	}
	else
	{
		uint64_t a = (uint64_t(m_r[rd]) << 32) | m_r[ra];
		bool ok = true;
		if ((op1 & 7) == 4 && (op2 & 12) == 8)
			a += int64_t(half(n, BIT(op2, 1))) * half(m, BIT(op2, 0));
		else if (((op1 & 7) == 4 || (op1 & 7) == 5) && (op2 & 14) == 12)
		{
			int64_t const p1 = int64_t(half(n, 0)) * half(m, BIT(op2, 0)), p2 = int64_t(half(n, 1)) * half(m, !BIT(op2, 0));
			a += ((op1 & 7) == 4) ? p1 + p2 : p1 - p2;
		}
		else
			ok = false;
		if (ok)
		{
			m_r[ra] = uint32_t(a);
			m_r[rd] = uint32_t(a >> 32);
			return;
		}
	}
	undefined(raw);
}

void cm33_core::exec_coproc(uint32_t raw)
{
	uint16_t const h1 = raw, h2 = raw >> 16;
	int const cp = (h2 >> 8) & 15, rt = h2 >> 12, crm = h2 & 15;
	if ((h1 & 0xefe0) == 0xec40)
	{
		// MCRR / MRRC
		int const rt2 = h1 & 15, op = (h2 >> 4) & 15;
		if (BIT(h1, 4))
		{
			uint64_t const v = m_host.cm33_coproc_r(*this, cp, op, 0, crm, true);
			m_r[rt] = uint32_t(v);
			m_r[rt2] = uint32_t(v >> 32);
		}
		else
			m_host.cm33_coproc_w(*this, cp, op, 0, crm, m_r[rt], m_r[rt2], true);
		return;
	}
	if ((h1 & 0xef00) == 0xee00)
	{
		int const crn = h1 & 15;
		if (!BIT(h2, 4))
		{
			// CDP: bit 8 of the operation tells it from an MCR
			m_host.cm33_coproc_w(*this, cp, 0x100 | ((h1 >> 4) & 15) << 3 | ((h2 >> 5) & 7), crn, crm, rt, 0, false);
			return;
		}
		int const op = ((h1 >> 5) & 7) | (((h2 >> 5) & 7) << 4);
		if (BIT(h1, 4))
		{
			uint32_t const v = uint32_t(m_host.cm33_coproc_r(*this, cp, op, crn, crm, false));
			if (rt == 15)
			{
				m_fn = v;
				m_fz = BIT(v, 30) ? 0 : 1;
				m_fc = BIT(v, 29);
				m_fv = v << 3;
			}
			else
				m_r[rt] = v;
		}
		else
			m_host.cm33_coproc_w(*this, cp, op, crn, crm, m_r[rt], 0, false);
		return;
	}
	undefined(raw);
}

void cm33_core::exec_fp(uint32_t raw)
{
	uint16_t const h1 = raw, h2 = raw >> 16;
	int const sd = ((h2 >> 11) & 0x1e) | BIT(h1, 6);
	int const sn = ((h1 << 1) & 0x1e) | BIT(h2, 7);
	int const sm = ((h2 << 1) & 0x1e) | BIT(h2, 5);
	bool const dbl = BIT(h2, 8);

	if ((h1 & 0xffe0) == 0xec40)
	{
		// two core registers and two singles (or a double)
		int const s = dbl ? (h2 << 1) & 0x1e : sm;
		int const rt = h2 >> 12, rt2 = h1 & 15;
		if (BIT(h1, 4)) { m_r[rt] = m_s[s].u; m_r[rt2] = m_s[(s + 1) & 31].u; }
		else { m_s[s].u = m_r[rt]; m_s[(s + 1) & 31].u = m_r[rt2]; }
		return;
	}

	if ((h1 & 0xff00) == 0xfe00 && !dbl)
	{
		float const n = m_s[sn].f, m = m_s[sm].f;
		if (!BIT(h1, 7))
		{
			static const uint8_t conds[4] = { 0, 6, 10, 12 };       // VSEL EQ, VS, GE, GT
			m_s[sd].u = cond(conds[(h1 >> 4) & 3]) ? m_s[sn].u : m_s[sm].u;
			return;
		}
		if ((h1 & 0xb0) == 0x80)
		{
			// VMAXNM / VMINNM
			bool const min = BIT(h2, 6);
			if (std::isnan(n)) m_s[sd].f = m;
			else if (std::isnan(m)) m_s[sd].f = n;
			else if (n == m) m_s[sd].u = min ? (m_s[sn].u | m_s[sm].u) : (m_s[sn].u & m_s[sm].u);
			else m_s[sd].f = (min ? n < m : n > m) ? n : m;
			return;
		}
		double r;
		switch (h1 & 3)
		{
		case 0: r = std::round(double(m)); break;                   // away from zero
		case 1: r = std::nearbyint(double(m)); break;
		case 2: r = std::ceil(double(m)); break;
		default: r = std::floor(double(m)); break;
		}
		if ((h1 & 0xbc) == 0xb8) { m_s[sd].f = std::copysign(float(r), m); return; }                   // VRINTA/N/P/M
		if ((h1 & 0xbc) == 0xbc) { m_s[sd].u = BIT(h2, 7) ? uint32_t(f_to_s32(r)) : f_to_u32(r); return; }     // VCVTA/N/P/M
		undefined(raw);
		return;
	}

	if ((h1 & 0xff00) != 0xee00)
	{
		undefined(raw);
		return;
	}

	if (BIT(h2, 4))
	{
		int const rt = h2 >> 12;
		if (h1 == 0xeee1) { m_fpscr = m_r[rt]; return; }
		if (h1 == 0xeef1) { m_r[rt] = m_fpscr; return; }
		if ((h1 & 0xfff0) == 0xeef0) { m_r[rt] = ((h1 & 15) == 7) ? 0x10110021 : ((h1 & 15) == 6) ? 0x11000011 : 0x410fd211; return; }
		if (dbl && (h1 & 0xffd0) == 0xee00) { m_s[((h1 << 1) & 0x1e) | BIT(h1, 5)].u = m_r[rt]; return; }
		if (dbl && (h1 & 0xffd0) == 0xee10) { m_r[rt] = m_s[((h1 << 1) & 0x1e) | BIT(h1, 5)].u; return; }
		undefined(raw);
		return;
	}
	if (dbl)
	{
		undefined(raw);
		return;
	}

	float const n = m_s[sn].f, m = m_s[sm].f, a = m_s[sd].f;
	bool const op = BIT(h2, 6);
	switch ((h1 >> 4) & 0xb)
	{
	case 0x1: { volatile float const p = n * m; m_s[sd].f = op ? -a - p : -a + p; } return;     // VNMLA, VNMLS
	case 0x2: m_s[sd].f = -(n * m); return;                                     // VNMUL
	case 0x9: m_s[sd].f = op ? std::fma(-n, m, -a) : std::fma(n, m, -a); return;    // VFNMA, VFNMS
	case 0xb:
		{
			int const opc2 = h1 & 15;
			bool const t = BIT(h2, 7);
			switch (opc2)
			{
			case 2: m_s[sd].f = half_to_float(t ? m_s[sm].u >> 16 : m_s[sm].u); return;
			case 3:
				{
					uint32_t const h = float_to_half(m);
					m_s[sd].u = t ? (m_s[sd].u & 0xffff) | (h << 16) : (m_s[sd].u & 0xffff0000) | h;
				}
				return;
			case 6: m_s[sd].f = t ? std::trunc(m) : std::nearbyint(m); return;
			case 7: if (!t) { m_s[sd].f = std::nearbyint(m); return; } break;
			case 8: m_s[sd].f = t ? float(m_s[sm].i) : float(m_s[sm].u); return;
			case 12: m_s[sd].u = f_to_u32(t ? double(m) : std::nearbyint(double(m))); return;
			case 13: m_s[sd].i = f_to_s32(t ? double(m) : std::nearbyint(double(m))); return;
			case 10: case 11: case 14: case 15:
				{
					// fixed point, in place
					int const size = t ? 32 : 16;
					int const frac = size - (((h2 << 1) & 0x1e) | BIT(h2, 5));
					bool const uns = opc2 & 1;
					if (opc2 < 12)
					{
						double v;
						if (size == 32) v = uns ? double(m_s[sd].u) : double(m_s[sd].i);
						else v = uns ? double(uint16_t(m_s[sd].u)) : double(int16_t(m_s[sd].u));
						m_s[sd].f = float(std::ldexp(v, -frac));
					}
					else
					{
						double const v = std::trunc(std::ldexp(double(a), frac));
						bool q = false;
						if (std::isnan(a)) m_s[sd].u = 0;
						else if (size == 32) m_s[sd].u = uns ? f_to_u32(v) : uint32_t(f_to_s32(v));
						else if (uns) m_s[sd].u = sat_unsigned(f_to_s32(v), 16, q);
						else m_s[sd].i = sat_signed(f_to_s32(v), 16, q);
					}
				}
				return;
			}
		}
		break;
	}
	undefined(raw);
}


/***************************************************************************
    the interpreter
***************************************************************************/

void cm33_core::run(int cycles)
{
	m_total += cycles;
	m_icount += cycles;
	if (!m_running)
	{
		m_icount = 0;
		return;
	}
	if (BIT(m_syst_csr, 0))
		update_systick();
	m_pc = m_npc;
	m_loop_whole = false;

	while (m_icount > 0)
	{
		if (UNEXPECTED(m_attn || m_sleeping))
		{
			if (!attention())
			{
				m_icount = 0;
				break;
			}
		}

		uint32_t const pc = m_npc;
		m_pc = pc;
		uint32_t off = pc - m_fbase;
		if (UNEXPECTED(off >= m_fsize))
		{
			if (!fetch_region(pc))
			{
				if (pc < 0x8000)
				{
					m_npc = pc;
					m_host.cm33_rom_call(*this, pc);
					m_icount -= 20;
					if (!m_running) { m_icount = 0; break; }
					continue;
				}
				m_host.cm33_fault(*this, util::string_format("execution outside of memory at %08x (lr %08x)", pc, m_r[14]));
				m_running = false;
				m_icount = 0;
				break;
			}
			off = pc - m_fbase;
		}
		uint32_t raw;
		memcpy(&raw, m_fptr + off, 4);
		dec &d = m_cache[(pc >> 1) & (CACHE_SIZE - 1)];
		if (UNEXPECTED(d.pc != pc || d.raw != raw))
			decode(d, pc, raw);

		// A branch, not an addition: predicted, it lets the next fetch start before this one's length is known, which
		// is worth more than half again the speed. The empty asm keeps compilers from turning it back into arithmetic.
		if (d.len == 2)
		{
			m_npc = pc + 2;
			KEEP_BRANCH;
		}
		else
		{
			m_npc = pc + 4;
			KEEP_BRANCH;
		}
		m_icount--;
		m_ninstr++;

		uint32_t sflag = 3;
		if (UNEXPECTED(m_it))
		{
			int const c = m_it >> 4;
			m_it = (m_it & 7) ? (m_it & 0xe0) | ((m_it << 1) & 0x1f) : 0;
			sflag = 1;
			if (!cond(c))
				continue;
		}
		m_r[15] = pc + 4;

#define RD m_r[d.rd]
#define RN m_r[d.rn]
#define RM m_r[d.rm]
#define SF (d.s & sflag)
#define LOGIC(n, expr) \
		case OP_##n##_I: { uint32_t const b = d.imm; uint32_t const r = expr; if (SF) { m_fn = m_fz = r; if (d.sh) m_fc = b >> 31; } RD = r; } break; \
		case OP_##n##_R: { uint32_t const b = RM; uint32_t const r = expr; if (SF) m_fn = m_fz = r; RD = r; } break; \
		case OP_##n##_S: { uint32_t c = m_fc; uint32_t const b = shift(RM, d.sh, d.ra, c); uint32_t const r = expr; if (SF) { m_fn = m_fz = r; m_fc = c; } RD = r; } break;
#define TEST(n, expr) \
		case OP_##n##_I: { uint32_t const b = d.imm; m_fn = m_fz = expr; if (d.sh) m_fc = b >> 31; } break; \
		case OP_##n##_R: { uint32_t const b = RM; m_fn = m_fz = expr; } break; \
		case OP_##n##_S: { uint32_t c = m_fc; uint32_t const b = shift(RM, d.sh, d.ra, c); m_fn = m_fz = expr; m_fc = c; } break;
#define ARITH1(b, x, y, cin) if (SF) RD = add_flags(x, y, cin); else RD = (x) + (y) + (cin);
#define ARITH(n, x, y, cin) \
		case OP_##n##_I: { uint32_t const a = RN, b = d.imm; ARITH1(b, x, y, cin) } break; \
		case OP_##n##_R: { uint32_t const a = RN, b = RM; ARITH1(b, x, y, cin) } break; \
		case OP_##n##_S: { uint32_t c = 0; uint32_t const a = RN, b = shift(RM, d.sh, d.ra, c); ARITH1(b, x, y, cin) } break;
#define CMPOP(n, x, y, cin) \
		case OP_##n##_I: { uint32_t const a = RN, b = d.imm; add_flags(x, y, cin); } break; \
		case OP_##n##_R: { uint32_t const a = RN, b = RM; add_flags(x, y, cin); } break; \
		case OP_##n##_S: { uint32_t c = 0; uint32_t const a = RN, b = shift(RM, d.sh, d.ra, c); add_flags(x, y, cin); } break;
#define BASE ((d.rn == 16) ? 0 : RN)
#define LOAD(n, expr) \
		case OP_##n##_I: { uint32_t const ad = BASE + d.imm; m_icount--; RD = expr; } break; \
		case OP_##n##_R: { uint32_t const ad = RN + (RM << d.ra); m_icount--; RD = expr; } break; \
		case OP_##n##_W: { uint32_t const wb = RN + d.imm; uint32_t const ad = d.sh ? wb : RN; m_icount--; uint32_t const v = expr; RN = wb; RD = v; } break;
#define STORE(n, N) \
		case OP_##n##_I: wr<N>(RN + d.imm, RD); break; \
		case OP_##n##_R: wr<N>(RN + (RM << d.ra), RD); break; \
		case OP_##n##_W: { uint32_t const wb = RN + d.imm; uint32_t const ad = d.sh ? wb : RN; uint32_t const v = RD; RN = wb; wr<N>(ad, v); } break;

		switch (d.op)
		{
		LOGIC(AND, RN & b)
		LOGIC(BIC, RN & ~b)
		LOGIC(ORR, RN | b)
		LOGIC(ORN, RN | ~b)
		LOGIC(EOR, RN ^ b)
		LOGIC(MOV, b)
		LOGIC(MVN, ~b)
		TEST(TST, RN & b)
		TEST(TEQ, RN ^ b)
		ARITH(ADD, a, b, 0)
		ARITH(ADC, a, b, m_fc)
		ARITH(SBC, a, ~b, m_fc)
		ARITH(SUB, a, ~b, 1)
		ARITH(RSB, ~a, b, 1)
		CMPOP(CMP, a, ~b, 1)
		CMPOP(CMN, a, b, 0)

		case OP_SHIFT:
			{
				uint32_t c = m_fc;
				uint32_t const r = shift(RN, d.sh, RM & 0xff, c);
				if (SF) { m_fn = m_fz = r; m_fc = c; }
				RD = r;
			}
			break;
		case OP_MUL: { uint32_t const r = RN * RM; if (SF) m_fn = m_fz = r; RD = r; } break;
		case OP_MLA: RD = RN * RM + m_r[d.ra]; break;
		case OP_MLS: RD = m_r[d.ra] - RN * RM; break;
		case OP_MOVT: RD = (RD & 0xffff) | d.imm; break;
		case OP_ADDPC: m_npc = (m_r[15] + RM) & ~1; m_icount--; break;
		case OP_MOVPC: m_npc = RM & ~1; m_icount--; break;

		case OP_BX: branch_exchange(RM); break;
		case OP_BLX: { uint32_t const t = RM; m_r[14] = m_npc | 1; m_npc = t & ~1; m_icount--; } break;
		case OP_B: m_npc = d.imm; m_icount--; if (d.imm <= pc) idle_loop(d.imm); break;
		case OP_BCC: if (cond(d.ra)) { m_npc = d.imm; m_icount--; if (d.imm <= pc) idle_loop(d.imm); } break;
		case OP_BL: m_r[14] = m_npc | 1; m_npc = d.imm; m_icount--; break;
		case OP_CBZ: if (!RN) { m_npc = d.imm; m_icount--; } break;
		case OP_CBNZ: if (RN) { m_npc = d.imm; m_icount--; } break;
		case OP_TBB: m_npc = pc + 4 + 2 * rd<1>(RN + RM); m_icount -= 2; break;
		case OP_TBH: m_npc = pc + 4 + 2 * rd<2>(RN + 2 * RM); m_icount -= 2; break;
		case OP_IT: m_it = d.imm; break;

		case OP_SXTB: RD = int32_t(int8_t(ror32(RM, d.ra))) + ((d.rn == 15) ? 0 : RN); break;
		case OP_SXTH: RD = int32_t(int16_t(ror32(RM, d.ra))) + ((d.rn == 15) ? 0 : RN); break;
		case OP_UXTB: RD = (ror32(RM, d.ra) & 0xff) + ((d.rn == 15) ? 0 : RN); break;
		case OP_UXTH: RD = (ror32(RM, d.ra) & 0xffff) + ((d.rn == 15) ? 0 : RN); break;
		case OP_REV: RD = swapendian_int32(RM); break;
		case OP_REV16: { uint32_t const v = RM; RD = ((v & 0x00ff00ff) << 8) | ((v >> 8) & 0x00ff00ff); } break;
		case OP_REVSH: RD = int32_t(int16_t(swapendian_int16(uint16_t(RM)))); break;
		case OP_RBIT: { uint32_t v = RM, r = 0; for (int i = 0; i < 32; i++, v >>= 1) r = (r << 1) | (v & 1); RD = r; } break;
		case OP_CLZ: RD = std::countl_zero(RM); break;
		case OP_UBFX: RD = (RN >> d.sh) & make_bitmask<uint32_t>(d.ra); break;
		case OP_SBFX: RD = uint32_t(int32_t(RN << ((32 - d.sh - d.ra) & 31)) >> (32 - d.ra)); break;
		case OP_BFI: RD = (RD & ~d.imm) | (((d.rn == 15) ? 0 : RN << d.sh) & d.imm); break;
		case OP_PKH:
			{
				uint32_t c = 0;
				uint32_t const v = shift(RM, d.sh ? ASR : LSL, (d.sh && !d.ra) ? 32 : d.ra, c);
				RD = d.sh ? (RN & 0xffff0000) | (v & 0xffff) : (RN & 0xffff) | (v & 0xffff0000);
			}
			break;
		case OP_SSAT:
		case OP_USAT:
			{
				bool q = false;
				if (d.sh == 16)
				{
					uint32_t const v = RN;
					uint32_t r = 0;
					for (int i = 0; i < 2; i++)
					{
						int32_t const h = int16_t(v >> (16 * i));
						r |= ((d.op == OP_SSAT ? uint32_t(sat_signed(h, d.imm, q)) : sat_unsigned(h, d.imm, q)) & 0xffff) << (16 * i);
					}
					RD = r;
				}
				else
				{
					int32_t const v = (d.sh == ASR) ? int32_t(RN) >> d.rm : int32_t(RN << d.rm);
					RD = (d.op == OP_SSAT) ? uint32_t(sat_signed(v, d.imm, q)) : sat_unsigned(v, d.imm, q);
				}
				if (q) m_q = 1;
			}
			break;

		case OP_SMULL: { int64_t const v = int64_t(int32_t(RN)) * int32_t(RM); m_r[d.ra] = uint32_t(v); RD = uint32_t(uint64_t(v) >> 32); } break;
		case OP_UMULL: { uint64_t const v = uint64_t(RN) * RM; m_r[d.ra] = uint32_t(v); RD = uint32_t(v >> 32); } break;
		case OP_SMLAL: { uint64_t const v = ((uint64_t(RD) << 32) | m_r[d.ra]) + uint64_t(int64_t(int32_t(RN)) * int32_t(RM)); m_r[d.ra] = uint32_t(v); RD = uint32_t(v >> 32); } break;
		case OP_UMLAL: { uint64_t const v = ((uint64_t(RD) << 32) | m_r[d.ra]) + uint64_t(RN) * RM; m_r[d.ra] = uint32_t(v); RD = uint32_t(v >> 32); } break;
		case OP_UMAAL: { uint64_t const v = uint64_t(RN) * RM + RD + m_r[d.ra]; m_r[d.ra] = uint32_t(v); RD = uint32_t(v >> 32); } break;
		case OP_SDIV:
			{
				int32_t const a = RN, b = RM;
				RD = !b ? 0 : (b == -1) ? 0 - uint32_t(a) : uint32_t(a / b);
				m_icount -= 5;
			}
			break;
		case OP_UDIV: { uint32_t const b = RM; RD = b ? RN / b : 0; m_icount -= 5; } break;

		case OP_LDR_I: { uint32_t const ad = BASE + d.imm; m_icount--; uint32_t const v = rd<4>(ad); if (d.rd == 15) branch_exchange(v); else RD = v; } break;
		case OP_LDR_R: { uint32_t const ad = RN + (RM << d.ra); m_icount--; uint32_t const v = rd<4>(ad); if (d.rd == 15) branch_exchange(v); else RD = v; } break;
		case OP_LDR_W: { uint32_t const wb = RN + d.imm; uint32_t const ad = d.sh ? wb : RN; m_icount--; uint32_t const v = rd<4>(ad); RN = wb; if (d.rd == 15) branch_exchange(v); else RD = v; } break;
		LOAD(LDRH, rd<2>(ad))
		LOAD(LDRB, rd<1>(ad))
		LOAD(LDRSH, uint32_t(int32_t(int16_t(rd<2>(ad)))))
		LOAD(LDRSB, uint32_t(int32_t(int8_t(rd<1>(ad)))))
		STORE(STR, 4)
		STORE(STRH, 2)
		STORE(STRB, 1)
		case OP_LDRLIT: m_icount--; { uint32_t const v = rd<4>(d.imm); if (d.rd == 15) branch_exchange(v); else RD = v; } break;

		case OP_LDM:
			{
				uint32_t const cnt = std::popcount(d.imm);
				uint32_t ad = d.sh ? RN - 4 * cnt : RN;
				uint32_t const wb = d.sh ? ad : ad + 4 * cnt;
				m_icount -= cnt;
				uint32_t target = 0;
				uint32_t base = RN;
				for (uint32_t l = d.imm & 0x7fff; l; l &= l - 1, ad += 4)
				{
					int const r = std::countr_zero(l);
					uint32_t const v = rd<4>(ad);
					if (r == d.rn) base = v; else m_r[r] = v;
				}
				if (BIT(d.imm, 15)) target = rd<4>(ad);
				RN = d.s ? wb : base;
				if (BIT(d.imm, 15)) branch_exchange(target);
			}
			break;
		case OP_STM:
			{
				uint32_t const cnt = std::popcount(d.imm);
				uint32_t ad = d.sh ? RN - 4 * cnt : RN;
				uint32_t const wb = d.sh ? ad : ad + 4 * cnt;
				m_icount -= cnt;
				for (uint32_t l = d.imm & 0x7fff; l; l &= l - 1, ad += 4)
					wr<4>(ad, m_r[std::countr_zero(l)]);
				if (d.s) RN = wb;
			}
			break;
		case OP_LDRD:
			{
				uint32_t const b = BASE, ad = d.sh ? b + d.imm : b;
				m_icount -= 2;
				uint32_t const v1 = rd<4>(ad), v2 = rd<4>(ad + 4);
				if (d.s) RN = b + d.imm;
				RD = v1;
				m_r[d.ra] = v2;
			}
			break;
		case OP_STRD:
			{
				uint32_t const b = BASE, ad = d.sh ? b + d.imm : b;
				m_icount--;
				uint32_t const v1 = RD, v2 = m_r[d.ra];
				if (d.s) RN = b + d.imm;
				wr<4>(ad, v1);
				wr<4>(ad + 4, v2);
			}
			break;

		// The cores never interleave within a slice, so an exclusive pair is a compare-and-swap
		case OP_LDREX:
			m_ex_addr = RN + d.imm;
			m_ex_val = read(m_ex_addr, d.ra);
			m_ex_valid = true;
			RD = m_ex_val;
			m_icount--;
			break;
		case OP_STREX:
			{
				uint32_t const ad = RN + d.imm, v = RD;
				if (m_ex_valid && m_ex_addr == ad && read(ad, d.ra) == m_ex_val)
				{
					write(ad, v, d.ra);
					m_r[d.sh] = 0;
				}
				else
					m_r[d.sh] = 1;
				m_ex_valid = false;
			}
			break;
		case OP_CLREX: m_ex_valid = false; break;
		case OP_LDA: RD = read(RN, d.ra); m_icount--; break;
		case OP_STL: write(RN, RD, d.ra); break;
		case OP_TT: RD = 0x004c0000; break;

		case OP_SVC:
			m_sys_pend |= 1 << 11;
			m_attn = true;
			break;
		case OP_BKPT:
			m_host.cm33_fault(*this, util::string_format("BKPT #%u at %08x (lr %08x)", d.imm, pc, m_r[14]));
			m_running = false;
			m_icount = 0;
			break;
		case OP_CPS:
			if (BIT(d.rm, 1)) m_primask = d.rd;
			if (BIT(d.rm, 0)) m_faultmask = d.rd;
			m_attn = true;
			break;
		case OP_MRS: RD = mrs(d.imm); break;
		case OP_MSR: msr(d.imm, d.ra, RN); break;
		case OP_WFI:
			m_sleeping = true;
			m_wfe = false;
			break;
		case OP_WFE:
			if (m_event)
				m_event = false;
			else
				m_sleeping = m_wfe = true;
			break;
		case OP_SEV: m_host.cm33_sev(); break;

		case OP_NOP: break;
		case OP_DSP: exec_dsp(raw); break;
		case OP_COPROC: exec_coproc(raw); break;
		case OP_FP: m_control |= 4; exec_fp(raw); break;

#define SD m_s[d.rd]
#define SN m_s[d.rn]
#define SM m_s[d.rm]
#define FPU(n) case OP_##n: m_control |= 4;
		case OP_VLDR:
			{
				uint32_t const ad = BASE + d.imm;
				m_control |= 4;
				m_icount -= d.ra;
				SD.u = rd<4>(ad);
				if (d.ra == 2) m_s[(d.rd + 1) & 31].u = rd<4>(ad + 4);
			}
			break;
		case OP_VSTR:
			{
				uint32_t const ad = BASE + d.imm;
				m_control |= 4;
				wr<4>(ad, SD.u);
				if (d.ra == 2) wr<4>(ad + 4, m_s[(d.rd + 1) & 31].u);
			}
			break;
		case OP_VLDM:
		case OP_VSTM:
			{
				uint32_t ad = d.sh ? RN - 4 * d.imm : RN;
				uint32_t const wb = d.sh ? ad : ad + 4 * d.imm;
				m_control |= 4;
				m_icount -= d.imm;
				for (uint32_t i = 0; i < d.imm; i++, ad += 4)
					if (d.op == OP_VLDM) m_s[(d.rd + i) & 31].u = rd<4>(ad);
					else wr<4>(ad, m_s[(d.rd + i) & 31].u);
				if (d.s) RN = wb;
			}
			break;
		FPU(VMUL) SD.f = SN.f * SM.f; break;
		FPU(VADD) SD.f = SN.f + SM.f; break;
		FPU(VSUB) SD.f = SN.f - SM.f; break;
		FPU(VMLA) { volatile float const p = SN.f * SM.f; SD.f = SD.f + p; m_icount -= 2; } break;
		FPU(VMLS) { volatile float const p = SN.f * SM.f; SD.f = SD.f - p; m_icount -= 2; } break;
		FPU(VFMA) SD.f = std::fma(SN.f, SM.f, SD.f); m_icount -= 2; break;
		FPU(VFMS) SD.f = std::fma(-SN.f, SM.f, SD.f); m_icount -= 2; break;
		FPU(VDIV) SD.f = SN.f / SM.f; m_icount -= 13; break;
		FPU(VSQRT) SD.f = std::sqrt(SM.f); m_icount -= 13; break;
		FPU(VMOV) SD.u = SM.u; break;
		FPU(VABS) SD.u = SM.u & 0x7fffffff; break;
		FPU(VNEG) SD.u = SM.u ^ 0x80000000; break;
		FPU(VMOVI) SD.u = d.imm; break;
		case OP_VCMP:
		case OP_VCMPZ:
			{
				float const a = SD.f, b = (d.op == OP_VCMP) ? SM.f : 0.0f;
				m_control |= 4;
				m_fpscr = (m_fpscr & 0x0fffffff) | ((a == b) ? 0x60000000 : (a < b) ? 0x80000000 : (a > b) ? 0x20000000 : 0x30000000);
			}
			break;
		case OP_VMOV_SR: m_control |= 4; SN.u = RD; break;
		case OP_VMOV_RS: m_control |= 4; RD = SN.u; break;
		case OP_VMRS_APSR:
			m_fn = m_fpscr;
			m_fz = BIT(m_fpscr, 30) ? 0 : 1;
			m_fc = BIT(m_fpscr, 29);
			m_fv = m_fpscr << 3;
			break;

		default: undefined(raw); break;
		}
	}
}
