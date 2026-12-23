#pragma once

#include <atomic>
#include <cstdint>

/** True while the USB output driver is Switch2Device. Used for the faster rumble loop,
 *  per-pad rumble strength (Bluetooth and wired) and Xbox Share → C. */
namespace Switch2Active
{
	inline std::atomic<bool> enabled{false};

	inline void set(bool on)
	{
		enabled.store(on, std::memory_order_release);
	}

	inline bool is_enabled()
	{
		return enabled.load(std::memory_order_acquire);
	}

	/* Switch 2 output sends the console's rumble at full 0-255 range. PlayStation pads' motors are
	 * strong even at low values: compared side by side with a real Pro 2 (Smash), they felt right
	 * at 72/255. Xbox pads take 0-100 % and barely spin at that level, so they keep full range. */
	static constexpr uint8_t kPlaystationRumbleMax = 72;

	inline uint8_t playstation_rumble(uint8_t value)
	{
		return is_enabled() ? static_cast<uint8_t>(value * kPlaystationRumbleMax / 255) : value;
	}
}
