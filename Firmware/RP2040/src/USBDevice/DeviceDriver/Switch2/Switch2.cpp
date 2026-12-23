/*
 * Switch 2 Pro Controller (057E:2069) wired USB emulation.
 * Command handling ported from GP2040-CE src/drivers/switch2pro/Switch2ProDriver.cpp (MIT,
 * OpenStickCommunity), Pro Controller identity only.
 * Copyright (c) 2024 OpenStickCommunity (gp2040-ce.info). SPDX-License-Identifier: MIT
 */
#include <cstring>

#include "pico/time.h"
#include "pico/unique_id.h"

#include "Board/ogxm_log.h"
#include "USBDevice/DeviceDriver/Switch2/Switch2.h"
#include "USBDevice/DeviceDriver/Switch2/Aes128.h"
#include "USBDevice/DeviceDriver/Switch2/Switch2Rumble.h"
#include "USBDevice/DeviceDriver/Switch2/Switch2Imu.h"
#include "USBDevice/DeviceDriver/Switch/SwitchImu.h"

namespace
{
	constexpr uint8_t CMD_DIRECTION_REQUEST = 0x91;
	constexpr uint8_t CMD_DIRECTION_REPLY   = 0x01;
	constexpr uint8_t CMD_TRANSPORT_USB     = 0x00;
	constexpr uint8_t CMD_ACK               = 0xF8;
	constexpr uint16_t CMD_HEADER_LEN       = 8;
	constexpr uint16_t CMD_BUFFER_LEN       = 64;
	constexpr uint16_t CMD_REPLY_MAX        = 160;

	constexpr uint8_t VENDOR_REQ_DEVICE_INFO  = 0x02;
	constexpr uint8_t VENDOR_REQ_FACTORY_DATA = 0x03;
	constexpr uint8_t VENDOR_REQ_SET_MAX_LEN  = 0x04;

	constexpr uint32_t KEEPALIVE_MS = 50;
	/* The console streams rumble every few ms while active; stop the motors if it goes quiet
	 * (unplug, suspend) so the pad never keeps vibrating. */
	constexpr uint32_t RUMBLE_TIMEOUT_MS = 100;
	constexpr uint8_t RUMBLE_REPORT_ID = 0x02;

	enum Cmd : uint8_t
	{
		CMD_NFC          = 0x01,
		CMD_FLASH_MEMORY = 0x02,
		CMD_INIT         = 0x03,
		CMD_UNKNOWN07    = 0x07,
		CMD_CHARGE_GRIP  = 0x08,
		CMD_PLAYER_LED   = 0x09,
		CMD_VIBRATION    = 0x0A,
		CMD_BATTERY      = 0x0B,
		CMD_FEATURE      = 0x0C,
		CMD_FW_UPDATE    = 0x0D,
		CMD_FW_INFO      = 0x10,
		CMD_UNKNOWN11    = 0x11,
		CMD_UNKNOWN13    = 0x13,
		CMD_PAIRING      = 0x15,
		CMD_UNKNOWN16    = 0x16,
		CMD_UNKNOWN18    = 0x18,
	};

	constexpr uint8_t UNIFIED_REPORT_ID = 0x05;

	// Bulk command channel state. File-scope because TinyUSB class driver callbacks are plain functions.
	uint8_t cmd_request[CMD_BUFFER_LEN];
	uint8_t cmd_reply[CMD_REPLY_MAX];
	uint16_t cmd_reply_len = 0;
	bool cmd_reply_pending = false;
	volatile bool reports_enabled = true;
	// Input report the host picked with command 03/0A: 0x09 (default) or 0x05, the "unified"
	// report that carries raw motion.
	volatile uint8_t selected_report = Switch2Pro::INPUT_REPORT_ID;
	uint8_t player_led_mask = 0;
	uint8_t bt_long_term_key[16];
	uint8_t host_address[6];

	// Per-board identity (BT address, device key, serial) so the console's pairing list
	// sees the same controller across reboots.
	uint8_t factory_data[sizeof(Switch2Pro::FACTORY_DATA)];
	uint8_t device_info[sizeof(Switch2Pro::DEVICE_INFO)];
	uint8_t bt_address_reversed[sizeof(Switch2Pro::BT_ADDRESS_REVERSED)];
	uint8_t device_key[Switch2Pro::DEVICE_KEY_LEN];
	uint8_t charging_grip_data[sizeof(Switch2Pro::CHARGING_GRIP_DATA)];

	void reset_protocol_state()
	{
		cmd_reply_len = 0;
		cmd_reply_pending = false;
		reports_enabled = true;
		selected_report = Switch2Pro::INPUT_REPORT_ID;
		player_led_mask = 0;
	}

	void set_reply(uint8_t command, uint8_t sub, const uint8_t* payload, uint16_t payload_len)
	{
		if (payload_len > CMD_REPLY_MAX - CMD_HEADER_LEN)
			payload_len = CMD_REPLY_MAX - CMD_HEADER_LEN;
		std::memset(cmd_reply, 0, CMD_HEADER_LEN);
		cmd_reply[0] = command;
		cmd_reply[1] = CMD_DIRECTION_REPLY;
		cmd_reply[2] = CMD_TRANSPORT_USB;
		cmd_reply[3] = sub;
		cmd_reply[5] = CMD_ACK;
		if (payload != nullptr && payload_len > 0)
			std::memcpy(&cmd_reply[CMD_HEADER_LEN], payload, payload_len);
		cmd_reply_len = CMD_HEADER_LEN + payload_len;
	}

	void overlay_flash(uint32_t address, uint8_t* out, uint16_t length, uint32_t block_address, const uint8_t* block, uint16_t block_len)
	{
		for (uint16_t i = 0; i < length; i++)
		{
			const uint32_t a = address + i;
			if (a >= block_address && a < block_address + block_len)
				out[i] = block[a - block_address];
		}
	}

	void reply_flash_read(const uint8_t* req)
	{
		uint8_t length = req[8];
		if (length > 0x40)
			length = 0x40;
		const uint32_t address = req[12] | (req[13] << 8) | (req[14] << 16) | (static_cast<uint32_t>(req[15]) << 24);

		uint8_t payload[8 + 0x40];
		std::memset(payload, 0x00, 8);
		payload[0] = length;
		std::memcpy(&payload[4], &req[12], 4);
		uint8_t* data = &payload[8];
		std::memset(data, 0xFF, length);
		overlay_flash(address, data, length, 0x13000, factory_data, sizeof(factory_data));
		overlay_flash(address, data, length, 0x13040, Switch2Pro::FLASH_13040, sizeof(Switch2Pro::FLASH_13040));
		overlay_flash(address, data, length, 0x13080, Switch2Pro::FLASH_13080, sizeof(Switch2Pro::FLASH_13080));
		overlay_flash(address, data, length, 0x130C0, Switch2Pro::FLASH_130C0, sizeof(Switch2Pro::FLASH_130C0));
		overlay_flash(address, data, length, 0x13100, Switch2Pro::FLASH_13100, sizeof(Switch2Pro::FLASH_13100));
		set_reply(CMD_FLASH_MEMORY, req[3], payload, 8 + length);
	}

	void reply_pairing(const uint8_t* req)
	{
		switch (req[3])
		{
			case 0x01:
			{
				uint8_t payload[9] = { 0x01, 0x04, 0x01 };
				std::memcpy(&payload[3], bt_address_reversed, 6);
				set_reply(CMD_PAIRING, req[3], payload, sizeof(payload));
				break;
			}
			case 0x02:
			{
				uint8_t challenge[16];
				for (int i = 0; i < 16; i++)
					challenge[i] = req[24 - i];
				uint8_t payload[17] = { 0x01 };
				aes128::encrypt_block(bt_long_term_key, challenge, &payload[1]);
				set_reply(CMD_PAIRING, req[3], payload, sizeof(payload));
				break;
			}
			case 0x03:
			{
				const uint8_t payload[1] = { 0x01 };
				set_reply(CMD_PAIRING, req[3], payload, sizeof(payload));
				break;
			}
			case 0x04:
			{
				for (int i = 0; i < 16; i++)
					bt_long_term_key[i] = req[24 - i] ^ device_key[i];
				uint8_t payload[17] = { 0x01 };
				for (int i = 0; i < 16; i++)
					payload[1 + i] = device_key[15 - i];
				set_reply(CMD_PAIRING, req[3], payload, sizeof(payload));
				break;
			}
			default:
				set_reply(CMD_PAIRING, req[3], nullptr, 0);
				break;
		}
	}

	void handle_command(const uint8_t* req)
	{
		const uint8_t command = req[0];
		const uint8_t sub = req[3];
		OGXM_LOG("Switch2: cmd %02X/%02X\n", command, sub);

		switch (command)
		{
			case CMD_NFC:
				if (sub == 0x0C) {
					const uint8_t payload[] = { 0x61, 0x12, 0x50, 0x10 };
					set_reply(command, sub, payload, sizeof(payload));
				} else if (sub == 0x05) {
					const uint8_t payload[61] = { 0x09, 0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x00, 0x07 };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_FLASH_MEMORY:
				if (sub == 0x01 || sub == 0x04) {
					reply_flash_read(req);
				} else if (sub == 0x02) {
					set_reply(command, sub, &req[8], 8);
				} else if (sub == 0x03) {
					const uint8_t payload[4] = {};
					set_reply(command, sub, payload, sizeof(payload));
				} else if (sub == 0x05) {
					uint8_t payload[8] = {};
					std::memcpy(&payload[4], &req[12], 4);
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_INIT:
				if (sub == 0x07) {
					for (int i = 0; i < 6; i++)
						host_address[i] = req[13 - i];
					for (int i = 0; i < 16; i++)
						bt_long_term_key[i] = req[29 - i];
					set_reply(command, sub, nullptr, 0);
				} else if (sub == 0x0D) {
					reports_enabled = true;
					for (int i = 0; i < 6; i++)
						host_address[i] = req[15 - i];
					const uint8_t payload[] = { 0x01, 0x00, 0x00, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else if (sub == 0x0A) {
					if (req[8] == UNIFIED_REPORT_ID || req[8] == Switch2Pro::INPUT_REPORT_ID)
						selected_report = req[8];
					set_reply(command, sub, nullptr, 0);
				} else if (sub == 0x0F) {
					const uint8_t payload[] = { 0x05, 0x00, 0x00, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_UNKNOWN07:
				if (sub == 0x01) {
					const uint8_t payload[] = { 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_CHARGE_GRIP:
				if (sub == 0x01)
					set_reply(command, sub, charging_grip_data, 36);
				else if (sub == 0x03)
					set_reply(command, sub, charging_grip_data, 68);
				else
					set_reply(command, sub, nullptr, 0);
				break;
			case CMD_PLAYER_LED:
				if (sub == 0x07)
					player_led_mask = req[8];
				set_reply(command, sub, nullptr, 0);
				break;
			case CMD_VIBRATION:
				if (sub == 0x02) {
					const uint8_t payload[] = { req[8], 0x00, 0x00, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_BATTERY:
				if (sub == 0x03) {
					const uint8_t payload[] = { 0xA5, 0x0E, 0x00, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else if (sub == 0x04) {
					const uint8_t payload[] = { 0x34, 0x00, 0x83, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else if (sub == 0x06) {
					const uint8_t payload[] = { 0x11, 0x00, 0x00, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_FEATURE:
				if (sub == 0x01) {
					uint8_t payload[12] = {};
					if (req[8] & 0x01) payload[4] = 0x07;
					if (req[8] & 0x02) payload[5] = 0x07;
					if (req[8] & 0x04) payload[6] = 0x01;
					if (req[8] & 0x80) payload[7] = 0x01;
					if (req[8] & 0x10) payload[8] = 0x01;
					if (req[8] & 0x20) payload[9] = 0x03;
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					if (sub == 0x02 && (req[8] & 0x01) && (req[8] & 0x02))
						reports_enabled = true;
					else if (sub == 0x03)
						reports_enabled = false;
					const uint8_t payload[4] = {};
					if (sub >= 0x02 && sub <= 0x05)
						set_reply(command, sub, payload, sizeof(payload));
					else
						set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_FW_INFO:
				if (sub == 0x01) {
					const uint8_t payload[] = { 0x02, 0x01, 0x04, Switch2Pro::FW_TYPE_PRO, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_UNKNOWN11:
				if (sub == 0x01) {
					const uint8_t payload[] = { 0x01, 0x00, 0x00, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else if (sub == 0x03) {
					const uint8_t payload[] = {
						0x01, 0x20, 0x03, 0x00, 0x00, 0x0a, 0xe8, 0x1c, 0x3b, 0x79, 0x7d, 0x8b, 0x3a, 0x0a, 0xe8,
						0x9c, 0x42, 0x58, 0xa0, 0x0b, 0x42, 0x0a, 0xe8, 0x9c, 0x41, 0x58, 0xa0, 0x0b, 0x41 };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_UNKNOWN13:
				if (sub == 0x01) {
					const uint8_t payload[] = { 0x01, 0x00, 0x00, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_PAIRING:
				reply_pairing(req);
				break;
			case CMD_UNKNOWN16:
				if (sub == 0x01) {
					uint8_t payload[0x18] = {};
					payload[12] = 0x7C;
					payload[13] = 0x06;
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			case CMD_UNKNOWN18:
				if (sub == 0x01) {
					const uint8_t payload[] = { 0x00, 0x00, 0x40, 0xF0, 0x00, 0x00, 0x60, 0x00 };
					set_reply(command, sub, payload, sizeof(payload));
				} else if (sub == 0x03) {
					const uint8_t payload[] = { req[8] };
					set_reply(command, sub, payload, sizeof(payload));
				} else {
					set_reply(command, sub, nullptr, 0);
				}
				break;
			default:
				set_reply(command, sub, nullptr, 0);
				break;
		}
	}

	void send_reply(uint8_t rhport)
	{
		if (!cmd_reply_pending || usbd_edpt_busy(rhport, Switch2Pro::EP_BULK_IN))
			return;
		cmd_reply_pending = false;
		// Drop the reply rather than stop accepting commands if it can't be queued.
		if (!usbd_edpt_xfer(rhport, Switch2Pro::EP_BULK_IN, cmd_reply, cmd_reply_len))
			usbd_edpt_xfer(rhport, Switch2Pro::EP_BULK_OUT, cmd_request, sizeof(cmd_request));
	}

	void s2_init(void)
	{
		hidd_init();
		reset_protocol_state();
	}

	bool s2_deinit(void)
	{
		return hidd_deinit();
	}

	void s2_reset(uint8_t rhport)
	{
		hidd_reset(rhport);
		reset_protocol_state();
	}

	uint16_t s2_open(uint8_t rhport, tusb_desc_interface_t const* itf_desc, uint16_t max_len)
	{
		const uint8_t itf = itf_desc->bInterfaceNumber;
		if (itf == Switch2Pro::ITF_HID && itf_desc->bInterfaceClass == TUSB_CLASS_HID)
			return hidd_open(rhport, itf_desc, max_len);

		if (itf != Switch2Pro::ITF_VENDOR || itf_desc->bInterfaceClass != TUSB_CLASS_VENDOR_SPECIFIC)
			return 0;

		uint8_t const* p = reinterpret_cast<uint8_t const*>(itf_desc);
		uint8_t const* end = p + max_len;
		uint16_t len = 0;
		while (p < end)
		{
			const uint8_t type = tu_desc_type(p);
			if (len > 0 && (type == TUSB_DESC_INTERFACE_ASSOCIATION || type == TUSB_DESC_INTERFACE))
				break;
			if (type == TUSB_DESC_ENDPOINT)
			{
				tusb_desc_endpoint_t const* ep = reinterpret_cast<tusb_desc_endpoint_t const*>(p);
				TU_ASSERT(usbd_edpt_open(rhport, ep), 0);
				if (ep->bEndpointAddress == Switch2Pro::EP_BULK_OUT)
					usbd_edpt_xfer(rhport, Switch2Pro::EP_BULK_OUT, cmd_request, sizeof(cmd_request));
			}
			len += tu_desc_len(p);
			p = tu_desc_next(p);
		}
		return len;
	}

	bool s2_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request)
	{
		if (request->bmRequestType_bit.recipient != TUSB_REQ_RCPT_INTERFACE)
			return false;
		if (tu_u16_low(request->wIndex) == Switch2Pro::ITF_HID)
			return hidd_control_xfer_cb(rhport, stage, request);
		return false;
	}

	bool s2_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes)
	{
		switch (ep_addr)
		{
			case Switch2Pro::EP_BULK_OUT:
				// Firmware updates are ignored so the console fails cleanly instead of hanging.
				if (result == XFER_RESULT_SUCCESS && xferred_bytes >= 4 &&
				    cmd_request[1] == CMD_DIRECTION_REQUEST && cmd_request[2] == CMD_TRANSPORT_USB &&
				    cmd_request[0] != CMD_FW_UPDATE)
				{
					if (xferred_bytes < sizeof(cmd_request))
						std::memset(&cmd_request[xferred_bytes], 0, sizeof(cmd_request) - xferred_bytes);
					handle_command(cmd_request);
					cmd_reply_pending = true;
					send_reply(rhport);
					// The next command is accepted once this reply is out (EP_BULK_IN below), so a
					// new command can't overwrite cmd_reply while it is still being sent.
					return true;
				}
				usbd_edpt_xfer(rhport, Switch2Pro::EP_BULK_OUT, cmd_request, sizeof(cmd_request));
				return true;
			case Switch2Pro::EP_BULK_IN:
				if (cmd_reply_pending)
					send_reply(rhport);
				else
					usbd_edpt_xfer(rhport, Switch2Pro::EP_BULK_OUT, cmd_request, sizeof(cmd_request));
				return true;
			default:
				return hidd_xfer_cb(rhport, ep_addr, result, xferred_bytes);
		}
	}

	/* FNV-1a over the board's flash unique ID, then splitmix64: same scheme as GP2040-CE's
	 * getSwitchIdentityBytes, seeded from hardware instead of a stored seed. */
	void identity_bytes(uint8_t* out, size_t len)
	{
		pico_unique_board_id_t id;
		pico_get_unique_board_id(&id);
		uint64_t state = 0xCBF29CE484222325ull;  // domain 0x00 (Switch 2)
		for (size_t i = 0; i < PICO_UNIQUE_BOARD_ID_SIZE_BYTES; i++)
			state = (state ^ id.id[i]) * 0x100000001B3ull;
		for (size_t i = 0; i < len; i++)
		{
			state += 0x9E3779B97F4A7C15ull;
			uint64_t z = state;
			z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
			z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
			out[i] = static_cast<uint8_t>((z ^ (z >> 31)) & 0xFF);
		}
	}

	void load_identity()
	{
		std::memcpy(factory_data, Switch2Pro::FACTORY_DATA, sizeof(factory_data));
		std::memcpy(charging_grip_data, Switch2Pro::CHARGING_GRIP_DATA, sizeof(charging_grip_data));

		uint8_t bytes[Switch2Pro::BT_RANDOM_BYTES + Switch2Pro::DEVICE_KEY_LEN + Switch2Pro::FACTORY_SERIAL_COUNT];
		identity_bytes(bytes, sizeof(bytes));
		const uint8_t* next = bytes;

		std::memcpy(bt_address_reversed, Switch2Pro::BT_ADDRESS_REVERSED, sizeof(bt_address_reversed));
		for (int i = 0; i < Switch2Pro::BT_RANDOM_BYTES; i++)
			bt_address_reversed[i] = *next++;
		std::memcpy(device_info, Switch2Pro::DEVICE_INFO, sizeof(device_info));
		std::memcpy(&device_info[Switch2Pro::DEVICE_INFO_BT_OFFSET], bt_address_reversed, sizeof(bt_address_reversed));
		for (size_t i = 0; i < sizeof(device_key); i++)
			device_key[i] = *next++;
		for (int i = 0; i < Switch2Pro::FACTORY_SERIAL_COUNT; i++)
			factory_data[Switch2Pro::FACTORY_SERIAL_DIGITS + i] = static_cast<uint8_t>('0' + (*next++ % 10));
	}

	/* int16 stick (0 = centre, +Y = down) → packed 12-bit X/Y (Switch: +Y = up). Same centre
	 * deadzone as the Switch 1 output, so slight stick drift doesn't reach the console. */
	void pack_stick(uint8_t* out, int16_t sx, int16_t sy)
	{
		static constexpr int16_t DEADZONE = 256;
		auto to12 = [](int16_t v) -> uint16_t {
			if (v > -DEADZONE && v < DEADZONE)
				v = 0;
			int32_t u = 2048 + static_cast<int32_t>(v) / 16;
			if (u < 0) u = 0;
			if (u > Switch2Pro::STICK_MAX) u = Switch2Pro::STICK_MAX;
			return static_cast<uint16_t>(u);
		};
		const uint16_t x = to12(sx);
		const uint16_t y = static_cast<uint16_t>(Switch2Pro::STICK_MAX - to12(sy));
		out[0] = static_cast<uint8_t>(x & 0xFF);
		out[1] = static_cast<uint8_t>(((x >> 8) & 0x0F) | ((y & 0x0F) << 4));
		out[2] = static_cast<uint8_t>((y >> 4) & 0xFF);
	}
} // namespace

void Switch2Device::initialize()
{
	report_.fill(0);
	counter_ = 0;
	load_identity();
	class_driver_ = {
		.name = TUD_DRV_NAME("SWITCH2"),
		.init = s2_init,
		.deinit = s2_deinit,
		.reset = s2_reset,
		.open = s2_open,
		.control_xfer_cb = s2_control_xfer_cb,
		.xfer_cb = s2_xfer_cb,
		.sof = NULL
	};
	OGXM_LOG("Switch2: device init (Switch 2 Pro Controller emulation)\n");
}

void Switch2Device::process(const uint8_t idx, Gamepad& gamepad)
{
	(void)idx;
	const uint32_t now = to_ms_since_boot(get_absolute_time());

	if ((rumble_l_ || rumble_r_) && (now - last_rumble_ms_) >= RUMBLE_TIMEOUT_MS)
	{
		rumble_l_ = rumble_r_ = 0;
		rumble_dirty_ = true;
	}
	if (rumble_dirty_)
	{
		Gamepad::PadOut gp_out;
		gp_out.rumble_l = rumble_l_;
		gp_out.rumble_r = rumble_r_;
		gamepad.set_pad_out(gp_out);
		rumble_dirty_ = false;
	}

	Gamepad::PadIn gp_in = gamepad.get_pad_in();

	uint16_t buttons = gp_in.buttons;
	if ((buttons & C_COMBO) == C_COMBO)
		buttons = static_cast<uint16_t>((buttons & ~C_COMBO) | Gamepad::BUTTON_C);

	if (tud_suspended())
	{
		static bool prev_active = false;
		static uint32_t last_wakeup_ms = 0;
		const bool active = buttons != 0 || gp_in.dpad != 0 || gp_in.trigger_l >= 128 || gp_in.trigger_r >= 128;
		if (active && !prev_active && (now - last_wakeup_ms) >= 2000 && tud_remote_wakeup())
			last_wakeup_ms = now;
		prev_active = active;
		return;
	}
	if (!reports_enabled)
		return;

	// Face buttons by position, like Switch (1) mode: A (south) → B, B (east) → A, X (west) → Y, Y (north) → X.
	using namespace Switch2Pro;
	uint8_t b0 = 0, b1 = 0, b2 = 0;
	if (buttons & Gamepad::BUTTON_A)     b0 |= Btn0::B;
	if (buttons & Gamepad::BUTTON_B)     b0 |= Btn0::A;
	if (buttons & Gamepad::BUTTON_X)     b0 |= Btn0::Y;
	if (buttons & Gamepad::BUTTON_Y)     b0 |= Btn0::X;
	if (buttons & Gamepad::BUTTON_RB)    b0 |= Btn0::R;
	if (gp_in.trigger_r)                 b0 |= Btn0::ZR;
	if (buttons & Gamepad::BUTTON_START) b0 |= Btn0::PLUS;
	if (buttons & Gamepad::BUTTON_R3)    b0 |= Btn0::RSTICK;

	if (gp_in.dpad & Gamepad::DPAD_DOWN)  b1 |= Btn1::DOWN;
	if (gp_in.dpad & Gamepad::DPAD_RIGHT) b1 |= Btn1::RIGHT;
	if (gp_in.dpad & Gamepad::DPAD_LEFT)  b1 |= Btn1::LEFT;
	if (gp_in.dpad & Gamepad::DPAD_UP)    b1 |= Btn1::UP;
	if (buttons & Gamepad::BUTTON_LB)     b1 |= Btn1::L;
	if (gp_in.trigger_l)                  b1 |= Btn1::ZL;
	if (buttons & Gamepad::BUTTON_BACK)   b1 |= Btn1::MINUS;
	if (buttons & Gamepad::BUTTON_L3)     b1 |= Btn1::LSTICK;

	if (buttons & Gamepad::BUTTON_SYS)  b2 |= Btn2::HOME;
	if (buttons & Gamepad::BUTTON_MISC) b2 |= Btn2::CAPTURE;
	if (buttons & Gamepad::BUTTON_C)    b2 |= Btn2::C;
	if (buttons & Gamepad::BUTTON_GL)   b2 |= Btn2::GL;
	if (buttons & Gamepad::BUTTON_GR)   b2 |= Btn2::GR;

	switch_imu::Sample imu{};
	const bool has_motion = switch_imu::to_switch_sample(gp_in, imu);
	const bool unified = selected_report == UNIFIED_REPORT_ID;
	uint8_t report_id = Switch2Pro::INPUT_REPORT_ID;

	if (unified)
	{
		// Report 0x05 button layout (SDL HandleSwitchProUnifiedState), without the ID byte.
		report_id = UNIFIED_REPORT_ID;
		report_.fill(0);
		uint8_t u0 = 0, u1 = 0, u2 = 0, u3 = 0;
		if (b0 & Btn0::Y)      u0 |= 0x01;
		if (b0 & Btn0::X)      u0 |= 0x02;
		if (b0 & Btn0::B)      u0 |= 0x04;
		if (b0 & Btn0::A)      u0 |= 0x08;
		if (b0 & Btn0::R)      u0 |= 0x40;
		if (b0 & Btn0::ZR)     u0 |= 0x80;
		if (b1 & Btn1::MINUS)  u1 |= 0x01;
		if (b0 & Btn0::PLUS)   u1 |= 0x02;
		if (b0 & Btn0::RSTICK) u1 |= 0x04;
		if (b1 & Btn1::LSTICK) u1 |= 0x08;
		if (b2 & Btn2::HOME)   u1 |= 0x10;
		if (b2 & Btn2::CAPTURE) u1 |= 0x20;
		if (b2 & Btn2::C)      u1 |= 0x40;
		if (b1 & Btn1::DOWN)   u2 |= 0x01;
		if (b1 & Btn1::UP)     u2 |= 0x02;
		if (b1 & Btn1::RIGHT)  u2 |= 0x04;
		if (b1 & Btn1::LEFT)   u2 |= 0x08;
		if (b1 & Btn1::L)      u2 |= 0x40;
		if (b1 & Btn1::ZL)     u2 |= 0x80;
		if (b2 & Btn2::GR)     u3 |= 0x01;
		if (b2 & Btn2::GL)     u3 |= 0x02;
		report_[4] = u0;
		report_[5] = u1;
		report_[6] = u2;
		report_[7] = u3;
		pack_stick(&report_[10], gp_in.joystick_lx, gp_in.joystick_ly);
		pack_stick(&report_[13], gp_in.joystick_rx, gp_in.joystick_ry);
		report_[0x1F] = 0xD8;  // battery 3800 mV, u16 LE
		report_[0x20] = 0x0E;
		if (has_motion)
			switch2_imu::write_unified(report_.data(), time_us_32(), imu.accel, imu.gyro);
	}
	else
	{
		if (last_report_id_ == UNIFIED_REPORT_ID)
			report_.fill(0);
		report_[1] = 0x23;
		report_[2] = b0;
		report_[3] = b1;
		report_[4] = b2;
		pack_stick(&report_[5], gp_in.joystick_lx, gp_in.joystick_ly);
		pack_stick(&report_[8], gp_in.joystick_rx, gp_in.joystick_ry);
		report_[11] = 0x38;
		if (!has_motion)
			imu_.clear(report_.data());
	}

	// With motion the console needs a steady sample stream, so send whenever HID is ready.
	const uint8_t* state = unified ? &report_[4] : &report_[2];
	const bool changed = report_id != last_report_id_ ||
	                     std::memcmp(state, last_sent_.data(), last_sent_.size()) != 0;
	if (!has_motion && !changed && (now - last_sent_ms_) < KEEPALIVE_MS)
		return;
	if (!tud_hid_n_ready(0))
		return;
	// Only for a report that goes out: the sample delta must span the time since the last sent
	// report, or the console reads the rotation as several times faster than it was.
	if (!unified && has_motion)
		imu_.write(report_.data(), time_us_32(), imu.accel, imu.gyro);

	if (unified)
	{
		const uint32_t ms = now;
		report_[0] = static_cast<uint8_t>(ms);
		report_[1] = static_cast<uint8_t>(ms >> 8);
		report_[2] = static_cast<uint8_t>(ms >> 16);
		report_[3] = static_cast<uint8_t>(ms >> 24);
	}
	else
	{
		report_[0] = counter_;
	}
	if (!tud_hid_n_report(0, report_id, report_.data(), report_.size()))
		return;
	std::memcpy(last_sent_.data(), state, last_sent_.size());
	last_report_id_ = report_id;
	last_sent_ms_ = now;
	counter_++;
}

uint16_t Switch2Device::get_report_cb(uint8_t, uint8_t, hid_report_type_t, uint8_t*, uint16_t)
{
	return 0;
}

void Switch2Device::set_report_cb(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t const* buffer, uint16_t bufsize)
{
	(void)itf;
	if (report_type != HID_REPORT_TYPE_OUTPUT && report_type != HID_REPORT_TYPE_INVALID)
		return;
	// Interrupt OUT: report_id is 0 and the ID is buffer[0]. Control SET_REPORT: ID passed separately.
	if (report_id == 0)
	{
		if (bufsize < 1)
			return;
		report_id = buffer[0];
		buffer++;
		bufsize--;
	}
	if (report_id != RUMBLE_REPORT_ID)
		return;

	uint8_t l = 0, r = 0;
	if (!switch2_rumble::decode(buffer, bufsize, l, r))
		return;
	last_rumble_ms_ = to_ms_since_boot(get_absolute_time());
	if (l != rumble_l_ || r != rumble_r_)
	{
		rumble_l_ = l;
		rumble_r_ = r;
		rumble_dirty_ = true;
	}
}

bool Switch2Device::vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request)
{
	if (stage != CONTROL_STAGE_SETUP)
		return true;

	if (request->bmRequestType_bit.direction == TUSB_DIR_IN)
	{
		static uint8_t factory[64];
		switch (request->bRequest)
		{
			case VENDOR_REQ_DEVICE_INFO:
				return tud_control_xfer(rhport, request, device_info, sizeof(device_info));
			case VENDOR_REQ_FACTORY_DATA:
				std::memset(factory, 0xFF, sizeof(factory));
				std::memcpy(factory, factory_data, sizeof(factory_data));
				return tud_control_xfer(rhport, request, factory, sizeof(factory));
			default:
				return false;
		}
	}

	if (request->bRequest == VENDOR_REQ_SET_MAX_LEN)
	{
		static uint8_t sink[64];
		if (request->wLength == 0)
			return tud_control_status(rhport, request);
		return tud_control_xfer(rhport, request, sink, request->wLength < sizeof(sink) ? request->wLength : sizeof(sink));
	}
	return false;
}

const uint16_t* Switch2Device::get_descriptor_string_cb(uint8_t index, uint16_t langid)
{
	(void)langid;
	static uint16_t desc[64];
	uint8_t count = 0;
	if (index == 0)
	{
		for (uint16_t lang : Switch2Pro::LANGUAGE_IDS)
			desc[1 + count++] = lang;
	}
	else if (index == 0xEE)
	{
		const char* signature = "MSFT100";
		for (; signature[count] != '\0'; count++)
			desc[1 + count] = static_cast<uint16_t>(signature[count]);
		desc[1 + count++] = 0x01;
	}
	else if (index < TU_ARRAY_SIZE(Switch2Pro::STRINGS))
	{
		const char* value = Switch2Pro::STRINGS[index];
		for (; value[count] != '\0' && count < TU_ARRAY_SIZE(desc) - 1; count++)
			desc[1 + count] = static_cast<uint16_t>(value[count]);
	}
	else
	{
		return nullptr;
	}
	desc[0] = static_cast<uint16_t>((TUSB_DESC_STRING << 8) | (2 * count + 2));
	return desc;
}

const uint8_t* Switch2Device::get_descriptor_device_cb()
{
	return Switch2Pro::DEVICE_DESCRIPTOR;
}

const uint8_t* Switch2Device::get_hid_descriptor_report_cb(uint8_t itf)
{
	(void)itf;
	return Switch2Pro::REPORT_DESCRIPTOR;
}

const uint8_t* Switch2Device::get_descriptor_configuration_cb(uint8_t index)
{
	(void)index;
	return Switch2Pro::CONFIGURATION_DESCRIPTOR;
}

const uint8_t* Switch2Device::get_descriptor_device_qualifier_cb()
{
	return Switch2Pro::DEVICE_QUALIFIER;
}
