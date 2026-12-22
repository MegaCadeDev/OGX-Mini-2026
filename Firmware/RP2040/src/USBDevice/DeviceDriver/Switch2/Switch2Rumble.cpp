#include "USBDevice/DeviceDriver/Switch2/Switch2Rumble.h"

namespace
{
	constexpr uint16_t BLOCK_LEN = 16;
	constexpr uint16_t SAMPLE_LEN = 5;
	constexpr uint16_t SAMPLES_PER_BLOCK = 3;

	uint8_t to_motor(uint16_t amp)
	{
		const uint32_t a = amp > switch2_rumble::FULL_SCALE_AMP ? switch2_rumble::FULL_SCALE_AMP : amp;
		return static_cast<uint8_t>(a * switch2_rumble::MAX_MOTOR / switch2_rumble::FULL_SCALE_AMP);
	}
}

uint16_t switch2_rumble::block_amplitude(const uint8_t block[16])
{
	if ((block[0] & 0xF0) != 0x50)
		return 0;
	for (int s = SAMPLES_PER_BLOCK - 1; s >= 0; --s)
	{
		const uint8_t* b = &block[1 + s * SAMPLE_LEN];
		const uint64_t v = static_cast<uint64_t>(b[0]) | (static_cast<uint64_t>(b[1]) << 8) |
		                   (static_cast<uint64_t>(b[2]) << 16) | (static_cast<uint64_t>(b[3]) << 24) |
		                   (static_cast<uint64_t>(b[4]) << 32);
		if (v == 0)
			continue;  // unused sample slot
		const uint16_t hi_amp = static_cast<uint16_t>((v >> 10) & 0x3FF);
		const uint16_t lo_amp = static_cast<uint16_t>((v >> 30) & 0x3FF);
		return hi_amp > lo_amp ? hi_amp : lo_amp;
	}
	return 0;
}

bool switch2_rumble::decode(const uint8_t* data, uint16_t len, uint8_t& left, uint8_t& right)
{
	if (len < 2 * BLOCK_LEN)
		return false;
	const bool l_ok = (data[0] & 0xF0) == 0x50;
	const bool r_ok = (data[BLOCK_LEN] & 0xF0) == 0x50;
	if (!l_ok && !r_ok)
		return false;
	left = to_motor(block_amplitude(&data[0]));
	right = to_motor(block_amplitude(&data[BLOCK_LEN]));
	return true;
}

#if defined(SWITCH2_RUMBLE_SELFTEST)
// Host check: c++ -std=c++17 -DSWITCH2_RUMBLE_SELFTEST -I<src> Switch2Rumble.cpp && ./a.out
#include <cassert>
#include <cstdio>
#include <cstring>

// Same packing as hid-switch2's switch2_encode_rumble().
static void encode(uint16_t hf, uint16_t ha, uint16_t lf, uint16_t la, uint8_t out[5])
{
	out[0] = static_cast<uint8_t>(hf);
	out[1] = static_cast<uint8_t>((hf >> 8) | (ha << 2));
	out[2] = static_cast<uint8_t>((ha >> 6) | (lf << 4));
	out[3] = static_cast<uint8_t>((lf >> 4) | (la << 6));
	out[4] = static_cast<uint8_t>(la >> 2);
}

int main()
{
	uint8_t data[63] = {};
	uint8_t l = 1, r = 1;

	// Silence: valid headers, zero amplitude.
	data[0] = 0x53; data[16] = 0x53;
	assert(switch2_rumble::decode(data, sizeof(data), l, r) && l == 0 && r == 0);

	// Left: only the first sample filled (hid-switch2 style), low band full scale -> MAX_MOTOR.
	// Right: high band at half scale in the last sample -> about MAX_MOTOR / 2.
	encode(0x187, 0, 0x112, switch2_rumble::FULL_SCALE_AMP, &data[1]);
	encode(0x187, switch2_rumble::FULL_SCALE_AMP / 2, 0x112, 0, &data[16 + 1 + 2 * 5]);
	assert(switch2_rumble::decode(data, sizeof(data), l, r));
	assert(l == switch2_rumble::MAX_MOTOR && r == (switch2_rumble::FULL_SCALE_AMP / 2) * switch2_rumble::MAX_MOTOR / switch2_rumble::FULL_SCALE_AMP);

	// silence -> tap -> silence in one packet leaves the motor off (last sample wins, not the peak).
	encode(0x187, 0, 0x112, 0, &data[1]);
	encode(0x187, 900, 0x112, 900, &data[1 + 5]);
	encode(0x187, 0, 0x112, 0, &data[1 + 10]);
	assert(switch2_rumble::block_amplitude(&data[0]) == 0);
	assert(switch2_rumble::decode(data, sizeof(data), l, r) && l == 0);

	// Max 10-bit field decodes intact.
	std::memset(&data[1], 0, 15);
	encode(0x3FF, 1023, 0x3FF, 0, &data[1]);
	assert(switch2_rumble::block_amplitude(&data[0]) == 1023);
	assert(switch2_rumble::decode(data, sizeof(data), l, r) && l == switch2_rumble::MAX_MOTOR);

	// No valid headers, or too short: rejected.
	std::memset(data, 0, sizeof(data));
	assert(!switch2_rumble::decode(data, sizeof(data), l, r));
	data[0] = 0x50;
	assert(!switch2_rumble::decode(data, 20, l, r));

	std::puts("switch2 rumble ok");
	return 0;
}
#endif
