#ifndef _SWITCH2_RUMBLE_H_
#define _SWITCH2_RUMBLE_H_

#include <cstdint>

/* Switch 2 HD rumble from the console (USB HID output report 0x02, Pro Controller).
 *
 * Report layout without the report ID byte: block L at [0], block R at [0x10], 16 bytes each.
 * A block is a header (0x50 | sequence) followed by three 5-byte samples. A sample packs four
 * 10-bit fields, little-endian: high-band freq, high-band amp, low-band freq, low-band amp.
 * Format reference: Valve's hid-switch2 Linux driver and Bluepad32's Switch 2 BLE parser. */
namespace switch2_rumble
{
	/* Linear: motor = MAX_MOTOR * amp / FULL_SCALE_AMP. A squared curve left most console effects
	 * too weak to feel. Per-pad strength (PlayStation pads are softened) is in Bluepad32 set_rumble,
	 * since an Xbox pad barely spins at the level that suits a DualSense. */
	static constexpr uint16_t FULL_SCALE_AMP = 1023;
	static constexpr uint8_t MAX_MOTOR = 255;

	/* Amplitude (0..1023, stronger band) of the last filled sample in one 16-byte block: the
	 * state the motor is left in, as the Switch 1 HD rumble decoder does. Taking the peak of all
	 * three turned short taps into long buzzes, since Bluetooth pads replay the peak for 250 ms.
	 * An all-zero sample is unused (hosts may fill only the first). 0 if the header is not 0x5X. */
	uint16_t block_amplitude(const uint8_t block[16]);

	/* Decode report 0x02 data (report ID already removed) into motor strengths 0..255.
	 * Returns false if the data is too short or neither block has a valid header. */
	bool decode(const uint8_t* data, uint16_t len, uint8_t& left, uint8_t& right);
}

#endif // _SWITCH2_RUMBLE_H_
