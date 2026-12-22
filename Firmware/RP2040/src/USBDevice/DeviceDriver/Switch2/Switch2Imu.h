#ifndef _SWITCH2_IMU_H_
#define _SWITCH2_IMU_H_

#include <cstdint>

/* Motion block of the Switch 2 Pro input report 0x09, as SDL's hidapi Switch 2 driver (zlib)
 * decodes it. Offsets below are in the report without its ID byte.
 *
 *   [14]       format: 30 = quaternion + accel (0 = no motion)
 *   [15..17]   md[0..2]  12-bit sample counter and 12-bit delta since the previous sample,
 *                         in sensor ticks (a real Pro 2 runs ~960/s: +4 per 4 ms report, sometimes +3)
 *   [18]       md[3]     0x0C on a real Pro 2 (meaning unknown)
 *   [19..30]   md[4..15] orientation quaternion: md[4] bits 0-1 = index of the largest component,
 *                         the other three as (q_j / q_largest) mapped to 25 bits, at bit offsets
 *                         9, 40 and 71 of the stream starting at md[4]
 *   [31..42]   md[16..27] accel int32 x3 (right, front, up), 2^28 per g (+-8 g)
 *   [43]       md[28]    0xB4..0xCA on a real Pro 2, drifting slowly (likely temperature)
 * md[3], md[28] and the tick rate come from a capture of a real Pro 2 after the console's
 * feature enable (0C/04 mask 0x2F); the console ignored this block while they were zero.
 *
 * The pad sends no gyro rates in this format: the receiver gets them from the change in
 * orientation between reports. So the encoder integrates the source gyro into a quaternion.
 * SDL's axes: x right, y up, z toward the player.
 *
 * Input is a Switch 1 Pro sample from switch_imu::to_switch_sample() (axes x front, y left,
 * z up; accel 4096/g, gyro 13371/936 counts per deg/s), so every motion source the Switch 1
 * output already supports (DualSense, DS4, Switch Pro) works here too. */
namespace switch2_imu
{
	static constexpr uint8_t OFF_FORMAT = 14;
	static constexpr uint8_t OFF_DATA = 15;
	static constexpr uint8_t FORMAT_QUAT = 30;
	static constexpr uint32_t TICK_HZ = 960;
	static constexpr uint8_t MD3_REAL = 0x0C;
	static constexpr uint8_t MD28_REAL = 0xB8;

	/* Turning speed multiplier, if in-game aiming feels too fast or slow. */
	static constexpr float GYRO_GAIN = 1.0f;

	/* Report 0x05 (the "unified" report a host selects with bulk command 03/0A), the layout SDL
	 * reads and HIDMaestro / switch2pro-telemetry describe. Offsets without the ID byte:
	 *   [0x2A] u32 timestamp in us, [0x30/0x32/0x34] accel x/y/z, [0x36/0x38/0x3A] gyro x/y/z,
	 *   int16 LE, axes x right, y front, z up; 4096 counts/g, 32767 = 34.8 rad/s (16.43/dps). */
	static constexpr uint8_t U_OFF_TIMESTAMP = 0x2A;
	static constexpr uint8_t U_OFF_ACCEL = 0x30;
	static constexpr uint8_t U_OFF_GYRO = 0x36;
	void write_unified(uint8_t* report, uint32_t timestamp_us, const int16_t accel1[3], const int16_t gyro1[3]);

	class Encoder
	{
	public:
		/* Advance to now_us with the given sample and write the motion block into the report.
		 * Leaves the report untouched if less than one 800 Hz tick has passed. */
		void write(uint8_t* report, uint32_t now_us, const int16_t accel1[3], const int16_t gyro1[3]);
		/* Mark the report as having no motion and restart from a level orientation. */
		void clear(uint8_t* report);

	private:
		float q_[4] = { 1.0f, 0.0f, 0.0f, 0.0f };  // SDL quat_data order
		uint32_t ticks_ = 0;
		uint32_t last_us_ = 0;
		uint32_t tick_frac_ = 0;  // remainder of elapsed_us * 800, in 1/1e6 ticks
		bool started_ = false;
	};
}

#endif // _SWITCH2_IMU_H_
