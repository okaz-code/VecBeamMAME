// license:BSD-3-Clause
// copyright-holders:okaz
/***************************************************************************

    ARM Cortex-M33 dynamic recompiler - see cm33drc.cpp

***************************************************************************/
#ifndef MAME_BUS_VECTREX_CM33DRC_H
#define MAME_BUS_VECTREX_CM33DRC_H

#pragma once

#include "cm33.h"

#include "cpu/drccache.h"
#include "cpu/drcuml.h"

#include <deque>
#include <memory>
#include <vector>

class cm33_drc : public cm33_jit
{
public:
	cm33_drc(device_t &device);
	virtual ~cm33_drc();

	// the cores live next to the generated code, which addresses their registers directly
	cm33_core &create_core(cm33_host &host);

	virtual result execute(cm33_core &core) override;

	uint32_t blocks() const { return m_nblocks; }
	uint32_t flushes() const { return m_nflush; }

private:
	using dec = cm33_core::dec;

	static constexpr uint32_t CACHE_BYTES = 32 * 1024 * 1024;
	static constexpr uint32_t COUNTERS = 1 << 16;
	static constexpr int HOT = 32;              // translate what has been reached this often
	static constexpr int MAX_INSNS = 32;
	static constexpr int CHUNK = 1;             // instructions between two looks at the time left

	enum { EXIT_LEFT = 0, EXIT_TAIL, EXIT_NONE, EXIT_STALE };
	enum { FL_NZ = 1, FL_C = 2, FL_V = 4, FL_ALL = 7 };

	// what an instruction does, as far as the translator cares
	struct insn
	{
		dec d;
		uint32_t it;                            // state of the IT block before it (0: not in one)
		int cost;                               // cycles; if it is not that, the interpreter's word counts
		uint8_t use, set, live;                 // flags; live: those set here that are looked at later
		bool native, ends, sf;
	};

	// one instruction handed to the interpreter from inside a block
	struct step
	{
		cm33_core *core;
		uint32_t pc, npc, it;
		int spent, done, stores, cost;          // before it: cycles, instructions and stores not yet accounted for
		bool counted;                           // the block counts the stores of this one
		uint32_t *exit;
	};
	struct jump { cm33_core *core; uint32_t pc, target; };

	struct slow { uml::code_label from, to; step *s; };

	static void run_step(void *param);
	static void run_idle(void *param);

	void flush();
	void compile(cm33_core &core, uint32_t pc);
	void generate(drcuml_block &block, cm33_core &core, uint32_t pc);
	bool analyse(cm33_core &core, insn &i);

	void emit(insn const &i);
	void emit_step(insn const &i);
	void emit_exit(uint32_t pc, int code);
	void emit_commit(int extra);
	void emit_goto(uint32_t target, int extra);
	void emit_goto_dynamic(int extra);
	void emit_backward(uint32_t pc, uint32_t target);
	void emit_skip_unless(int c, uml::code_label label);
	void emit_add(insn const &i, uml::parameter dst, uml::parameter a, uml::parameter b, int kind);
	void emit_logic_flags(insn const &i, uml::parameter r);
	void emit_shift(dec const &d, bool carry);
	void emit_range(insn const &i, int bytes);
	void emit_slow(insn const &i, uml::condition_t cond);
	void emit_stores(insn const &i, int n);
	void emit_fpu();
	step *new_step(insn const &i, bool slow);

	uml::parameter r(int n) const;
	uml::parameter s(int n) const;
	uml::code_label label() { return m_label++; }

	drc_cache m_cache;
	std::unique_ptr<drcuml_state> m_uml;
	cm33_core *m_core[2];
	int m_cores;
	uml::code_handle *m_init, *m_entry[2], *m_none[2];
	bool m_ready;
	uint32_t *m_exit;                           // near: the step ended the block
	std::vector<uint8_t> m_count[2];
	std::deque<step> m_steps;
	std::deque<jump> m_jumps;

	// while generating
	drcuml_block *m_b;
	cm33_core *m_c;
	uint32_t m_pc;
	int m_spent, m_done, m_stores, m_label;
	int m_fused;                                // what I3 and I4 say about the flags
	bool m_fpu;
	std::vector<slow> m_slow;
	uint32_t m_nblocks, m_nflush;
};

#endif // MAME_BUS_VECTREX_CM33DRC_H
