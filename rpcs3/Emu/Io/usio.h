#pragma once

#include "Emu/system_utils.hpp"
#include "Emu/Io/usb_device.h"
#include "Emu/Io/usio_types.h"

#include <set>

class usb_device_usio : public usb_device_emulated
{
public:
	usb_device_usio(const std::array<u8, 7>& location);
	~usb_device_usio();

	static std::shared_ptr<usb_device> make_instance(u32 controller_index, const std::array<u8, 7>& location);
	static u16 get_num_emu_devices();

	void control_transfer(u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, u32 buf_size, u8* buf, UsbTransfer* transfer) override;
	void interrupt_transfer(u32 buf_size, u8* buf, u32 endpoint, UsbTransfer* transfer) override;

private:
	void load_backup();
	void save_backup();
	void translate_input_taiko();
	void translate_input_tekken();
	void emulate_card_reader(std::vector<u8>& buf, u16 reg);
	void tap_card(usz player);
	void usio_write(u8 channel, u16 reg, std::vector<u8>& data);
	void usio_read(u8 channel, u16 reg, u16 size);
	void usio_init(u8 channel, u16 reg, u16 size);

	// Game Vault: short arcade lines for the player report (each kind of request once, button changes up to a limit)
	bool note_first(u8 operation, u8 channel, u16 reg);
	void note_input(const char* layout, u64 digital_1, u64 digital_2, u16 coins);

private:
	bool is_used = false;
	const std::string usio_backup_path = rpcs3::utils::get_hdd1_dir() + "/caches/usiobackup.bin";
	std::vector<u8> response;

	std::array<usio_io_status, 2> m_io_status;

	std::set<u32> m_noted_requests;
	u64 m_command_count = 0;
	u64 m_last_digital[2] = {};
	u16 m_last_coins = 0;
	u32 m_noted_inputs = 0;
	bool m_noted_pads = false;
};
