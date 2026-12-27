// license:BSD-3-Clause
// copyright-holders:okaz
/***************************************************************************

    Ultimate Vectrex Multicart 2 (UVMC2)

    An RP2350 (two Cortex-M33 at 150 MHz) wired to the cartridge port. The
    cartridge's own firmware loads a .um2 image from the SD card into the
    internal SRAM and jumps to it; from there the image owns the chip. Here
    the image is loaded directly, so the firmware is neither needed nor
    emulated.

    .um2: "2CMU", version, block count, load address, length in 32-bit
    words (all little-endian), then the image, a Cortex-M vector table first.

    GPIO:   0-7  D0-D7      8-21 A0-A13     22 PB6      23 /IRQ
            24   A14        25   A15        26 R/W      27 /HALT
            29   /NMI       31   ~E
            34/35/36/39     SD card SCK / MOSI / MISO / CS
            43/44/45        PT8211 DAC DIN / WS / BCK (headphone jack)
            47              PSRAM chip select

    The bus. ~E is the only clock: its rising edge is the falling edge of E,
    where a write is latched; a read answers while E is high. Everything runs
    in lockstep in slices of half an E period (50 cycles at 150 MHz): both
    cores, then the PIO blocks and the DMA, then the bus event that ends the
    half. This device's clock is therefore a nominal 100 cycles per E period
    whatever the image sets its PLL to; the cores get their share per slice.

    Peripherals: SIO, PIO (3), DMA, TIMER0/1, SPI0 with an SD card, the QMI's
    direct mode as far as the PSRAM detection needs it, and plausible status
    bits for clocks, resets and the rest. The register layouts are those of
    the RP2350 datasheet. Boot ROM services are answered without a ROM.

    TODO:
    - save states
    - USB, PWM, the interpolators, the double coprocessor
    - images that run the 6809 (the pins only ever drive /HALT and the bus)
    - SPI transfers take no time

***************************************************************************/

#include "emu.h"
#include "uvmc2.h"

#include <bit>

#include "emuopts.h"
#include "multibyte.h"
#include "speaker.h"

#define LOG_UNKNOWN (1U << 1)
#define LOG_ROM     (1U << 2)
#define LOG_SD      (1U << 3)

#define VERBOSE (LOG_ROM)
#include "logmacro.h"

DEFINE_DEVICE_TYPE(UVMC2_RP2350, uvmc2_rp2350_device, "uvmc2_rp2350", "Raspberry Pi RP2350 (UVMC2)")
DEFINE_DEVICE_TYPE(VECTREX_UVMC2_CART, vectrex_uvmc2_device, "vectrex_uvmc2", "Ultimate Vectrex Multicart 2")

namespace {

constexpr int SLICE = 50;               // device clocks in half an E period
constexpr uint32_t HALVES_PER_SEC = 3'000'000;

constexpr int IRQ_TIMER0 = 0, IRQ_TIMER1 = 4, IRQ_DMA = 10, IRQ_PIO0 = 15, IRQ_SIO_FIFO = 25, IRQ_SIO_BELL = 26;

constexpr uint32_t PIN_RW = 1 << 26, PIN_HALT = 1 << 27, PIN_E_N = 1U << 31;

constexpr uint32_t ROM_LOOKUP = 0x100, ROM_FUNC = 0x200;

} // anonymous namespace


/***************************************************************************
    the cartridge
***************************************************************************/

vectrex_uvmc2_device::vectrex_uvmc2_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock) :
	device_t(mconfig, VECTREX_UVMC2_CART, tag, owner, clock),
	device_vectrex_cart_interface(mconfig, *this),
	m_chip(*this, "rp2350"),
	m_sd(*this, "sdcard"),
	m_ldac(*this, "ldac"),
	m_rdac(*this, "rdac")
{
}

void vectrex_uvmc2_device::device_add_mconfig(machine_config &config)
{
	UVMC2_RP2350(config, m_chip, 150'000'000).set_cart(*this);
	HARDDISK(config, m_sd).set_interface("sdcard");

	SPEAKER(config, "jack", 2).front();
	DAC_16BIT_R2R_TWOS_COMPLEMENT(config, m_ldac, 0).add_route(ALL_OUTPUTS, "jack", 0.5, 0);
	DAC_16BIT_R2R_TWOS_COMPLEMENT(config, m_rdac, 0).add_route(ALL_OUTPUTS, "jack", 0.5, 1);
}

bool vectrex_uvmc2_device::is_um2(const uint8_t *data, uint64_t size)
{
	return size > HEADER_SIZE + 8 && !memcmp(data, "2CMU", 4);
}


/***************************************************************************
    the chip: start, reset, the main loop
***************************************************************************/

uvmc2_rp2350_device::uvmc2_rp2350_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock) :
	device_t(mconfig, UVMC2_RP2350, tag, owner, clock),
	device_execute_interface(mconfig, *this),
	m_cart(nullptr), m_core{ nullptr, nullptr }, m_active(nullptr), m_icount(0),
	m_reboot_pending(false), m_pb6(1), m_irq_n(1)
{
}

void uvmc2_rp2350_device::device_start()
{
	m_sram = make_unique_clear<uint8_t []>(SRAM_SIZE + 8);
	m_psram = make_unique_clear<uint8_t []>(PSRAM_SIZE + 8);
	for (int i = 0; i < 2; i++)
	{
		if (machine().options().drc())
		{
			if (!m_drc)
				m_drc = std::make_unique<cm33_drc>(*this);
			m_core[i] = &m_drc->create_core(*this);
		}
		else
		{
			m_own_core[i] = std::make_unique<cm33_core>(*this, i);
			m_core[i] = m_own_core[i].get();
		}
	}
	m_nwrites = m_nreads = 0;
	set_icountptr(m_icount);

	// Only the memory for now: the cores and the peripherals are not saved, so a state cannot be resumed
	save_pointer(NAME(m_sram), SRAM_SIZE);
	save_pointer(NAME(m_psram), PSRAM_SIZE);
}

void uvmc2_rp2350_device::device_post_load()
{
	osd_printf_error("UVMC2: save states are not supported, the cartridge will not resume correctly\n");
}

void uvmc2_rp2350_device::device_stop()
{
	if (m_drc)
		logerror("%u blocks translated, code cache started %u times\n", m_drc->blocks(), m_drc->flushes());
	if (m_core[0])
		logerror("%u + %u instructions, %u bus writes, %u bus reads\n", m_core[0]->instructions(), m_core[1]->instructions(), m_nwrites, m_nreads);
}

void uvmc2_rp2350_device::device_reset()
{
	chip_reset();

	const uint8_t *const rom = m_cart->get_rom_base();
	uint32_t const size = m_cart->get_rom_size();
	memset(m_sram.get(), 0, SRAM_SIZE);
	if (rom && vectrex_uvmc2_device::is_um2(rom, size))
	{
		uint32_t const load = get_u32le(rom + 12);
		uint32_t const len = std::min<uint64_t>(uint64_t(get_u32le(rom + 16)) * 4, size - vectrex_uvmc2_device::HEADER_SIZE);
		if (load - SRAM_BASE < SRAM_SIZE && len <= SRAM_SIZE - (load - SRAM_BASE))
		{
			memcpy(&m_sram[load - SRAM_BASE], rom + vectrex_uvmc2_device::HEADER_SIZE, len);
			boot_image(load);
		}
		else
			osd_printf_error("UVMC2: cannot load %u bytes at %08x\n", len, load);
	}
}

void uvmc2_rp2350_device::boot_image(uint32_t base)
{
	m_core[0]->start(base, m_core[0]->read(base, 4), m_core[0]->read(base + 4, 4));
}

// what the boot ROM's reboot service asked for: the image in SRAM once more, or (type 0) the firmware
void uvmc2_rp2350_device::reboot()
{
	uint32_t const type = m_reboot_type & 0xf, base = m_reboot_base;
	m_reboot_pending = false;
	logerror("reboot, type %u, image at %08x\n", type, base);
	if (type == 3 && base - SRAM_BASE < SRAM_SIZE - 8)
	{
		chip_reset();
		boot_image(base);
	}
	else
		device_reset();                     // there is no menu to go back to: load the image again
}

void uvmc2_rp2350_device::chip_reset()
{
	m_reboot_pending = false;
	m_half = 0;
	m_sys_hz = 150'000'000;
	m_clk_frac = 0;
	m_regs.clear();

	m_gpio_out = PIN_RW | (3 << 24);        // parked: read, $C000, /HALT low
	m_gpio_oe = 0x07ffff00 & ~(3 << 22);
	m_gpio_oe |= PIN_HALT;
	m_spinlock = 0;
	m_bootlock = 0xff;
	for (int i = 0; i < 2; i++)
	{
		m_fifo_n[i] = m_fifo_r[i] = 0;
		m_doorbell[i] = 0;
		m_us[i] = 0;
		m_armed[i] = m_tintr[i] = m_tinte[i] = m_tintf[i] = 0;
		std::fill(std::begin(m_alarm[i]), std::end(m_alarm[i]), 0);
	}
	m_boot_step = 0;
	m_core1_parked = true;

	for (int i = 0; i < 48; i++)
	{
		m_funcsel[i] = (i < 32) ? 5 : 0x1f;
		reg(0x40028004 + 8 * i) = m_funcsel[i];
		reg(0x40038004 + 4 * i) = 0x56;
	}
	update_funcsel(-1);
	m_bus_data = 0xff;
	m_halt = 2;

	for (int i = 0; i < 3; i++)
		pio_reset(i);
	for (auto &ch : m_dma)
		ch = dma_channel();
	m_dma_intr = m_dma_busy = 0;
	std::fill(std::begin(m_dma_inte), std::end(m_dma_inte), 0);
	std::fill(std::begin(m_dma_intf), std::end(m_dma_intf), 0);
	std::fill(std::begin(m_dma_timer_acc), std::end(m_dma_timer_acc), 0);

	m_qmi_csr = 0;
	m_qmi_rxn = m_qmi_count = 0;
	m_qmi_cmd = 0;
	m_spi_rxn = m_spi_rxr = 0;

	m_sd_cmdn = m_sd_outn = m_sd_outr = m_sd_write = m_sd_bufn = 0;
	m_sd_app = m_sd_multi_r = m_sd_multi_w = false;
	m_sd_idle = true;

	m_dac_shift = 0;
	m_dac_pins = 0;
	m_cart->dac_w(0, 0);                    // the jack is silent until the image sends samples
	m_cart->dac_w(1, 0);
	m_rom_funcs.clear();

	// what the firmware left running: the clocks on the PLL, everything out of reset
	reg(0x40010030) = 2;                    // CLK_REF from the crystal
	reg(0x4001003c) = 1;                    // CLK_SYS from its auxiliary source, PLL_SYS
	reg(0x40010048) = 1 << 11;
	reg(0x40010060) = 1 << 11;
	reg(0x40050000) = 1;                    // PLL_SYS: 12 MHz * 125 / 5 / 2
	reg(0x40050008) = 125;
	reg(0x4005000c) = (5 << 16) | (2 << 12);
	reg(0x40058000) = 1;                    // PLL_USB: 12 MHz * 100 / 5 / 5
	reg(0x40058008) = 100;
	reg(0x4005800c) = (5 << 16) | (5 << 12);

	for (auto &core : m_core)
	{
		core->reset(SRAM_BASE);
		core->stop();
	}
}

void uvmc2_rp2350_device::execute_run()
{
	do
	{
		// one half of an E period: the cores first, then what they started
		uint32_t const c = m_sys_hz + m_clk_frac;
		int const cycles = c / HALVES_PER_SEC;
		m_clk_frac = c % HALVES_PER_SEC;

		m_active = m_core[0];
		m_core[0]->run(cycles);
		m_active = m_core[1];
		m_core[1]->run(cycles);

		if (m_dma_busy)
			dma_run();
		for (int i = 0; i < 3; i++)
			if (m_pio[i].enabled)
				pio_run(i, cycles);

		if (m_reboot_pending)
			reboot();

		m_half++;
		if (!(m_half % 3))
			timer_tick();

		m_icount -= SLICE;

		// The bus event at the end of the half. Even halves: E low, ~E high; the address changes here.
		uint64_t const oe = pins_oe(), out = pins_out();
		uint8_t const halt = BIT(oe, 27) ? BIT(out, 27) : 1;
		if (halt != m_halt)
		{
			m_halt = halt;
			m_cart->slot().halt_w(halt ? 0 : 1);
		}
		if (!halt && BIT(oe, 26))
		{
			offs_t const addr = ((out >> 8) & 0x3fff) | ((out >> 10) & 0xc000);
			if (addr >= 0xc800)
			{
				if (BIT(m_half, 0))
				{
					if (BIT(out, 26) && (oe & 0xff) != 0xff)
					{
						m_nreads++;
						m_bus_data = m_cart->slot().bus_r(addr);
					}
				}
				else if (!BIT(out, 26))
				{
					m_nwrites++;
					m_bus_data = out;
					m_cart->slot().bus_w(addr, uint8_t(out));
				}
			}
		}
	} while (m_icount > 0);
}

void uvmc2_rp2350_device::cm33_fault(cm33_core &core, const std::string &msg)
{
	osd_printf_error("UVMC2: core %d: %s\n", core.id(), msg);
	logerror("core %d: %s\n", core.id(), msg);
}

void uvmc2_rp2350_device::cm33_sev()
{
	m_core[0]->event();
	m_core[1]->event();
}


/***************************************************************************
    pins
***************************************************************************/

void uvmc2_rp2350_device::update_funcsel(int pin)
{
	if (pin >= 0)
		m_funcsel[pin] = peek(0x40028004 + 8 * pin) & 0x1f;
	m_mask_sio = 0;
	std::fill(std::begin(m_mask_pio), std::end(m_mask_pio), 0);
	for (int i = 0; i < 48; i++)
	{
		uint64_t const b = uint64_t(1) << i;
		if (m_funcsel[i] == 5) m_mask_sio |= b;
		else if (m_funcsel[i] >= 6 && m_funcsel[i] <= 8) m_mask_pio[m_funcsel[i] - 6] |= b;
	}
}

inline uint64_t uvmc2_rp2350_device::pins_out() const
{
	uint64_t v = m_gpio_out & m_mask_sio;
	for (int i = 0; i < 3; i++)
		if (m_mask_pio[i])
			v |= (uint64_t(m_pio[i].pins) << m_pio[i].base) & m_mask_pio[i];
	return v;
}

inline uint64_t uvmc2_rp2350_device::pins_oe() const
{
	uint64_t v = m_gpio_oe & m_mask_sio;
	for (int i = 0; i < 3; i++)
		if (m_mask_pio[i])
			v |= (uint64_t(m_pio[i].dirs) << m_pio[i].base) & m_mask_pio[i];
	return v;
}

inline uint64_t uvmc2_rp2350_device::pins_in() const
{
	// undriven: the data bus, PB6, /IRQ, ~E, everything else pulled up
	uint64_t const ext = 0xffff7fffff00 & ~((uint64_t(1) << 22) | (uint64_t(1) << 23));
	uint64_t const in = ext | m_bus_data | (uint64_t(m_pb6) << 22) | (uint64_t(m_irq_n) << 23) | (BIT(m_half, 0) ? 0 : PIN_E_N);
	uint64_t const oe = pins_oe();
	return (in & ~oe) | (pins_out() & oe);
}


/***************************************************************************
    address decoding
***************************************************************************/

uint32_t uvmc2_rp2350_device::rom_read(uint32_t addr)
{
	switch (addr)
	{
	case 0x10: return 'M' | ('u' << 8) | (2 << 16);
	case 0x14: return (ROM_LOOKUP | 1) | ((ROM_LOOKUP | 1) << 16);
	case 0x18: return ROM_LOOKUP | 1;
	}
	return 0;
}

uint32_t uvmc2_rp2350_device::cm33_io_read(cm33_core &core, uint32_t addr, int size)
{
	uint32_t const a = addr & ~3;
	uint32_t v = 0;
	if (addr >= 0xd0000000 && addr < 0xd0040000)
		v = sio_read(core, a & 0x3ffff);
	else if (addr >= 0x40000000 && addr < 0x60000000)
		v = periph_read(core, a & ~0x3000);
	else if (addr < 0x8000)
		v = rom_read(a);
	else if (addr >= 0x10000000 && addr < 0x20000000)
		v = 0xffffffff;                         // the flash: the firmware is not here
	else
		cm33_fault(core, util::string_format("read from %08x at %08x", addr, core.pc()));
	v >>= 8 * (addr & 3);
	return (size == 4) ? v : (size == 2) ? (v & 0xffff) : (v & 0xff);
}

void uvmc2_rp2350_device::cm33_io_write(cm33_core &core, uint32_t addr, uint32_t data, int size)
{
	// narrow writes to the peripherals are replicated over the bus
	if (size == 2) data = (data & 0xffff) * 0x00010001;
	else if (size == 1) data = (data & 0xff) * 0x01010101;

	if (addr >= 0xd0000000 && addr < 0xd0040000)
		sio_write(core, addr & 0x3fffc, data);
	else if (addr >= 0x50100000 && addr < 0x50101000)
	{
		// USB DPRAM: plain memory
		uint32_t const mask = (size == 4) ? 0xffffffff : ((size == 2) ? 0xffff : 0xff) << (8 * (addr & 3));
		uint32_t &r = reg(addr & ~3);
		r = (r & ~mask) | (data & mask);
	}
	else if (addr >= 0x40000000 && addr < 0x60000000)
		periph_write(core, addr & ~0x3003, data, (addr >> 12) & 3);
	else if (addr >= 0x10000000 && addr < 0x20000000)
		;                                       // XIP: cache maintenance, or the flash
	else
		cm33_fault(core, util::string_format("write %08x to %08x at %08x", data, addr, core.pc()));
}

uint32_t uvmc2_rp2350_device::mem_read(uint32_t addr, int size)
{
	return m_core[0]->read(addr, size);
}

void uvmc2_rp2350_device::mem_write(uint32_t addr, uint32_t data, int size)
{
	m_core[0]->write(addr, data, size);
}


/***************************************************************************
    boot ROM
***************************************************************************/

void uvmc2_rp2350_device::cm33_rom_call(cm33_core &core, uint32_t addr)
{
	if (addr == ROM_LOOKUP)
	{
		// rom_table_lookup(code, mask): a fake address per code, which comes back here when it is called
		uint32_t const code = core.reg(0);
		size_t i = 0;
		while (i < m_rom_funcs.size() && m_rom_funcs[i] != code)
			i++;
		if (i == m_rom_funcs.size())
			m_rom_funcs.push_back(code);
		LOGMASKED(LOG_ROM, "boot ROM lookup '%c%c' mask %x\n", code & 0xff, (code >> 8) & 0xff, core.reg(1));
		core.set_reg(0, BIT(core.reg(1), 6) ? 0x4000 : (ROM_FUNC + 4 * i) | 1);
	}
	else if (addr >= ROM_FUNC && (addr - ROM_FUNC) / 4 < m_rom_funcs.size())
	{
		uint32_t const code = m_rom_funcs[(addr - ROM_FUNC) / 4];
		LOGMASKED(LOG_ROM, "boot ROM call '%c%c' (%x, %x, %x, %x)\n", code & 0xff, (code >> 8) & 0xff, core.reg(0), core.reg(1), core.reg(2), core.reg(3));
		if (code == ('R' | ('B' << 8)))
		{
			// reboot(flags, delay, p0, p1); it does not come back
			m_reboot_type = core.reg(0);
			m_reboot_base = core.reg(2);
			m_reboot_pending = true;
			core.stop();
			return;
		}
		core.set_reg(0, 0);
	}
	else
	{
		cm33_fault(core, util::string_format("call to the boot ROM at %04x (lr %08x)", addr, core.reg(14)));
		core.stop();
		return;
	}
	core.rom_return();
}


/***************************************************************************
    coprocessors: 0 = GPIO, 4 = doubles, 7 = redundancy
***************************************************************************/

void uvmc2_rp2350_device::cm33_coproc_w(cm33_core &core, int cp, int op, int crn, int crm, uint32_t lo, uint32_t hi, bool dual)
{
	if (cp == 7)
		return;
	if (cp == 0 && !(op & 0x1f0))
	{
		uint64_t &r = (crm & 4) ? m_gpio_oe : m_gpio_out;
		if (op < 4)
		{
			uint64_t const v = dual ? (uint64_t(hi) << 32) | lo : BIT(crm, 0) ? uint64_t(lo) << 32 : lo;
			switch (op)
			{
			case 0: r = dual ? v : BIT(crm, 0) ? (r & 0xffffffff) | v : (r & ~uint64_t(0xffffffff)) | v; break;
			case 1: r ^= v; break;
			case 2: r |= v; break;
			case 3: r &= ~v; break;
			}
			return;
		}
		if (dual && op >= 8)
		{
			// a register by index
			uint64_t const v = BIT(lo, 0) ? uint64_t(hi) << 32 : hi;
			switch (op)
			{
			case 8: r = BIT(lo, 0) ? (r & 0xffffffff) | v : (r & ~uint64_t(0xffffffff)) | v; return;
			case 9: r ^= v; return;
			case 10: r |= v; return;
			case 11: r &= ~v; return;
			}
		}
		else if (op < 8)
		{
			uint64_t const b = uint64_t(1) << (lo & 63);
			if (dual && op != 4 && !BIT(hi, 0))
				return;
			switch (op)
			{
			case 4: r = (dual && BIT(hi, 0)) ? r | b : r & ~b; return;
			case 5: r ^= b; return;
			case 6: r |= b; return;
			case 7: r &= ~b; return;
			}
		}
	}
	cm33_fault(core, util::string_format("coprocessor %d write, op %x crn %d crm %d%s at %08x", cp, op, crn, crm, dual ? " dual" : "", core.pc()));
}

uint64_t uvmc2_rp2350_device::cm33_coproc_r(cm33_core &core, int cp, int op, int crn, int crm, bool dual)
{
	if (cp == 7)
		return 0x80000000;                      // "salted already" for the status, any constant for a canary
	if (cp == 0 && !(op & 0x1ff))
	{
		uint64_t const v = (crm & 8) ? pins_in() : (crm & 4) ? m_gpio_oe : m_gpio_out;
		return dual ? v : BIT(crm, 0) ? v >> 32 : uint32_t(v);
	}
	if (cp == 4 && op == 0x10 && !crn && !crm)
		return 0;                               // the double coprocessor's status: not engaged
	cm33_fault(core, util::string_format("coprocessor %d read, op %x crn %d crm %d%s at %08x", cp, op, crn, crm, dual ? " dual" : "", core.pc()));
	return 0;
}


/***************************************************************************
    SIO
***************************************************************************/

uint32_t uvmc2_rp2350_device::sio_read(cm33_core &core, uint32_t offs)
{
	int const id = core.id();
	switch (offs)
	{
	case 0x000: return id;
	case 0x004: return uint32_t(pins_in());
	case 0x008: return uint32_t(pins_in() >> 32);
	case 0x010: return uint32_t(m_gpio_out);
	case 0x014: return uint32_t(m_gpio_out >> 32);
	case 0x030: return uint32_t(m_gpio_oe);
	case 0x034: return uint32_t(m_gpio_oe >> 32);
	case 0x050: return (m_fifo_n[id] ? 1 : 0) | ((m_fifo_n[id ^ 1] < 4) ? 2 : 0);
	case 0x058:
		{
			core.note_side_effect();
			if (!m_fifo_n[id])
				return 0;
			uint32_t const v = m_fifo[id][m_fifo_r[id]];
			m_fifo_r[id] = (m_fifo_r[id] + 1) & 7;
			if (!--m_fifo_n[id])
				core.set_irq_line(IRQ_SIO_FIFO, false);
			return v;
		}
	case 0x05c: return m_spinlock;
	case 0x180: case 0x184: return m_doorbell[id ^ 1];
	case 0x188: case 0x18c: return m_doorbell[id];
	case 0x1b0: case 0x1b8: return uint32_t(m_half / 3);
	case 0x1b4: case 0x1bc: return uint32_t((m_half / 3) >> 32);
	}
	if (offs >= 0x100 && offs < 0x180)
	{
		uint32_t const b = 1U << ((offs >> 2) & 31);
		if (m_spinlock & b)
			return 0;
		core.note_side_effect();
		m_spinlock |= b;
		return b;
	}
	LOGMASKED(LOG_UNKNOWN, "SIO read %03x at %08x\n", offs, core.pc());
	return peek(0xd0000000 + offs + 0x1000 * id);
}

void uvmc2_rp2350_device::sio_write(cm33_core &core, uint32_t offs, uint32_t data)
{
	int const id = core.id();
	if (offs >= 0x010 && offs < 0x050)
	{
		uint64_t &r = (offs < 0x030) ? m_gpio_out : m_gpio_oe;
		uint64_t const v = BIT(offs, 2) ? uint64_t(data) << 32 : data;
		uint64_t const m = BIT(offs, 2) ? 0xffffffff00000000 : 0xffffffff;
		switch (((offs - 0x10) >> 3) & 3)
		{
		case 0: r = (r & ~m) | v; break;
		case 1: r |= v; break;
		case 2: r &= ~v; break;
		case 3: r ^= v; break;
		}
		return;
	}
	if (offs >= 0x100 && offs < 0x180)
	{
		m_spinlock &= ~(1U << ((offs >> 2) & 31));
		return;
	}
	switch (offs)
	{
	case 0x050: return;
	case 0x054: fifo_push(id ^ 1, data); return;
	case 0x180: m_doorbell[id ^ 1] |= data & 0xff; m_core[id ^ 1]->set_irq_line(IRQ_SIO_BELL, m_doorbell[id ^ 1] != 0); return;
	case 0x184: m_doorbell[id ^ 1] &= ~data; m_core[id ^ 1]->set_irq_line(IRQ_SIO_BELL, m_doorbell[id ^ 1] != 0); return;
	case 0x188: m_doorbell[id] |= data & 0xff; core.set_irq_line(IRQ_SIO_BELL, m_doorbell[id] != 0); return;
	case 0x18c: m_doorbell[id] &= ~data; core.set_irq_line(IRQ_SIO_BELL, m_doorbell[id] != 0); return;
	}
	LOGMASKED(LOG_UNKNOWN, "SIO write %03x = %08x at %08x\n", offs, data, core.pc());
	reg(0xd0000000 + offs + 0x1000 * id) = data;
}

void uvmc2_rp2350_device::fifo_push(int to, uint32_t data)
{
	if (to == 1 && m_core1_parked)
	{
		core1_boot(data);
		return;
	}
	if (m_fifo_n[to] >= 4)
		return;
	m_fifo[to][(m_fifo_r[to] + m_fifo_n[to]++) & 7] = data;
	m_core[to]->set_irq_line(IRQ_SIO_FIFO, true);
}

// core 1 waits in the boot ROM for 0, 0, 1, vector table, stack pointer, entry point, and echoes every word
void uvmc2_rp2350_device::core1_boot(uint32_t data)
{
	if (m_boot_step < 3)
		m_boot_step = (data == uint32_t(m_boot_step == 2)) ? m_boot_step + 1 : (data == 0) ? 1 : 0;
	else
		m_boot_vec[m_boot_step++ - 3] = data;
	fifo_push(0, data);
	m_core[0]->event();
	if (m_boot_step == 6)
	{
		m_boot_step = 0;
		m_core1_parked = false;
		m_core[1]->reset(m_boot_vec[0]);
		m_core[1]->start(m_boot_vec[0], m_boot_vec[1], m_boot_vec[2]);
		logerror("core 1 starts at %08x\n", m_boot_vec[2]);
	}
}


/***************************************************************************
    the other peripherals
***************************************************************************/

void uvmc2_rp2350_device::update_clock()
{
	uint32_t const cs = peek(0x40050000), fb = peek(0x40050008) & 0xfff, prim = peek(0x4005000c);
	uint32_t const refdiv = cs & 0x3f, pd1 = (prim >> 16) & 7, pd2 = (prim >> 12) & 7;
	if (!fb || !pd1 || !pd2)
		return;
	uint32_t const hz = 12'000'000 / (refdiv ? refdiv : 1) * fb / (pd1 * pd2);
	if (hz >= 48'000'000 && hz <= 450'000'000 && hz != m_sys_hz)
	{
		logerror("system clock %u Hz\n", hz);
		m_sys_hz = hz;
	}
}

uint32_t uvmc2_rp2350_device::periph_read(cm33_core &core, uint32_t addr)
{
	uint32_t const block = addr & 0xffff8000, offs = addr & 0x7fff;

	if (addr >= 0x50200000 && addr < 0x50500000)
		return pio_read((addr >> 20) & 7 ? ((addr >> 20) & 7) - 2 : 0, addr & 0xfff);

	switch (block)
	{
	case 0x40000000:
		if (offs == 0) return 0x20004927;       // CHIP_ID
		if (offs == 8) return 2;                // PLATFORM: ASIC
		break;

	case 0x40010000:                            // CLOCKS
		switch (offs)
		{
		case 0x38: return 1 << (peek(0x40010030) & 3);
		case 0x44: return 1 << (peek(0x4001003c) & 1);
		case 0x08: case 0x14: case 0x20: case 0x2c: case 0x50: case 0x5c: case 0x68: case 0x74: return 1;
		case 0xa4: return 0x10;                 // FC0: done
		case 0xa8:
			switch (peek(0x400100a0) & 0xff)
			{
			case 1: case 9: case 10: case 13: return (m_sys_hz / 1000) << 5;
			case 2: case 11: case 12: return 48000 << 5;
			case 5: case 8: return 12000 << 5;
			}
			return 0;
		}
		break;

	case 0x40018000:                            // PSM
		if (offs == 0x0c) return 0x1ffffff & ~peek(0x40018004);
		break;

	case 0x40020000:                            // RESETS
		if (offs == 8) return 0x1fffffff & ~peek(0x40020000);
		break;

	case 0x40028000:                            // IO_BANK0
		if (offs < 0x180 && !BIT(offs, 2))
		{
			int const pin = offs >> 3;
			return (BIT(pins_out(), pin) << 9) | (BIT(pins_oe(), pin) << 13) | (BIT(pins_in(), pin) << 17);
		}
		break;

	case 0x40048000: if (offs == 4) return 0x80001000; break;                   // XOSC: stable
	case 0x40050000: case 0x40058000: if (!offs) return peek(addr) | 0x80000000; break;    // PLL: locked
	case 0x40070000: case 0x40078000: if (offs == 0x18) return 0x90; break;     // UART: empty
	case 0x40108000: if (offs % 12 == 0) return (peek(addr) & 1) * 3; break;    // TICKS: running
	case 0x400a0000: if (!offs) return peek(addr) | 0x100; break;               // ADC: ready

	case 0x40080000:                            // SPI0 (PL022)
		switch (offs)
		{
		case 0x08:
			{
				core.note_side_effect();
				if (!m_spi_rxn)
					return 0;
				uint8_t const v = m_spi_rx[m_spi_rxr];
				m_spi_rxr = (m_spi_rxr + 1) & 7;
				m_spi_rxn--;
				return v;
			}
		case 0x0c: return 3 | (m_spi_rxn ? 4 : 0) | ((m_spi_rxn == 8) ? 8 : 0);
		}
		break;

	case 0x400b0000: case 0x400b8000:           // TIMER0, TIMER1
		{
			int const t = BIT(addr, 15);
			uint64_t const us = m_half / 3 + m_us[t];
			switch (offs)
			{
			case 0x08: return reg(block | 8);
			case 0x0c: reg(block | 8) = uint32_t(us >> 32); return uint32_t(us);
			case 0x10: case 0x14: case 0x18: case 0x1c: return m_alarm[t][(offs >> 2) & 3];
			case 0x20: return m_armed[t];
			case 0x24: return uint32_t(us >> 32);
			case 0x28: return uint32_t(us);
			case 0x3c: return m_tintr[t];
			case 0x40: return m_tinte[t];
			case 0x44: return m_tintf[t];
			case 0x48: return (m_tintr[t] | m_tintf[t]) & m_tinte[t];
			}
		}
		break;

	case 0x400d0000:                            // QMI
		switch (offs)
		{
		case 0: return m_qmi_csr | 0x800 | (m_qmi_rxn ? 0 : 0x10000);
		case 8:
			{
				core.note_side_effect();
				if (!m_qmi_rxn)
					return 0;
				uint8_t const v = m_qmi_rx[0];
				memmove(m_qmi_rx, m_qmi_rx + 1, --m_qmi_rxn);
				return v;
			}
		}
		break;

	case 0x400e0000:                            // BOOTRAM: eight locks, claimed by a read and released by a write
		if (offs == 0x808) return m_bootlock;
		if (offs >= 0x80c && offs < 0x82c)
		{
			uint32_t const b = 1 << ((offs - 0x80c) >> 2);
			if (!(m_bootlock & b))
				return 0;
			core.note_side_effect();
			m_bootlock &= ~b;
			return b;
		}
		break;

	case 0x400f0000:                            // TRNG
		core.note_side_effect();
		if (offs == 0x104 || offs == 0x110) return 1;
		if (offs >= 0x114 && offs <= 0x128) return machine().rand();
		break;

	case 0x50000000:                            // DMA
		if (offs < 0x400)
		{
			static const uint8_t order[4][4] = { { 0, 1, 2, 3 }, { 3, 0, 1, 2 }, { 3, 2, 0, 1 }, { 3, 1, 2, 0 } };
			dma_channel const &ch = m_dma[offs >> 6];
			switch (order[(offs >> 4) & 3][(offs >> 2) & 3])
			{
			case 0: return ch.read;
			case 1: return ch.write;
			case 2: return ch.count;
			case 3: return ch.ctrl | (ch.busy ? 1 << 26 : 0);
			}
		}
		switch (offs)
		{
		case 0x400: case 0x410: case 0x420: case 0x430: return m_dma_intr;
		case 0x404: case 0x414: case 0x424: case 0x434: return m_dma_inte[(offs >> 4) & 3];
		case 0x408: case 0x418: case 0x428: case 0x438: return m_dma_intf[(offs >> 4) & 3];
		case 0x40c: case 0x41c: case 0x42c: case 0x43c: return (m_dma_intr | m_dma_intf[(offs >> 4) & 3]) & m_dma_inte[(offs >> 4) & 3];
		case 0x464: return 0;
		case 0x468: return 16;
		}
		break;
	}

	auto const f = m_regs.find(addr);
	if (f != m_regs.end())
		return f->second;
	LOGMASKED(LOG_UNKNOWN, "read %08x at %08x\n", addr, core.pc());
	return 0;
}

void uvmc2_rp2350_device::periph_write(cm33_core &core, uint32_t addr, uint32_t data, int alias)
{
	uint32_t const raw = data;
	uint32_t const block = addr & 0xffff8000, offs = addr & 0x7fff;

	// the atomic aliases: 1 = XOR, 2 = set, 3 = clear
	if (alias)
	{
		uint32_t old;
		if (addr >= 0x50200000 && addr < 0x50500000 && offs >= 0xc8 && offs < 0x128 && (offs - 0xc8) % 24 != 12 && (offs - 0xc8) % 24 != 16)
		{
			pio_sm const &sm = m_pio[((addr >> 20) & 7) - 2].sm[(offs - 0xc8) / 24];
			uint32_t const r[6] = { sm.clkdiv, sm.execctrl, sm.shiftctrl, 0, 0, sm.pinctrl };
			old = r[((offs - 0xc8) % 24) >> 2];
		}
		else if ((addr >= 0x50200000 && addr < 0x50500000 && offs >= 0x10 && offs < 0x30) || (block == 0x40080000 && offs == 8))
			old = 0;
		else if (addr >= 0x40028000 && addr < 0x40028180)
			old = peek(addr);
		else if ((block == 0x40050000 || block == 0x40058000) && !offs)
			old = peek(addr);
		else
			old = periph_read(core, addr);
		data = (alias == 1) ? old ^ raw : (alias == 2) ? old | raw : old & ~raw;
	}

	if (addr >= 0x50200000 && addr < 0x50500000)
	{
		// (write-one-to-clear registers take the data as it is)
		pio_write(((addr >> 20) & 7) - 2, addr & 0xfff, (offs == 0x08 || offs == 0x30) ? raw : data);
		return;
	}

	switch (block)
	{
	case 0x40018000:
		if (offs == 4)
		{
			// PROC1 forced off and released again: core 1 restarts in the boot ROM and says so with a 0
			uint32_t const old = peek(addr);
			reg(addr) = data;
			if (BIT(data, 24))
			{
				m_core[1]->stop();
				m_core1_parked = true;
				m_boot_step = 0;
				m_fifo_n[0] = m_fifo_n[1] = 0;
			}
			else if (BIT(old, 24))
				fifo_push(0, 0);
			return;
		}
		break;

	case 0x40020000:
		if (!offs)
		{
			uint32_t const on = data & ~peek(addr);
			for (int i = 0; i < 3; i++)
				if (BIT(on, 11 + i))
					pio_reset(i);
			if (BIT(on, 2))
			{
				for (auto &ch : m_dma)
					ch = dma_channel();
				m_dma_busy = m_dma_intr = 0;
				dma_irq();
			}
		}
		break;

	case 0x40028000:
		reg(addr) = data;
		if (offs < 0x180 && BIT(offs, 2))
			update_funcsel(offs >> 3);
		return;

	case 0x40050000:
		reg(addr) = data;
		update_clock();
		return;

	case 0x40080000:
		if (offs == 8)
		{
			if (m_spi_rxn < 8)
				m_spi_rx[(m_spi_rxr + m_spi_rxn++) & 7] = sd_transfer(data);
			return;
		}
		break;

	case 0x400b0000: case 0x400b8000:
		{
			int const t = BIT(addr, 15);
			switch (offs)
			{
			case 0x00: m_us[t] = ((uint64_t(data) << 32) | peek(block | 4)) - m_half / 3; return;
			case 0x10: case 0x14: case 0x18: case 0x1c: m_alarm[t][(offs >> 2) & 3] = data; m_armed[t] |= 1 << ((offs >> 2) & 3); return;
			case 0x20: m_armed[t] &= ~raw; return;
			case 0x3c: m_tintr[t] &= ~raw; timer_irq(); return;
			case 0x40: m_tinte[t] = data & 15; timer_irq(); return;
			case 0x44: m_tintf[t] = data & 15; timer_irq(); return;
			}
		}
		break;

	case 0x400e0000:
		if (offs >= 0x80c && offs < 0x82c)
		{
			m_bootlock |= 1 << ((offs - 0x80c) >> 2);
			return;
		}
		break;

	case 0x400d0000:
		switch (offs)
		{
		case 0:
			if ((data ^ m_qmi_csr) & 0x0c)
				m_qmi_count = 0;                // a chip select moved: a new command
			m_qmi_csr = data & ~0x37c02;
			m_qmi_csr = (m_qmi_csr & 0xffff03ff) | (data & 0x3ff);
			m_qmi_csr &= ~2;
			return;
		case 4:
			{
				// an APS6404 answers READ ID on CS1; nobody else says anything
				static const uint8_t id[8] = { 0x0d, 0x5d, 0x52, 0x00, 0x12, 0x34, 0x56, 0x78 };
				int const n = m_qmi_count++;
				if (!n)
					m_qmi_cmd = data;
				if (!BIT(data, 20) && m_qmi_rxn < 16)
					m_qmi_rx[m_qmi_rxn++] = (BIT(m_qmi_csr, 3) && m_qmi_cmd == 0x9f && n >= 4 && n < 12) ? id[n - 4] : 0xff;
				return;
			}
		}
		break;

	case 0x50000000:
		if (offs < 0x400)
		{
			static const uint8_t order[4][4] = { { 0, 1, 2, 3 }, { 3, 0, 1, 2 }, { 3, 2, 0, 1 }, { 3, 1, 2, 0 } };
			int const n = offs >> 6;
			dma_channel &ch = m_dma[n];
			switch (order[(offs >> 4) & 3][(offs >> 2) & 3])
			{
			case 0: ch.read = data; break;
			case 1: ch.write = data; break;
			case 2: ch.reload = data; if (!ch.busy) ch.count = data; break;
			case 3: ch.ctrl = data & 0x03ffffff; break;
			}
			if (((offs >> 2) & 3) == 3 && data)
				dma_start(n);
			return;
		}
		switch (offs)
		{
		case 0x400: case 0x410: case 0x420: case 0x430:
		case 0x40c: case 0x41c: case 0x42c: case 0x43c: m_dma_intr &= ~raw; dma_irq(); return;
		case 0x404: case 0x414: case 0x424: case 0x434: m_dma_inte[(offs >> 4) & 3] = data & 0xffff; dma_irq(); return;
		case 0x408: case 0x418: case 0x428: case 0x438: m_dma_intf[(offs >> 4) & 3] = data & 0xffff; dma_irq(); return;
		case 0x450:
			for (int i = 0; i < 16; i++)
				if (BIT(raw, i))
					dma_start(i);
			return;
		case 0x464:
			for (int i = 0; i < 16; i++)
				if (BIT(raw, i))
				{
					m_dma[i].busy = false;
					m_dma[i].count = 0;
				}
			m_dma_busy &= ~raw;
			return;
		}
		break;
	}

	if (m_regs.find(addr) == m_regs.end())
		LOGMASKED(LOG_UNKNOWN, "write %08x = %08x at %08x\n", addr, data, core.pc());
	reg(addr) = data;
}

void uvmc2_rp2350_device::timer_tick()
{
	for (int t = 0; t < 2; t++)
	{
		if (!m_armed[t])
			continue;
		uint32_t const us = uint32_t(m_half / 3 + m_us[t]);
		bool hit = false;
		for (int i = 0; i < 4; i++)
			if (BIT(m_armed[t], i) && m_alarm[t][i] == us)
			{
				m_armed[t] &= ~(1 << i);
				m_tintr[t] |= 1 << i;
				hit = true;
			}
		if (hit)
			timer_irq();
	}
}

void uvmc2_rp2350_device::timer_irq()
{
	for (int t = 0; t < 2; t++)
		for (int i = 0; i < 4; i++)
			for (auto &core : m_core)
				core->set_irq_line((t ? IRQ_TIMER1 : IRQ_TIMER0) + i, BIT((m_tintr[t] | m_tintf[t]) & m_tinte[t], i));
}


/***************************************************************************
    DMA
***************************************************************************/

void uvmc2_rp2350_device::dma_start(int n)
{
	dma_channel &ch = m_dma[n];
	if (!BIT(ch.ctrl, 0) || ch.busy)
		return;
	ch.count = ch.reload;
	if (!(ch.count & 0x0fffffff))
		return;
	ch.busy = true;
	m_dma_busy |= 1 << n;
}

bool uvmc2_rp2350_device::dma_ready(int treq) const
{
	if (treq < 24)
	{
		pio_sm const &sm = m_pio[treq >> 3].sm[treq & 3];
		return BIT(treq, 2) ? sm.rxn > 0 : sm.txn < tx_depth(sm);
	}
	switch (treq)
	{
	case 24: return m_spi_rxn < 8;
	case 25: return m_spi_rxn > 0;
	case 0x3f: return true;
	}
	return false;
}

void uvmc2_rp2350_device::dma_run()
{
	for (uint32_t b = m_dma_busy; b; b &= b - 1)
	{
		int const n = std::countr_zero(b);
		dma_channel &ch = m_dma[n];
		int const treq = (ch.ctrl >> 17) & 0x3f;
		int const size = 1 << ((ch.ctrl >> 2) & 3);
		int budget = SLICE;
		if (treq >= 0x3b && treq < 0x3f)
		{
			// paced by a DMA timer: X / Y of the system clock
			uint32_t const t = peek(0x50000440 + 4 * (treq - 0x3b));
			uint32_t const x = t >> 16, y = t & 0xffff;
			uint32_t &acc = m_dma_timer_acc[treq - 0x3b];
			budget = 0;
			if (x && y)
			{
				acc += x * SLICE;
				budget = acc / y;
				acc %= y;
			}
		}
		while (budget-- > 0 && (treq >= 0x3b || dma_ready(treq)))
		{
			uint32_t v = mem_read(ch.read, size);
			if (BIT(ch.ctrl, 24))
				v = (size == 4) ? swapendian_int32(v) : (size == 2) ? swapendian_int16(v) : v;
			mem_write(ch.write, v, size);

			int const ring = (ch.ctrl >> 8) & 15;
			uint32_t const mask = ring ? (1U << ring) - 1 : 0xffffffff;
			if (BIT(ch.ctrl, 4))
			{
				uint32_t const a = BIT(ch.ctrl, 5) ? ch.read - size : ch.read + size;
				ch.read = (ring && !BIT(ch.ctrl, 12)) ? (ch.read & ~mask) | (a & mask) : a;
			}
			if (BIT(ch.ctrl, 6))
			{
				uint32_t const a = BIT(ch.ctrl, 7) ? ch.write - size : ch.write + size;
				ch.write = (ring && BIT(ch.ctrl, 12)) ? (ch.write & ~mask) | (a & mask) : a;
			}
			if ((ch.count >> 28) == 15)
				continue;
			ch.count--;
			if (ch.count & 0x0fffffff)
				continue;

			bool const again = (ch.count >> 28) == 1;
			ch.busy = false;
			m_dma_busy &= ~(1 << n);
			if (!BIT(ch.ctrl, 23))
			{
				m_dma_intr |= 1 << n;
				dma_irq();
			}
			int const chain = (ch.ctrl >> 13) & 15;
			if (again)
				dma_start(n);
			else if (chain != n)
				dma_start(chain);
			break;
		}
	}
}

void uvmc2_rp2350_device::dma_irq()
{
	for (int i = 0; i < 4; i++)
		for (auto &core : m_core)
			core->set_irq_line(IRQ_DMA + i, ((m_dma_intr | m_dma_intf[i]) & m_dma_inte[i]) != 0);
}


/***************************************************************************
    PIO
***************************************************************************/

void uvmc2_rp2350_device::pio_reset(int n)
{
	m_pio[n] = pio_block();
	for (auto &sm : m_pio[n].sm)
	{
		sm.clkdiv = 1 << 16;
		sm.execctrl = 31 << 12;
		sm.shiftctrl = 3 << 18;
		sm.pinctrl = 5 << 26;
		sm.osr_count = 32;
	}
}

uint32_t uvmc2_rp2350_device::pio_read(int n, uint32_t offs)
{
	pio_block &p = m_pio[n];
	switch (offs)
	{
	case 0x000: return p.enabled;
	case 0x004:
		{
			uint32_t v = 0;
			for (int i = 0; i < 4; i++)
			{
				pio_sm const &sm = p.sm[i];
				if (sm.rxn >= rx_depth(sm)) v |= 1 << i;
				if (!sm.rxn) v |= 0x100 << i;
				if (sm.txn >= tx_depth(sm)) v |= 0x10000 << i;
				if (!sm.txn) v |= 0x1000000 << i;
			}
			return v;
		}
	case 0x008: return p.fdebug;
	case 0x00c:
		{
			uint32_t v = 0;
			for (int i = 0; i < 4; i++)
				v |= (p.sm[i].txn | p.sm[i].rxn << 4) << (8 * i);
			return v;
		}
	case 0x020: case 0x024: case 0x028: case 0x02c:
		{
			pio_sm &sm = p.sm[(offs >> 2) & 3];
			m_active->note_side_effect();
			if (!sm.rxn)
				return 0;
			uint32_t const v = sm.rx[sm.rxr];
			sm.rxr = (sm.rxr + 1) & 7;
			sm.rxn--;
			pio_irq(n);
			return v;
		}
	case 0x030: return p.irq;
	case 0x038: return p.bypass;
	case 0x03c: return p.pins;
	case 0x040: return p.dirs;
	case 0x044: return 0x10200404;              // version 1, 32 instructions, 4 state machines, FIFO depth 4
	case 0x168: return p.base;
	case 0x170: case 0x17c: return p.inte[offs == 0x17c];
	case 0x174: case 0x180: return p.intf[offs == 0x180];
	}
	if (offs >= 0x048 && offs < 0x0c8)
		return p.mem[(offs - 0x48) >> 2];
	if (offs >= 0x0c8 && offs < 0x128)
	{
		pio_sm const &sm = p.sm[(offs - 0xc8) / 24];
		switch (((offs - 0xc8) % 24) >> 2)
		{
		case 0: return sm.clkdiv;
		case 1: return sm.execctrl | (sm.exec_pending ? 0x80000000 : 0);
		case 2: return sm.shiftctrl;
		case 3: return sm.pc;
		case 4: return p.mem[sm.pc];
		case 5: return sm.pinctrl;
		}
	}
	return 0;
}

void uvmc2_rp2350_device::pio_write(int n, uint32_t offs, uint32_t data)
{
	pio_block &p = m_pio[n];
	switch (offs)
	{
	case 0x000:
		for (int i = 0; i < 4; i++)
		{
			pio_sm &sm = p.sm[i];
			if (BIT(data, 4 + i))
			{
				sm.isr = sm.isr_count = 0;
				sm.osr_count = 32;
				sm.delay = 0;
				sm.exec_pending = sm.irq_wait = false;
			}
			if (BIT(data, 8 + i) || (BIT(data, i) && !BIT(p.enabled, i)))
				sm.clk = 0;
		}
		p.enabled = data & 15;
		return;
	case 0x008: p.fdebug &= ~data; return;
	case 0x010: case 0x014: case 0x018: case 0x01c:
		{
			int const i = (offs >> 2) & 3;
			pio_sm &sm = p.sm[i];
			if (sm.txn < tx_depth(sm))
				sm.tx[(sm.txr + sm.txn++) & 7] = data;
			else
				p.fdebug |= 0x10000 << i;
			pio_irq(n);
			return;
		}
	case 0x030: p.irq &= ~data; pio_irq(n); return;
	case 0x034: p.irq |= data & 0xff; pio_irq(n); return;
	case 0x038: p.bypass = data; return;
	case 0x168: p.base = data & 16; return;
	case 0x170: case 0x17c: p.inte[offs == 0x17c] = data; pio_irq(n); return;
	case 0x174: case 0x180: p.intf[offs == 0x180] = data; pio_irq(n); return;
	}
	if (offs >= 0x048 && offs < 0x0c8)
	{
		p.mem[(offs - 0x48) >> 2] = data;
		return;
	}
	if (offs >= 0x0c8 && offs < 0x128)
	{
		pio_sm &sm = p.sm[(offs - 0xc8) / 24];
		switch (((offs - 0xc8) % 24) >> 2)
		{
		case 0: sm.clkdiv = data; break;
		case 1: sm.execctrl = data & 0x7fffffff; break;
		case 2:
			if ((sm.shiftctrl ^ data) & 0xc0000000)
				sm.txn = sm.rxn = 0;            // joining the FIFOs clears them
			sm.shiftctrl = data;
			break;
		case 4:
			// runs at once, whether the state machine is enabled or not
			{
				// (and leaves the program counter alone unless it is a jump)
				uint8_t const pc = sm.pc;
				sm.exec_pending = !pio_exec(n, sm, data);
				sm.exec_instr = data;
				if (uint16_t(data) >> 13)
					sm.pc = pc;
				sm.delay = 0;
			}
			break;
		case 5: sm.pinctrl = data; break;
		}
		return;
	}
	if (offs != 0x44)
		LOGMASKED(LOG_UNKNOWN, "PIO%d write %03x = %08x\n", n, offs, data);
}

void uvmc2_rp2350_device::pio_irq(int n)
{
	pio_block &p = m_pio[n];
	if (!(p.inte[0] | p.inte[1]))
		return;
	uint32_t raw = (p.irq & 0xff) << 8;
	for (int i = 0; i < 4; i++)
	{
		if (p.sm[i].rxn) raw |= 1 << i;
		if (p.sm[i].txn < tx_depth(p.sm[i])) raw |= 0x10 << i;
	}
	for (int i = 0; i < 2; i++)
		for (auto &core : m_core)
			core->set_irq_line(IRQ_PIO0 + 2 * n + i, ((raw | p.intf[i]) & p.inte[i]) != 0);
}

void uvmc2_rp2350_device::pio_setpins(int n, bool dirs, int base, int count, uint32_t v)
{
	if (!count)
		return;
	uint32_t const mask = make_bitmask<uint32_t>(count);
	uint32_t const m = rotl_32(mask, base), d = rotl_32(v & mask, base);
	uint32_t &r = dirs ? m_pio[n].dirs : m_pio[n].pins;
	uint32_t const old = r;
	r = (r & ~m) | d;
	if (n == 2 && !dirs && r != old)
		audio_pins();
}

bool uvmc2_rp2350_device::pio_pull(pio_sm &sm)
{
	if (!sm.txn)
		return false;
	sm.osr = sm.tx[sm.txr];
	sm.txr = (sm.txr + 1) & 7;
	sm.txn--;
	sm.osr_count = 0;
	return true;
}

bool uvmc2_rp2350_device::pio_exec(int n, pio_sm &sm, uint16_t instr)
{
	pio_block &p = m_pio[n];
	int const smi = &sm - p.sm;
	int const nside = sm.pinctrl >> 29;
	int const field = (instr >> 8) & 31;
	int const arg = (instr >> 5) & 7, low = instr & 31;
	uint8_t next = (sm.pc == ((sm.execctrl >> 12) & 31)) ? (sm.execctrl >> 7) & 31 : (sm.pc + 1) & 31;

	if (nside)
	{
		bool const opt = BIT(sm.execctrl, 30);
		if (!opt || BIT(field, 4))
			pio_setpins(n, BIT(sm.execctrl, 29), (sm.pinctrl >> 10) & 31, nside - opt, (field >> (5 - nside)) & make_bitmask<uint32_t>(nside - opt));
	}

	auto const in_pins = [this, &p] () -> uint32_t { return uint32_t(pins_in() >> p.base); };
	int const pull_thresh = ((sm.shiftctrl >> 25) & 31) ? (sm.shiftctrl >> 25) & 31 : 32;
	int const push_thresh = ((sm.shiftctrl >> 20) & 31) ? (sm.shiftctrl >> 20) & 31 : 32;
	auto const push = [&sm] () -> bool
	{
		if (sm.rxn >= rx_depth(sm))
			return false;
		sm.rx[(sm.rxr + sm.rxn++) & 7] = sm.isr;
		sm.isr = sm.isr_count = 0;
		return true;
	};

	switch (instr >> 13)
	{
	case 0:     // JMP
		{
			bool take = true;
			switch (arg)
			{
			case 1: take = !sm.x; break;
			case 2: take = sm.x--; break;
			case 3: take = !sm.y; break;
			case 4: take = sm.y--; break;
			case 5: take = sm.x != sm.y; break;
			case 6: take = BIT(in_pins(), (sm.execctrl >> 24) & 31); break;
			case 7: take = sm.osr_count < pull_thresh; break;
			}
			if (take)
				next = low;
		}
		break;
	case 1:     // WAIT
		{
			bool level;
			switch (arg & 3)
			{
			case 0: level = BIT(in_pins(), low); break;
			case 1: level = BIT(in_pins(), (((sm.pinctrl >> 15) & 31) + low) & 31); break;
			case 2:
				{
					int const f = (low & 4) | (BIT(low, 4) ? (low + smi) & 3 : low & 3);
					level = BIT(p.irq, f);
					if (level && BIT(arg, 2))
					{
						p.irq &= ~(1 << f);
						pio_irq(n);
					}
				}
				break;
			default: level = BIT(in_pins(), (((sm.execctrl >> 24) & 31) + low) & 31); break;
			}
			if (level != bool(BIT(arg, 2)))
				return false;
		}
		break;
	case 2:     // IN
		{
			int const bits = low ? low : 32;
			uint32_t v = 0;
			if (BIT(sm.shiftctrl, 16) && sm.isr_count >= push_thresh)
			{
				if (!push())
					return false;           // an autopush that found the FIFO full before
				break;
			}
			switch (arg)
			{
			case 0: v = rotr_32(in_pins(), (sm.pinctrl >> 15) & 31); if (sm.shiftctrl & 31) v &= make_bitmask<uint32_t>(sm.shiftctrl & 31); break;
			case 1: v = sm.x; break;
			case 2: v = sm.y; break;
			case 6: v = sm.isr; break;
			case 7: v = sm.osr; break;
			}
			v &= make_bitmask<uint32_t>(bits);
			if (bits == 32) sm.isr = v;
			else if (BIT(sm.shiftctrl, 18)) sm.isr = (sm.isr >> bits) | (v << (32 - bits));
			else sm.isr = (sm.isr << bits) | v;
			sm.isr_count = std::min(32, sm.isr_count + bits);
			if (BIT(sm.shiftctrl, 16) && sm.isr_count >= push_thresh && !push())
				return false;
		}
		break;
	case 3:     // OUT
		{
			int const bits = low ? low : 32;
			if (BIT(sm.shiftctrl, 17) && sm.osr_count >= pull_thresh && !pio_pull(sm))
			{
				p.fdebug |= 0x1000000 << smi;
				return false;
			}
			uint32_t v;
			if (BIT(sm.shiftctrl, 19))
			{
				v = sm.osr & make_bitmask<uint32_t>(bits);
				sm.osr = (bits == 32) ? 0 : sm.osr >> bits;
			}
			else
			{
				v = (bits == 32) ? sm.osr : sm.osr >> (32 - bits);
				sm.osr = (bits == 32) ? 0 : sm.osr << bits;
			}
			sm.osr_count = std::min(32, sm.osr_count + bits);
			switch (arg)
			{
			case 0: pio_setpins(n, false, sm.pinctrl & 31, (sm.pinctrl >> 20) & 63, v); break;
			case 1: sm.x = v; break;
			case 2: sm.y = v; break;
			case 4: pio_setpins(n, true, sm.pinctrl & 31, (sm.pinctrl >> 20) & 63, v); break;
			case 5: next = v & 31; break;
			case 6: sm.isr = v; sm.isr_count = bits; break;
			case 7: sm.exec_pending = true; sm.exec_instr = v; break;
			}
			// the refill happens in the background, with or without another OUT
			if (BIT(sm.shiftctrl, 17) && sm.osr_count >= pull_thresh)
				pio_pull(sm);
		}
		break;
	case 4:     // PUSH, PULL
		if (BIT(instr, 7))
		{
			if (BIT(instr, 6) && sm.osr_count < pull_thresh)
				break;
			if (!pio_pull(sm))
			{
				p.fdebug |= 0x1000000 << smi;
				if (BIT(instr, 5))
					return false;
				sm.osr = sm.x;
				sm.osr_count = 0;
			}
		}
		else if (!(instr & 0x1f))
		{
			if (BIT(instr, 6) && sm.isr_count < push_thresh)
				break;
			if (!push())
			{
				p.fdebug |= 1 << smi;
				if (BIT(instr, 5))
					return false;
				sm.isr = sm.isr_count = 0;
			}
		}
		break;
	case 5:     // MOV
		{
			uint32_t v = 0;
			switch (low & 7)
			{
			case 0: v = rotr_32(in_pins(), (sm.pinctrl >> 15) & 31); break;
			case 1: v = sm.x; break;
			case 2: v = sm.y; break;
			case 5:
				{
					int const cnt = BIT(sm.execctrl, 5) ? sm.rxn : sm.txn;
					v = (cnt < int(sm.execctrl & 31)) ? 0xffffffff : 0;
				}
				break;
			case 6: v = sm.isr; break;
			case 7: v = sm.osr; break;
			}
			switch ((low >> 3) & 3)
			{
			case 1: v = ~v; break;
			case 2: v = bitswap<32>(v, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31); break;
			}
			switch (arg)
			{
			case 0: pio_setpins(n, false, sm.pinctrl & 31, (sm.pinctrl >> 20) & 63, v); break;
			case 1: sm.x = v; break;
			case 2: sm.y = v; break;
			case 3: pio_setpins(n, true, sm.pinctrl & 31, (sm.pinctrl >> 20) & 63, v); break;
			case 4: sm.exec_pending = true; sm.exec_instr = v; break;
			case 5: next = v & 31; break;
			case 6: sm.isr = v; sm.isr_count = 0; break;
			case 7: sm.osr = v; sm.osr_count = 0; break;
			}
		}
		break;
	case 6:     // IRQ
		{
			int const f = (low & 4) | (BIT(low, 4) ? (low + smi) & 3 : low & 3);
			if (BIT(instr, 6))
				p.irq &= ~(1 << f);
			else if (!sm.irq_wait)
			{
				p.irq |= 1 << f;
				sm.irq_wait = BIT(instr, 5);
			}
			pio_irq(n);
			if (sm.irq_wait)
			{
				if (BIT(p.irq, f))
					return false;
				sm.irq_wait = false;
			}
		}
		break;
	case 7:     // SET
		switch (arg)
		{
		case 0: pio_setpins(n, false, (sm.pinctrl >> 5) & 31, (sm.pinctrl >> 26) & 7, low); break;
		case 1: sm.x = low; break;
		case 2: sm.y = low; break;
		case 4: pio_setpins(n, true, (sm.pinctrl >> 5) & 31, (sm.pinctrl >> 26) & 7, low); break;
		}
		break;
	}

	sm.delay = field & (0x1f >> nside);
	sm.pc = next;
	return true;
}

void uvmc2_rp2350_device::pio_run(int n, int cycles)
{
	pio_block &p = m_pio[n];
	for (int i = 0; i < 4; i++)
	{
		if (!BIT(p.enabled, i))
			continue;
		pio_sm &sm = p.sm[i];
		uint32_t const div = (sm.clkdiv >> 8) ? (sm.clkdiv >> 8) : 0x1000000;
		sm.clk += cycles << 8;
		while (sm.clk >= div)
		{
			if (sm.delay)
			{
				uint32_t const d = std::min<uint32_t>(sm.delay, sm.clk / div);
				sm.delay -= d;
				sm.clk -= d * div;
				continue;
			}
			sm.clk -= div;
			bool ok;
			if (sm.exec_pending)
			{
				// an executed instruction leaves the program counter alone unless it is a jump
				uint8_t const pc = sm.pc;
				uint16_t const instr = sm.exec_instr;
				sm.exec_pending = false;
				ok = pio_exec(n, sm, instr);
				if (!ok)
					sm.exec_pending = true;
				else if ((instr >> 13) != 0)
					sm.pc = pc;
			}
			else
				ok = pio_exec(n, sm, p.mem[sm.pc]);
			if (!ok)
			{
				// nothing it waits for moves before the end of the slice
				sm.clk %= div;
				break;
			}
		}
	}
	if (p.inte[0] | p.inte[1])
		pio_irq(n);
}

// the PT8211: a bit on each rising BCK, MSB first, the last 16 taken when WS changes
void uvmc2_rp2350_device::audio_pins()
{
	uint32_t const pins = m_pio[2].pins;
	uint8_t const now = m_pio[2].base ? (pins >> 27) & 7 : 0;       // DIN, WS, BCK
	uint8_t const rise = now & ~m_dac_pins, change = now ^ m_dac_pins;
	m_dac_pins = now;
	if (BIT(change, 1))
		m_cart->dac_w(BIT(now, 1) ? 0 : 1, uint16_t(m_dac_shift));
	if (BIT(rise, 2))
		m_dac_shift = (m_dac_shift << 1) | BIT(now, 0);
}


/***************************************************************************
    the SD card, in SPI mode
***************************************************************************/

uint8_t uvmc2_rp2350_device::sd_transfer(uint8_t data)
{
	if (BIT(pins_oe(), 39) && BIT(pins_out(), 39))
	{
		// not selected
		m_sd_cmdn = 0;
		return 0xff;
	}
	if (!m_cart->sd().exists())
		return 0xff;

	uint8_t out = 0xff;
	if (m_sd_outr < m_sd_outn)
		out = m_sd_out[m_sd_outr++];
	if (m_sd_outr == m_sd_outn)
	{
		m_sd_outr = m_sd_outn = 0;
		if (m_sd_multi_r)
		{
			// the next block of a multiple read
			m_sd_out[0] = 0xff;
			m_sd_out[1] = 0xfe;
			if (!m_cart->sd().read(m_sd_lba++, &m_sd_out[2]))
				memset(&m_sd_out[2], 0, 512);
			m_sd_out[514] = m_sd_out[515] = 0xff;
			m_sd_outn = 516;
		}
	}

	if (m_sd_write == 1)
	{
		if (data == 0xfe || data == 0xfc)
		{
			m_sd_write = 2;
			m_sd_bufn = 0;
		}
		else if (data == 0xfd)
			m_sd_write = 0;
		if (data != 0xff)
			return out;
	}
	else if (m_sd_write == 2)
	{
		m_sd_buf[m_sd_bufn++] = data;
		if (m_sd_bufn == 514)
		{
			bool const ok = m_cart->sd().write(m_sd_lba++, m_sd_buf);
			m_sd_write = m_sd_multi_w ? 1 : 0;
			m_sd_out[0] = ok ? 0x05 : 0x0d;
			m_sd_out[1] = 0x00;
			m_sd_outn = 2;
			m_sd_outr = 0;
		}
		return out;
	}

	if (m_sd_cmdn || (data & 0xc0) == 0x40)
	{
		m_sd_cmd[m_sd_cmdn++] = data;
		if (m_sd_cmdn == 6)
		{
			m_sd_cmdn = 0;
			sd_command();
		}
	}
	return out;
}

void uvmc2_rp2350_device::sd_command()
{
	int const cmd = m_sd_cmd[0] & 0x3f;
	uint32_t const arg = get_u32be(&m_sd_cmd[1]);
	bool const app = m_sd_app;
	uint32_t const blocks = m_cart->sd().get_info().cylinders * m_cart->sd().get_info().heads * m_cart->sd().get_info().sectors;

	m_sd_app = false;
	m_sd_outr = m_sd_outn = 0;
	auto const put = [this] (uint8_t v) { m_sd_out[m_sd_outn++] = v; };
	auto const block = [this, &put] (const uint8_t *data, int len)
	{
		put(0xff);
		put(0xfe);
		memcpy(&m_sd_out[m_sd_outn], data, len);
		m_sd_outn += len;
		put(0xff);
		put(0xff);
	};

	LOGMASKED(LOG_SD, "SD %sCMD%d %08x\n", app ? "A" : "", cmd, arg);
	put(0xff);
	if (cmd != 12)
		m_sd_multi_r = false;
	switch (cmd)
	{
	case 0: m_sd_idle = true; m_sd_write = 0; put(0x01); break;
	case 8: put(m_sd_idle); put(0); put(0); put((arg >> 8) & 15); put(arg & 0xff); break;
	case 9:
	case 10:
		{
			uint8_t r[16] = { 0x40, 0x0e, 0x00, 0x32, 0x5b, 0x59, 0x00, 0, 0, 0, 0x7f, 0x80, 0x0a, 0x40, 0x00, 0x01 };
			if (cmd == 9)
			{
				uint32_t const c = std::max<uint32_t>(blocks / 1024, 1) - 1;
				r[7] = (c >> 16) & 0x3f;
				r[8] = c >> 8;
				r[9] = c;
			}
			else
				memcpy(r, "\x03MAVMAME \x10\0\0\0\1\0\1", 16);
			put(0);
			block(r, 16);
		}
		break;
	case 12: m_sd_multi_r = false; put(0x00); break;
	case 13: put(0); put(0); break;
	case 16: put(0); break;
	case 17:
	case 18:
		{
			uint8_t buf[512];
			if (!m_cart->sd().read(arg, buf))
			{
				put(0x40);
				break;
			}
			put(0);
			block(buf, 512);
			m_sd_lba = arg + 1;
			m_sd_multi_r = (cmd == 18);
		}
		break;
	case 24:
	case 25:
		put(0);
		m_sd_lba = arg;
		m_sd_write = 1;
		m_sd_multi_w = (cmd == 25);
		break;
	case 41: m_sd_idle = false; put(0); break;
	case 51: { static const uint8_t scr[8] = { 0x02, 0x35, 0x80 }; put(0); block(scr, 8); } break;
	case 55: m_sd_app = true; put(m_sd_idle); break;
	case 58: put(m_sd_idle); put(0xc0); put(0xff); put(0x80); put(0x00); break;     // SDHC: block addresses
	default: put(0x04 | m_sd_idle); break;
	}
}
