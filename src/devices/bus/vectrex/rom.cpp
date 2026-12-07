// license:BSD-3-Clause
// copyright-holders:Fabio Priuli
/***********************************************************************************************************


 GCE Vectrex cart emulation

 TODO:
   - better understand how much SRAM is expected to be present by the homebrew using
     this cart type and use a RAM array instead of the ROM region for writes

 ***********************************************************************************************************/


#include "emu.h"
#include "rom.h"


//-------------------------------------------------
//  vectrex_rom_device - constructor
//-------------------------------------------------

DEFINE_DEVICE_TYPE(VECTREX_ROM_STD,  vectrex_rom_device,    "vectrex_rom",  "Vectrex Standard Carts")
DEFINE_DEVICE_TYPE(VECTREX_ROM_64K,  vectrex_rom64k_device, "vectrex_64k",  "Vectrex Carts w/Bankswitch")
DEFINE_DEVICE_TYPE(VECTREX_ROM_SRAM, vectrex_sram_device,   "vectrex_sram", "Vectrex Carts w/SRAM")
DEFINE_DEVICE_TYPE(VECTREX_ROM_VB,   vectrex_vb_device,     "vectrex_vb",   "Vectrex Vectorblade-style Flash Carts")


vectrex_rom_device::vectrex_rom_device(const machine_config &mconfig, device_type type, const char *tag, device_t *owner, uint32_t clock)
	: device_t(mconfig, type, tag, owner, clock), device_vectrex_cart_interface(mconfig, *this)
{
}

vectrex_rom_device::vectrex_rom_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: vectrex_rom_device(mconfig, VECTREX_ROM_STD, tag, owner, clock)
{
}

vectrex_rom64k_device::vectrex_rom64k_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: vectrex_rom_device(mconfig, VECTREX_ROM_64K, tag, owner, clock), m_bank(0)
{
}

vectrex_sram_device::vectrex_sram_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: vectrex_rom_device(mconfig, VECTREX_ROM_SRAM, tag, owner, clock)
{
}

vectrex_vb_device::vectrex_vb_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock)
	: vectrex_rom_device(mconfig, VECTREX_ROM_VB, tag, owner, clock)
	, m_bank(3), m_pb6(1), m_irq_high(1)
	, m_flash_state(FLASH_READ), m_id_mode(0), m_busy_toggle(0), m_busy_data(0), m_busy_address(0)
	, m_written_sectors(0)
{
}


void vectrex_rom64k_device::device_start()
{
	save_item(NAME(m_bank));
}

void vectrex_rom64k_device::device_reset()
{
	// Resetting to 1 instead of 0 fixes 64KiB cartridges that don't have a workaround
	// for the fact that MAME does not currently emulate the pull-up resistor on the 6522's PB6 line.
	// TODO: correctly emulate PB6 pull-up behavior (line should be high whenever PB6 set to input).
	m_bank = 1;
}


/*-------------------------------------------------
 mapper specific handlers
 -------------------------------------------------*/

uint8_t vectrex_rom_device::read_rom(offs_t offset)
{
	if (offset < m_rom_size)
		return m_rom[offset];
	else
		return 0xff;
}


uint8_t vectrex_rom64k_device::read_rom(offs_t offset)
{
	return m_rom[(offset + m_bank * 0x8000) & (m_rom_size - 1)];
}

void vectrex_rom64k_device::write_bank(uint8_t data)
{
	m_bank = data >> 6;
}

void vectrex_sram_device::write_ram(offs_t offset, uint8_t data)
{
	m_rom[offset & (m_rom_size - 1)] = data;
}


/*-------------------------------------------------
 Vectorblade-style flash cart

 Bank select (as on Malban's Vectorblade cart and in
 his vecx): bank = PB6 + 2 * (/IRQ high). /IRQ is the
 VIA IRQ output on the cart port; games pull it low on
 purpose by masking the CPU and enabling the shift
 register interrupt after a shift-out.

 Flash: SST39SF020A, ID $BF/$B6, 4KiB sectors. The
 command addresses are decoded on A0-A14 only; A15-A17
 come from the bank.
 -------------------------------------------------*/

void vectrex_vb_device::device_start()
{
	save_item(NAME(m_bank));
	save_item(NAME(m_pb6));
	save_item(NAME(m_irq_high));
	save_item(NAME(m_flash_state));
	save_item(NAME(m_id_mode));
	save_item(NAME(m_busy_toggle));
	save_item(NAME(m_busy_data));
	save_item(NAME(m_busy_address));
	save_item(NAME(m_busy_until));
	save_item(NAME(m_written_sectors));
	// The flash array itself lives in the cart ROM region, which is allocated at image load
	// (after device_start), so it is not part of save states; like the SRAM cart type.
}

void vectrex_vb_device::device_reset()
{
	// Power-on: DDRB is all input (PB6 pulled up) and the VIA IRQ output is inactive.
	m_pb6 = 1;
	m_irq_high = 1;
	m_bank = 3;
	m_flash_state = FLASH_READ;
	m_id_mode = 0;
	m_busy_until = attotime::zero;
}

void vectrex_vb_device::write_bank(uint8_t data)
{
	m_pb6 = BIT(data, 6);
	m_bank = m_pb6 | (m_irq_high << 1);
}

void vectrex_vb_device::write_irq(int state)
{
	m_irq_high = state ? 0 : 1;
	m_bank = m_pb6 | (m_irq_high << 1);
}

void vectrex_vb_device::start_busy(uint32_t address, uint8_t data, const attotime &duration)
{
	m_busy_address = address;
	m_busy_data = data;
	m_busy_toggle = 0;
	m_busy_until = machine().time() + duration;
}

uint8_t vectrex_vb_device::read_rom(offs_t offset)
{
	uint32_t const address = flash_address(offset);

	// embedded program/erase running: DQ7 = complement of the data, DQ6 toggles on every read
	if (m_busy_until > machine().time())
	{
		uint8_t const status = (~m_busy_data & 0x80) | (m_busy_toggle ? 0x40 : 0x00);
		if (!machine().side_effects_disabled())
			m_busy_toggle ^= 1;
		return status;
	}

	if (m_id_mode)
		return BIT(offset, 0) ? 0xb6 : 0xbf; // SST, SST39SF020A

	return m_rom[address & (m_rom_size - 1)];
}

void vectrex_vb_device::write_ram(offs_t offset, uint8_t data)
{
	uint32_t const address = flash_address(offset) & (m_rom_size - 1);
	uint16_t const cmd = offset & 0x7fff;

	// commands are ignored while an embedded operation runs
	if (m_busy_until > machine().time())
		return;

	switch (m_flash_state)
	{
	case FLASH_PROGRAM:
		// programming can only clear bits
		m_rom[address] &= data;
		m_written_sectors |= uint64_t(1) << (address >> 12);
		start_busy(address, data, attotime::from_usec(20));
		m_flash_state = FLASH_READ;
		return;

	case FLASH_CMD1:
		m_flash_state = (cmd == 0x2aaa && data == 0x55) ? FLASH_CMD2 : FLASH_READ;
		return;

	case FLASH_CMD2:
		m_flash_state = FLASH_READ;
		if (cmd != 0x5555)
			return;
		switch (data)
		{
		case 0x90: m_id_mode = 1; break;
		case 0xf0: m_id_mode = 0; break;
		case 0xa0: m_flash_state = FLASH_PROGRAM; break;
		case 0x80: m_flash_state = FLASH_ERASE1; break;
		}
		return;

	case FLASH_ERASE1:
		m_flash_state = (cmd == 0x5555 && data == 0xaa) ? FLASH_ERASE2 : FLASH_READ;
		return;

	case FLASH_ERASE2:
		m_flash_state = (cmd == 0x2aaa && data == 0x55) ? FLASH_ERASE3 : FLASH_READ;
		return;

	case FLASH_ERASE3:
		m_flash_state = FLASH_READ;
		if (data == 0x30)
		{
			// sector erase: 18ms typical, 25ms max
			uint32_t const base = address & ~uint32_t(0xfff);
			std::fill_n(&m_rom[base], 0x1000, 0xff);
			m_written_sectors |= uint64_t(1) << (base >> 12);
			start_busy(base, 0xff, attotime::from_msec(18));
		}
		else if (data == 0x10 && cmd == 0x5555)
		{
			// chip erase: 70ms typical
			std::fill_n(m_rom, m_rom_size, 0xff);
			m_written_sectors = ~uint64_t(0);
			start_busy(address, 0xff, attotime::from_msec(70));
		}
		return;

	case FLASH_READ:
	default:
		if (data == 0xf0)
		{
			// single-cycle software ID exit / reset
			m_id_mode = 0;
			m_flash_state = FLASH_READ;
		}
		else if (cmd == 0x5555 && data == 0xaa)
		{
			m_flash_state = FLASH_CMD1;
		}
		return;
	}
}
