// license:BSD-3-Clause
// copyright-holders:okaz
/***************************************************************************

    Ultimate Vectrex Multicart 2 (UVMC2): an RP2350 in the cartridge slot

    The cartridge holds the 6809 in /HALT and drives the bus itself, one
    access per E period. See uvmc2.cpp.

***************************************************************************/
#ifndef MAME_BUS_VECTREX_UVMC2_H
#define MAME_BUS_VECTREX_UVMC2_H

#pragma once

#include "slot.h"
#include "cm33.h"
#include "cm33drc.h"

#include "imagedev/harddriv.h"
#include "sound/dac.h"

#include <unordered_map>

class vectrex_uvmc2_device;

// ======================> uvmc2_rp2350_device

class uvmc2_rp2350_device : public device_t, public device_execute_interface, public cm33_host
{
public:
	uvmc2_rp2350_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock);

	void set_cart(vectrex_uvmc2_device &cart) { m_cart = &cart; }
	void pb6_w(int state) { m_pb6 = state ? 1 : 0; }
	void irq_n_w(int state) { m_irq_n = state ? 1 : 0; }

protected:
	virtual void device_start() override ATTR_COLD;
	virtual void device_reset() override ATTR_COLD;
	virtual void device_stop() override ATTR_COLD;
	virtual void device_post_load() override ATTR_COLD;

	virtual void execute_run() override;

	// cm33_host
	virtual uint32_t cm33_io_read(cm33_core &core, uint32_t addr, int size) override;
	virtual void cm33_io_write(cm33_core &core, uint32_t addr, uint32_t data, int size) override;
	virtual void cm33_rom_call(cm33_core &core, uint32_t addr) override;
	virtual void cm33_coproc_w(cm33_core &core, int cp, int op, int crn, int crm, uint32_t lo, uint32_t hi, bool dual) override;
	virtual uint64_t cm33_coproc_r(cm33_core &core, int cp, int op, int crn, int crm, bool dual) override;
	virtual void cm33_sev() override;
	virtual void cm33_fault(cm33_core &core, const std::string &msg) override;

private:
	struct pio_sm
	{
		uint32_t clkdiv, execctrl, shiftctrl, pinctrl;
		uint32_t x, y, isr, osr;
		int isr_count, osr_count;
		uint8_t pc, delay;
		uint32_t clk;                   // system clocks not used yet, 24.8
		uint32_t tx[8], rx[8];
		int txn, txr, rxn, rxr;
		bool exec_pending;
		bool irq_wait;
		uint16_t exec_instr;
	};
	struct pio_block
	{
		pio_sm sm[4];
		uint16_t mem[32];
		uint32_t enabled, irq, fdebug, base, pins, dirs, inte[2], intf[2], bypass;
	};
	struct dma_channel
	{
		uint32_t read, write, count, reload, ctrl;
		bool busy;
	};

	void chip_reset();
	void boot_image(uint32_t base);
	void reboot();

	// registers
	uint32_t &reg(uint32_t addr) { return m_regs[addr]; }
	uint32_t peek(uint32_t addr) const { auto const f = m_regs.find(addr); return (f != m_regs.end()) ? f->second : 0; }
	uint32_t periph_read(cm33_core &core, uint32_t addr);
	void periph_write(cm33_core &core, uint32_t addr, uint32_t data, int alias);
	uint32_t sio_read(cm33_core &core, uint32_t offs);
	void sio_write(cm33_core &core, uint32_t offs, uint32_t data);
	void fifo_push(int to, uint32_t data);
	void core1_boot(uint32_t data);
	uint32_t rom_read(uint32_t addr);

	// pins
	void update_funcsel(int pin);
	uint64_t pins_out() const;
	uint64_t pins_oe() const;
	uint64_t pins_in() const;

	// PIO, DMA, timers, SPI
	uint32_t pio_read(int n, uint32_t offs);
	void pio_write(int n, uint32_t offs, uint32_t data);
	void pio_reset(int n);
	void pio_run(int n, int cycles);
	bool pio_exec(int n, pio_sm &sm, uint16_t instr);       // false = stalled
	void pio_irq(int n);
	void pio_setpins(int n, bool dirs, int base, int count, uint32_t v);
	bool pio_pull(pio_sm &sm);
	static int tx_depth(const pio_sm &sm) { return BIT(sm.shiftctrl, 30) ? 8 : BIT(sm.shiftctrl, 31) ? 0 : 4; }
	static int rx_depth(const pio_sm &sm) { return BIT(sm.shiftctrl, 31) ? 8 : BIT(sm.shiftctrl, 30) ? 0 : 4; }
	void audio_pins();

	void dma_start(int ch);
	void dma_run();
	void dma_irq();
	bool dma_ready(int treq) const;
	uint32_t mem_read(uint32_t addr, int size);
	void mem_write(uint32_t addr, uint32_t data, int size);

	void timer_tick();
	void timer_irq();
	void update_clock();

	uint8_t sd_transfer(uint8_t data);
	void sd_command();

	vectrex_uvmc2_device *m_cart;
	std::unique_ptr<cm33_drc> m_drc;            // (owns the cores if it is in use)
	std::unique_ptr<cm33_core> m_own_core[2];
	cm33_core *m_core[2];
	cm33_core *m_active;
	int m_icount;

	bool m_reboot_pending;
	uint32_t m_reboot_type, m_reboot_base;

	uint64_t m_half;                    // half E periods since reset
	uint32_t m_sys_hz, m_clk_frac;

	std::unordered_map<uint32_t, uint32_t> m_regs;

	// SIO
	uint64_t m_gpio_out, m_gpio_oe;
	uint32_t m_fifo[2][8];
	int m_fifo_n[2], m_fifo_r[2];
	uint32_t m_spinlock, m_bootlock, m_doorbell[2];
	int m_boot_step;
	bool m_core1_parked;
	uint32_t m_boot_vec[3];

	// pins
	uint8_t m_funcsel[48];
	uint64_t m_mask_sio, m_mask_pio[3];
	uint8_t m_bus_data, m_pb6, m_irq_n, m_halt;

	pio_block m_pio[3];
	dma_channel m_dma[16];
	uint32_t m_dma_intr, m_dma_inte[4], m_dma_intf[4], m_dma_busy;
	uint32_t m_dma_timer_acc[4];

	uint64_t m_us[2];                   // timer offsets
	uint32_t m_alarm[2][4], m_armed[2], m_tintr[2], m_tinte[2], m_tintf[2];

	uint32_t m_qmi_csr;
	uint8_t m_qmi_rx[16];
	int m_qmi_rxn, m_qmi_count;
	uint8_t m_qmi_cmd;

	uint8_t m_spi_rx[8];
	int m_spi_rxn, m_spi_rxr;

	// SD card
	uint8_t m_sd_cmd[6];
	int m_sd_cmdn;
	uint8_t m_sd_out[1100];
	int m_sd_outn, m_sd_outr;
	bool m_sd_app, m_sd_idle, m_sd_multi_r, m_sd_multi_w;
	uint32_t m_sd_lba;
	int m_sd_write;                     // 0 no, 1 waiting for the token, 2 data
	uint8_t m_sd_buf[514];
	int m_sd_bufn;

	// headphone DAC
	uint32_t m_dac_shift;
	uint8_t m_dac_pins;

	std::vector<uint32_t> m_rom_funcs;

	// statistics
	uint64_t m_nwrites, m_nreads;
};

// ======================> vectrex_uvmc2_device

class vectrex_uvmc2_device : public device_t, public device_vectrex_cart_interface
{
public:
	vectrex_uvmc2_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock);

	virtual void write_bank(uint8_t data) override { m_chip->pb6_w(BIT(data, 6)); }
	virtual void write_irq(int state) override { m_chip->irq_n_w(!state); }

	harddisk_image_device &sd() { return *m_sd; }
	void dac_w(int channel, uint16_t data) { if (channel) m_rdac->write(data); else m_ldac->write(data); }

	static constexpr uint32_t HEADER_SIZE = 20;
	static constexpr uint32_t MAX_SIZE = HEADER_SIZE + cm33_host::SRAM_SIZE;
	static bool is_um2(const uint8_t *data, uint64_t size);

protected:
	virtual void device_start() override ATTR_COLD { }
	virtual void device_add_mconfig(machine_config &config) override ATTR_COLD;

private:
	required_device<uvmc2_rp2350_device> m_chip;
	required_device<harddisk_image_device> m_sd;
	required_device<dac_word_interface> m_ldac, m_rdac;
};

DECLARE_DEVICE_TYPE(UVMC2_RP2350, uvmc2_rp2350_device)
DECLARE_DEVICE_TYPE(VECTREX_UVMC2_CART, vectrex_uvmc2_device)

#endif // MAME_BUS_VECTREX_UVMC2_H
