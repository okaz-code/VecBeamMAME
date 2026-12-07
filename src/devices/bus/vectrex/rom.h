// license:BSD-3-Clause
// copyright-holders:Fabio Priuli
#ifndef MAME_BUS_VECTREX_ROM_H
#define MAME_BUS_VECTREX_ROM_H

#pragma once

#include "slot.h"


// ======================> vectrex_rom_device

class vectrex_rom_device : public device_t,
						public device_vectrex_cart_interface
{
public:
	// construction/destruction
	vectrex_rom_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock);

	// reading and writing
	virtual uint8_t read_rom(offs_t offset) override;

protected:
	vectrex_rom_device(const machine_config &mconfig, device_type type, const char *tag, device_t *owner, uint32_t clock);

	// device-level overrides
	virtual void device_start() override { }
	virtual void device_reset() override { }
};

// ======================> vectrex_rom64k_device

class vectrex_rom64k_device : public vectrex_rom_device
{
public:
	// construction/destruction
	vectrex_rom64k_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock);

	// reading and writing
	virtual uint8_t read_rom(offs_t offset) override;
	virtual void write_bank(uint8_t data) override;

protected:
	// device-level overrides
	virtual void device_start() override ATTR_COLD;
	virtual void device_reset() override ATTR_COLD;

private:
	int m_bank;
};

// ======================> vectrex_sram_device

class vectrex_sram_device : public vectrex_rom_device
{
public:
	// construction/destruction
	vectrex_sram_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock);

	// reading and writing
	virtual void write_ram(offs_t offset, uint8_t data) override;
};


// ======================> vectrex_vb_device

// Vectorblade-style flash cart: SST39SF020A (256KiB), 4 banks of 64KiB of which the CPU sees
// $0000-$BFFF. bank = PB6 + 2 * (/IRQ high); power-on bank 3.
class vectrex_vb_device : public vectrex_rom_device
{
public:
	// construction/destruction
	vectrex_vb_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock);

	// reading and writing
	virtual uint8_t read_rom(offs_t offset) override;
	virtual void write_ram(offs_t offset, uint8_t data) override;
	virtual void write_bank(uint8_t data) override;
	virtual void write_irq(int state) override;

	virtual uint64_t flash_written_sectors() const override { return m_written_sectors; }
	virtual void set_flash_written_sectors(uint64_t mask) override { m_written_sectors = mask; }

protected:
	// device-level overrides
	virtual void device_start() override ATTR_COLD;
	virtual void device_reset() override ATTR_COLD;

private:
	enum : uint8_t
	{
		FLASH_READ = 0,     // array read (or software ID read when m_id_mode is set)
		FLASH_CMD1,         // got AA@5555
		FLASH_CMD2,         // got 55@2AAA
		FLASH_PROGRAM,      // got A0@5555, next write is the data
		FLASH_ERASE1,       // got 80@5555
		FLASH_ERASE2,       // got AA@5555
		FLASH_ERASE3        // got 55@2AAA, next write is 30@sector or 10@5555
	};

	uint32_t flash_address(offs_t offset) const { return (uint32_t(m_bank) << 16) | (offset & 0xffff); }
	void start_busy(uint32_t address, uint8_t data, const attotime &duration);

	uint8_t m_bank;
	uint8_t m_pb6;
	uint8_t m_irq_high;

	uint8_t m_flash_state;
	uint8_t m_id_mode;
	uint8_t m_busy_toggle;
	uint8_t m_busy_data;        // DQ7 reads back the complement of this while busy
	uint32_t m_busy_address;
	attotime m_busy_until;
	uint64_t m_written_sectors;
};


// device type definition
DECLARE_DEVICE_TYPE(VECTREX_ROM_STD,  vectrex_rom_device)
DECLARE_DEVICE_TYPE(VECTREX_ROM_64K,  vectrex_rom64k_device)
DECLARE_DEVICE_TYPE(VECTREX_ROM_SRAM, vectrex_sram_device)
DECLARE_DEVICE_TYPE(VECTREX_ROM_VB,   vectrex_vb_device)

#endif // MAME_BUS_VECTREX_ROM_H
