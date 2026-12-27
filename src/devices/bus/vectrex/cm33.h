// license:BSD-3-Clause
// copyright-holders:okaz
/***************************************************************************

    ARM Cortex-M33 interpreter (ARMv8-M Mainline: Thumb-2, DSP extension,
    single precision FPU, M-profile exceptions, Secure state only)

    A plain C++ class rather than a cpu_device: the RP2350 of the UVMC2
    cartridge steps two of these in lockstep with its PIO blocks and with
    the Vectrex bus, half an E period at a time, which is much finer than
    the scheduler would want to switch between CPU devices.

    Written from the ARMv8-M Architecture Reference Manual.

***************************************************************************/
#ifndef MAME_BUS_VECTREX_CM33_H
#define MAME_BUS_VECTREX_CM33_H

#pragma once

#include <memory>
#include <string>

class cm33_core;

// runs translated code instead of interpreting it (cm33drc.cpp)
class cm33_jit
{
public:
	enum result { LEFT, TAIL, NONE };          // left after an instruction; too little time for the next ones; no code

	virtual ~cm33_jit() { }
	virtual result execute(cm33_core &core) = 0;
};

// what the cores share, and what the chip around them has to provide
class cm33_host
{
public:
	virtual ~cm33_host() { }

	virtual uint32_t cm33_io_read(cm33_core &core, uint32_t addr, int size) = 0;
	virtual void cm33_io_write(cm33_core &core, uint32_t addr, uint32_t data, int size) = 0;
	virtual void cm33_rom_call(cm33_core &core, uint32_t addr) = 0;     // execution reached the boot ROM
	virtual void cm33_coproc_w(cm33_core &core, int cp, int op, int crn, int crm, uint32_t lo, uint32_t hi, bool dual) = 0;
	virtual uint64_t cm33_coproc_r(cm33_core &core, int cp, int op, int crn, int crm, bool dual) = 0;
	virtual void cm33_sev() = 0;
	virtual void cm33_fault(cm33_core &core, const std::string &msg) = 0;

	static constexpr uint32_t SRAM_BASE = 0x20000000;
	static constexpr uint32_t SRAM_SIZE = 0x82000;
	static constexpr uint32_t PSRAM_SIZE = 0x800000;

	std::unique_ptr<uint8_t []> m_sram;     // SRAM_SIZE (+ slack for unaligned reads at the end)
	std::unique_ptr<uint8_t []> m_psram;    // PSRAM_SIZE
};

class cm33_core
{
	friend class cm33_drc;

public:
	cm33_core(cm33_host &host, int id);

	void reset(uint32_t vtor);
	void start(uint32_t vtor, uint32_t sp, uint32_t entry);
	void stop() { m_running = false; }
	bool running() const { return m_running; }
	void set_jit(cm33_jit *jit) { m_jit = jit; }

	// run `cycles` more clock cycles (what one slice overruns the next one gives back)
	void run(int cycles);

	void set_irq_line(int irq, bool state);
	void event() { m_event = true; m_attn = true; }

	int id() const { return m_id; }
	uint64_t cycles() const { return m_total - m_icount; }
	uint32_t reg(int n) const { return m_r[n]; }
	void set_reg(int n, uint32_t v) { m_r[n] = v; }
	uint32_t pc() const { return m_pc; }
	void rom_return() { m_npc = m_r[14] & ~1; }
	void note_side_effect() { m_poll_addr = 0; m_loop_pc = 0; }
	uint64_t instructions() const { return m_ninstr; }

	uint32_t read(uint32_t addr, int size);
	void write(uint32_t addr, uint32_t data, int size);

private:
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

	struct dec
	{
		uint32_t pc, raw, imm;
		uint8_t op, len, s, sh;       // s: 1 = sets flags always, 2 = only outside an IT block; sh: shift type
		uint8_t rd, rn, rm, ra;       // ra: shift amount, condition, accumulator...
	};

	template <int N> uint32_t rd(uint32_t addr);
	template <int N> void wr(uint32_t addr, uint32_t data);
	uint32_t slow_read(uint32_t addr, int size);
	void slow_write(uint32_t addr, uint32_t data, int size);
	uint32_t scs_read(uint32_t addr, int size);
	void scs_write(uint32_t addr, uint32_t data, int size);

	enum { RUN_ALL, RUN_BLOCK, RUN_ONE };       // to the end of the slice; or of straight-line code; one instruction
	template <int Mode> void interpret();
	void run_jit();

	void decode(dec &d, uint32_t pc, uint32_t raw);
	void decode16(dec &d, uint32_t pc, uint16_t op);
	void decode32(dec &d, uint32_t pc, uint16_t h1, uint16_t h2);
	void decode_fp(dec &d, uint16_t h1, uint16_t h2);
	bool fetch_region(uint32_t pc);
	void exec_dsp(uint32_t raw);
	void exec_fp(uint32_t raw);
	void exec_coproc(uint32_t raw);
	void undefined(uint32_t raw);

	bool cond(int c) const;
	uint32_t xpsr() const;
	void set_apsr(uint32_t v);
	uint32_t mrs(int sysm);
	void msr(int sysm, int mask, uint32_t v);

	bool use_psp() const { return !m_ipsr && BIT(m_control, 1); }
	int exec_priority() const;
	int exc_priority(int n) const;
	int pending_exception(int &prio) const;
	bool attention();                           // false = nothing to run in this slice
	void take_exception(int n);
	void exception_return(uint32_t ret);
	void branch_exchange(uint32_t addr);
	void idle_loop(uint32_t target);
	bool loop_counts(uint32_t target, int r);
	bool wait_loop(uint32_t target);
	bool find_wait(uint32_t pc, uint32_t target, uint32_t written, uint32_t early, int depth);
	void update_systick();

	uint32_t add_flags(uint32_t a, uint32_t b, uint32_t c);
	uint32_t shift(uint32_t v, int type, int n, uint32_t &carry) const;

	cm33_host &m_host;
	cm33_jit *m_jit;
	uint8_t *m_sram;
	uint8_t *m_psram;
	const int m_id;

	uint32_t m_r[16];
	uint32_t m_fn, m_fz, m_fc, m_fv;           // N = bit 31 of fn, Z = !fz, C = fc, V = bit 31 of fv
	uint32_t m_q, m_ge;
	uint32_t m_it;
	uint32_t m_pc, m_npc;
	int m_icount;
	bool m_attn, m_running, m_sleeping, m_wfe, m_event;
	union { float f; uint32_t u; int32_t i; } m_s[32];
	uint32_t m_fpscr;

	const uint8_t *m_fptr;
	uint32_t m_fbase, m_fsize;
	std::unique_ptr<dec []> m_cache;

	uint32_t m_ipsr, m_primask, m_faultmask, m_basepri, m_control, m_other_sp, m_msplim, m_psplim;
	uint32_t m_vtor, m_scr, m_ccr, m_shcsr, m_cpacr, m_fpccr;
	uint8_t m_shpr[16];
	uint8_t m_ipr[64];
	uint64_t m_irq_enable, m_irq_pend, m_irq_active, m_irq_level;
	uint32_t m_sys_pend, m_sys_active;          // exceptions 0-15
	uint32_t m_syst_csr, m_syst_rvr, m_syst_cvr;
	uint64_t m_syst_last;
	uint32_t m_dwt_ctrl, m_dwt_base, m_demcr;

	uint32_t m_ex_addr, m_ex_val;               // exclusive monitor: compare-and-swap on the value read
	bool m_ex_valid;

	uint64_t m_total;
	uint64_t m_ninstr;

	// polling and idle loops end the slice early
	uint32_t m_poll_addr, m_poll_pc, m_poll_val;
	int m_poll_count, m_poll_icount;
	uint32_t m_loop_pc, m_loop_r[15], m_loop_flags[4], m_stores, m_loop_stores;
	uint32_t m_loop_valid, m_loop_whole;
	bool m_lc_ok;
	int m_loop_icount, m_loop_len, m_loop_cost, m_lc_reg, m_lc_step;
	uint32_t m_lc_pc, m_lc_target;

	// a loop found to do nothing but load, compare and count
	struct wait_info
	{
		uint32_t pc = 0, target = 0;            // the branch that closes it, and where it goes
		bool ok = false, flags = false;         // flags: the round ends with those of the counter
		int len = 0, cost = 0, loads = 0;
		int counter = -1, step = 0;
		uint8_t base[4]; uint32_t offs[4];      // the loads (base 15: an absolute address)
	};
	wait_info m_waits[16], m_w;
	uint32_t m_wait_pc, m_wait_stores;
	uint64_t m_wait_val[4], m_wait_cycles, m_wait_instr;
	bool m_wait_known;
};

#endif // MAME_BUS_VECTREX_CM33_H
