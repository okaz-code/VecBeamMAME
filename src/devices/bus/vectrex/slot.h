// license:BSD-3-Clause
// copyright-holders:Fabio Priuli
#ifndef MAME_BUS_VECTREX_SLOT_H
#define MAME_BUS_VECTREX_SLOT_H

#pragma once

#include "imagedev/cartrom.h"


/***************************************************************************
 TYPE DEFINITIONS
 ***************************************************************************/


/* PCB */
enum
{
	VECTREX_STD = 0,
	VECTREX_64K,
	VECTREX_SRAM,
	VECTREX_VB,     // Vectorblade-style 256KiB flash: 4 x 64KiB banks, $0000-$BFFF, PB6 + /IRQ select
	VECTREX_UVMC2   // Ultimate Vectrex Multicart 2: an RP2350 that halts the 6809 and masters the bus (.um2 images)
};

// 3D setup
enum
{
	VEC3D_NONE = 0,
	VEC3D_MINEST,
	VEC3D_CCOAST,
	VEC3D_NARROW
};

class vectrex_cart_slot_device;

// ======================> device_vectrex_cart_interface

class device_vectrex_cart_interface : public device_interface
{
public:
	// construction/destruction
	virtual ~device_vectrex_cart_interface();

	// reading and writing
	virtual uint8_t read_rom(offs_t offset) { return 0xff; }
	virtual void write_ram(offs_t offset, uint8_t data) { }
	virtual void write_bank(uint8_t data) { }
	virtual void write_irq(int state) { }

	// flash persistence (Vectorblade-style carts): one bit per 4KiB sector written since the ROM was loaded
	virtual uint64_t flash_written_sectors() const { return 0; }
	virtual void set_flash_written_sectors(uint64_t mask) { }

	void rom_alloc(uint32_t size);
	uint8_t* get_rom_base() { return m_rom; }
	uint32_t get_rom_size() { return m_rom_size; }

	// the port as seen from a cartridge that masters the bus
	vectrex_cart_slot_device &slot() { return *m_slot; }

protected:
	device_vectrex_cart_interface(const machine_config &mconfig, device_t &device);

	// internal state
	uint8_t *m_rom;
	uint32_t m_rom_size;

private:
	vectrex_cart_slot_device *const m_slot;
};


// ======================> vectrex_cart_slot_device

class vectrex_cart_slot_device : public device_t,
								public device_cartrom_image_interface,
								public device_single_card_slot_interface<device_vectrex_cart_interface>
{
public:
	// construction/destruction
	vectrex_cart_slot_device(const machine_config &mconfig, const char *tag, device_t *owner, uint32_t clock = 0);
	virtual ~vectrex_cart_slot_device();

	// device_image_interface implementation
	virtual std::pair<std::error_condition, std::string> call_load() override;
	virtual void call_unload() override;

	virtual bool is_reset_on_load() const noexcept override { return true; }
	virtual const char *image_interface() const noexcept override { return "vectrex_cart"; }
	virtual const char *file_extensions() const noexcept override { return "bin,gam,vec,um2"; }

	// device_slot_interface implementation
	virtual std::string get_default_card_software(get_default_card_software_hook &hook) const override;

	int get_type() { return m_type; }
	int get_vec3d() { return m_vec3d; }

	// reading and writing
	uint8_t read_rom(offs_t offset);
	void write_ram(offs_t offset, uint8_t data);
	void write_bank(uint8_t data);
	void write_irq(int state);

	// for a cartridge that halts the CPU and drives the bus itself
	auto halt_callback() { return m_halt_cb.bind(); }
	template <typename T> void set_bus_space(T &&tag, int spacenum) { m_bus.set_tag(std::forward<T>(tag), spacenum); }
	uint8_t bus_r(offs_t offset) { return m_bus->read_byte(offset); }
	void bus_w(offs_t offset, uint8_t data) { m_bus->write_byte(offset, data); }
	void halt_w(int state) { m_halt_cb(state); }

protected:
	// device_t implementation
	virtual void device_start() override ATTR_COLD;

	int m_type, m_vec3d;
	device_vectrex_cart_interface *m_cart;
	optional_address_space m_bus;
	devcb_write_line m_halt_cb;
};



// device type definition
DECLARE_DEVICE_TYPE(VECTREX_CART_SLOT, vectrex_cart_slot_device)

#endif // MAME_BUS_VECTREX_SLOT_H
