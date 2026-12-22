#include <cmath>
#include <cstring>

#include "USBDevice/DeviceDriver/Switch2/Switch2Imu.h"

namespace
{
	constexpr float kPi = 3.14159265358979f;
	// Switch 1 gyro counts -> rad/s: counts * 936 / 13371 deg/s.
	constexpr float kRadPerCount = (936.0f / 13371.0f) * (kPi / 180.0f);
	constexpr uint32_t kQuatMax = 0x1FFFFFF;  // 25 bits

	/* SDL's quat_swiz: for index i, the largest component sits at [i][0], the three packed
	 * ones at [i][1..3]. */
	constexpr int kSwiz[4][4] = {
		{ 1, 2, 3, 0 },
		{ 2, 3, 0, 1 },
		{ 3, 0, 1, 2 },
		{ 0, 1, 2, 3 },
	};

	void set_bits(uint8_t* stream, uint32_t bit, uint32_t value, uint32_t count)
	{
		for (uint32_t i = 0; i < count; ++i, ++bit)
		{
			const uint8_t mask = static_cast<uint8_t>(1u << (bit % 8));
			if (value & (1u << i))
				stream[bit / 8] |= mask;
			else
				stream[bit / 8] &= static_cast<uint8_t>(~mask);
		}
	}

	void put32(uint8_t* p, int32_t v)
	{
		const uint32_t u = static_cast<uint32_t>(v);
		p[0] = static_cast<uint8_t>(u);
		p[1] = static_cast<uint8_t>(u >> 8);
		p[2] = static_cast<uint8_t>(u >> 16);
		p[3] = static_cast<uint8_t>(u >> 24);
	}

	// Hamilton product out = a * b, quaternions as (w, x, y, z).
	void quat_mul(const float a[4], const float b[4], float out[4])
	{
		out[0] = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
		out[1] = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
		out[2] = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
		out[3] = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
	}
}

void switch2_imu::write_unified(uint8_t* report, uint32_t timestamp_us, const int16_t accel1[3], const int16_t gyro1[3])
{
	const auto put16 = [](uint8_t* p, int32_t v) {
		if (v > 32767) v = 32767;
		if (v < -32768) v = -32768;
		p[0] = static_cast<uint8_t>(v);
		p[1] = static_cast<uint8_t>(static_cast<uint32_t>(v) >> 8);
	};
	// Switch 1 counts/dps 13371/936 -> 32767/(34.8 rad/s) = 16.43 counts/dps: x 1.1504.
	const auto g = [](int16_t v) { return static_cast<int32_t>(std::lround(v * 1.1504f * GYRO_GAIN)); };
	const uint32_t ts = timestamp_us ? timestamp_us : 1;  // 0 means "no sample" to SDL
	put32(&report[U_OFF_TIMESTAMP], static_cast<int32_t>(ts));
	// (front, left, up) -> (right, front, up)
	put16(&report[U_OFF_ACCEL + 0], -static_cast<int32_t>(accel1[1]));
	put16(&report[U_OFF_ACCEL + 2], accel1[0]);
	put16(&report[U_OFF_ACCEL + 4], accel1[2]);
	put16(&report[U_OFF_GYRO + 0], -g(gyro1[1]));
	put16(&report[U_OFF_GYRO + 2], g(gyro1[0]));
	put16(&report[U_OFF_GYRO + 4], g(gyro1[2]));
}

void switch2_imu::Encoder::clear(uint8_t* report)
{
	report[OFF_FORMAT] = 0;
	std::memset(&report[OFF_DATA], 0, 29);
	q_[0] = 1.0f;
	q_[1] = q_[2] = q_[3] = 0.0f;
	started_ = false;
}

void switch2_imu::Encoder::write(uint8_t* report, uint32_t now_us, const int16_t accel1[3], const int16_t gyro1[3])
{
	uint32_t delta = 1;
	if (!started_)
	{
		started_ = true;
		last_us_ = now_us;
		tick_frac_ = 0;
	}
	else
	{
		const uint64_t scaled = static_cast<uint64_t>(now_us - last_us_) * TICK_HZ + tick_frac_;
		last_us_ = now_us;
		delta = static_cast<uint32_t>(scaled / 1000000u);
		tick_frac_ = static_cast<uint32_t>(scaled % 1000000u);
		if (delta == 0)
			return;  // keep the previous block: a zero delta would mean infinite rotation speed
		if (delta > 0xFFF)
			delta = 0xFFF;

		/* Switch 1 (front, left, up) -> SDL (right, up, toward player) rates in rad/s. */
		const float wx = -gyro1[1] * kRadPerCount * GYRO_GAIN;
		const float wy =  gyro1[2] * kRadPerCount * GYRO_GAIN;
		const float wz = -gyro1[0] * kRadPerCount * GYRO_GAIN;
		/* SDL reads the rotation diff = q_new * conj(q_old) as gyro x = 2*d3, y = -2*d1,
		 * z = 2*d2 (per tick time), so the step quaternion's vector part is (-wy, wz, wx). */
		const float dt = static_cast<float>(delta) / TICK_HZ;
		const float v[3] = { -wy * dt, wz * dt, wx * dt };
		const float angle = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
		if (angle > 1e-9f)
		{
			const float s = std::sin(angle * 0.5f) / angle;
			const float step[4] = { std::cos(angle * 0.5f), v[0] * s, v[1] * s, v[2] * s };
			float next[4];
			quat_mul(step, q_, next);
			const float n = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2] + next[3] * next[3]);
			for (int i = 0; i < 4; ++i)
				q_[i] = next[i] / n;
		}
	}
	ticks_ += delta;

	uint8_t* md = &report[OFF_DATA];
	std::memset(md, 0, 28);
	report[OFF_FORMAT] = FORMAT_QUAT;

	const uint32_t sample = ticks_ & 0xFFF;
	md[0] = static_cast<uint8_t>(sample);
	md[1] = static_cast<uint8_t>(((sample >> 8) & 0x0F) | ((delta & 0x0F) << 4));
	md[2] = static_cast<uint8_t>(delta >> 4);
	md[3] = MD3_REAL;
	md[28] = MD28_REAL;

	int largest = 0;
	for (int i = 1; i < 4; ++i)
		if (std::fabs(q_[i]) > std::fabs(q_[largest]))
			largest = i;
	int index = 0;
	while (kSwiz[index][0] != largest)
		++index;
	uint8_t* stream = &md[4];
	set_bits(stream, 0, static_cast<uint32_t>(index), 2);
	static constexpr uint32_t kCompBit[3] = { 9, 40, 71 };
	for (int k = 0; k < 3; ++k)
	{
		float r = q_[kSwiz[index][k + 1]] / q_[largest];
		if (r > 1.0f) r = 1.0f;
		if (r < -1.0f) r = -1.0f;
		const uint32_t packed = static_cast<uint32_t>(std::lround((r + 1.0f) * 0.5f * static_cast<float>(kQuatMax)));
		set_bits(stream, kCompBit[k], packed > kQuatMax ? kQuatMax : packed, 25);
	}

	/* accel (right, front, up) from Switch 1 (front, left, up); 4096/g -> 2^28/g. */
	put32(&md[0x10], -static_cast<int32_t>(accel1[1]) * 65536);
	put32(&md[0x14],  static_cast<int32_t>(accel1[0]) * 65536);
	put32(&md[0x18],  static_cast<int32_t>(accel1[2]) * 65536);
}

#if defined(SWITCH2_IMU_SELFTEST)
/* Host check: c++ -std=c++17 -DSWITCH2_IMU_SELFTEST -I<src> Switch2Imu.cpp && ./a.out
 * Decodes the output with SDL's report 0x09 motion decoder (SDL_hidapi_switch2.c, zlib license,
 * Copyright (C) 1997-2026 Sam Lantinga), so axes, signs and rates are checked against a real
 * consumer of the format rather than against this encoder's own assumptions. */
#include <cassert>
#include <cstdio>

namespace
{
	struct SdlDecoder
	{
		float last_quat[4] = { 0, 0, 0, 0 };
		float gyro[3] = {};
		float accel[3] = {};

		void decode(const uint8_t* report_no_id)
		{
			const uint8_t* data = report_no_id - 1;  // SDL indexes with the report ID at data[0]
			const int motion_start = 15;
			assert(data[motion_start] == 30);
			const uint8_t* motion_data = &data[motion_start + 1];
			const float accel_scale = (float)(9.80665 * 8. / 2147483647);
			const int quat_swiz[4][4] = { {1, 2, 3, 0}, {2, 3, 0, 1}, {3, 0, 1, 2}, {0, 1, 2, 3} };
			float quat_data[4], diff_quat[4];

			const int delta = (motion_data[1] >> 4) | (motion_data[2] << 4);
			accel[0] = (int32_t)(motion_data[0x10] | (motion_data[0x11] << 8) | (motion_data[0x12] << 16) | ((uint32_t)motion_data[0x13] << 24)) * accel_scale;
			accel[1] = (int32_t)(motion_data[0x18] | (motion_data[0x19] << 8) | (motion_data[0x1a] << 16) | ((uint32_t)motion_data[0x1b] << 24)) * accel_scale;
			accel[2] = (int32_t)(motion_data[0x14] | (motion_data[0x15] << 8) | (motion_data[0x16] << 16) | ((uint32_t)motion_data[0x17] << 24)) * -accel_scale;

			const int quat_index = motion_data[4] & 3;
			quat_data[quat_swiz[quat_index][0]] = (float)0x1FFFFFF;
			quat_data[quat_swiz[quat_index][1]] = (int32_t)((motion_data[5] >> 1) | motion_data[6] << 7 | motion_data[7] << 15 | ((motion_data[8] & 0x3) << 23));
			quat_data[quat_swiz[quat_index][2]] = (int32_t)(motion_data[9] | motion_data[10] << 8 | motion_data[11] << 16 | ((motion_data[12] & 0x1) << 24));
			quat_data[quat_swiz[quat_index][3]] = (int32_t)((motion_data[12] >> 7) | motion_data[13] << 1 | motion_data[14] << 9 | motion_data[15] << 17);
			for (int i = 0; i < 4; ++i)
				quat_data[i] = quat_data[i] / (float)0x1FFFFFF * 2 - 1;
			if (quat_data[0] < 0)
				for (int i = 0; i < 4; ++i)
					quat_data[i] = -quat_data[i];
			const float norm = std::sqrt(quat_data[0] * quat_data[0] + quat_data[1] * quat_data[1] + quat_data[2] * quat_data[2] + quat_data[3] * quat_data[3]);
			for (int i = 0; i < 4; ++i)
				quat_data[i] /= norm;

			diff_quat[0] = +quat_data[0] * last_quat[0] + quat_data[1] * last_quat[1] + quat_data[2] * last_quat[2] + quat_data[3] * last_quat[3];
			diff_quat[1] = +quat_data[1] * last_quat[0] - quat_data[0] * last_quat[1] - quat_data[2] * last_quat[3] + quat_data[3] * last_quat[2];
			diff_quat[2] = -quat_data[0] * last_quat[2] + quat_data[1] * last_quat[3] + quat_data[2] * last_quat[0] - quat_data[3] * last_quat[1];
			diff_quat[3] = -quat_data[0] * last_quat[3] - quat_data[1] * last_quat[2] + quat_data[2] * last_quat[1] + quat_data[3] * last_quat[0];

			gyro[0] = std::atan2(2 * (diff_quat[0] * diff_quat[3] + diff_quat[1] * diff_quat[2]), 1 - 2 * (diff_quat[2] * diff_quat[2] + diff_quat[3] * diff_quat[3]));
			gyro[1] = -std::atan2(2 * (diff_quat[0] * diff_quat[1] + diff_quat[2] * diff_quat[3]), 1 - 2 * (diff_quat[1] * diff_quat[1] + diff_quat[2] * diff_quat[2]));
			gyro[2] = std::asin(2 * (diff_quat[0] * diff_quat[2] - diff_quat[1] * diff_quat[3]));
			for (int i = 0; i < 3; ++i)
				gyro[i] *= static_cast<float>(switch2_imu::TICK_HZ) / delta;  // SDL hardcodes 800
			std::memcpy(last_quat, quat_data, sizeof(last_quat));
		}
	};

	bool near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

	/* Spin at a constant Switch 1 gyro sample for `steps` reports 5 ms apart and check every
	 * decoded rate (after the first) against the expected SDL-frame rate in rad/s. */
	void spin(const int16_t gyro1[3], const float expect[3], int steps)
	{
		switch2_imu::Encoder enc;
		SdlDecoder sdl;
		uint8_t report[63] = {};
		const int16_t accel1[3] = { 0, 0, 4096 };
		uint32_t t = 1000000;
		for (int i = 0; i < steps; ++i, t += 5000)
		{
			enc.write(report, t, accel1, gyro1);
			sdl.decode(report);
			if (i == 0)
				continue;
			for (int a = 0; a < 3; ++a)
			{
				if (!near(sdl.gyro[a], expect[a], 0.03f))
				{
					std::printf("step %d axis %d: got %f want %f\n", i, a, sdl.gyro[a], expect[a]);
					assert(false);
				}
			}
		}
	}
}

int main()
{
	const float r100 = 100.0f * kPi / 180.0f;  // 100 deg/s in rad/s
	const int16_t c100 = 1428;                  // 100 deg/s in Switch 1 counts

	// Switch 1 z (up) -> SDL y (up); x (front) -> -SDL z; y (left) -> -SDL x.
	{ const int16_t g[3] = { 0, 0, c100 };  const float e[3] = { 0, r100, 0 };  spin(g, e, 40); }
	{ const int16_t g[3] = { c100, 0, 0 };  const float e[3] = { 0, 0, -r100 }; spin(g, e, 40); }
	{ const int16_t g[3] = { 0, c100, 0 };  const float e[3] = { -r100, 0, 0 }; spin(g, e, 40); }
	{ const int16_t g[3] = { 0, -c100, 0 }; const float e[3] = { r100, 0, 0 };  spin(g, e, 40); }

	// Fast yaw for 3 s (several full turns): the packed component index must follow the largest
	// quaternion component all the way round. 400 deg/s = 5712 counts.
	{ const int16_t g[3] = { 0, 0, 5712 }; const float e[3] = { 0, 4 * r100, 0 }; spin(g, e, 600); }

	// Accel: face up reads +1 g on SDL y; nose down (+x1) reads on SDL -z; left (+y1) on SDL -x.
	{
		switch2_imu::Encoder enc;
		SdlDecoder sdl;
		uint8_t report[63] = {};
		const int16_t still[3] = { 0, 0, 0 };
		const int16_t a[3] = { 1024, 2048, 4096 };  // 0.25 g front, 0.5 g left, 1 g up
		enc.write(report, 0, a, still);
		sdl.decode(report);
		assert(near(sdl.accel[0], -0.5f * 9.80665f, 0.01f));
		assert(near(sdl.accel[1], 9.80665f, 0.01f));
		assert(near(sdl.accel[2], -0.25f * 9.80665f, 0.01f));

		// Less than one 800 Hz tick later: report left as is.
		uint8_t before[63];
		std::memcpy(before, report, sizeof(report));
		enc.write(report, 1000, a, still);
		assert(std::memcmp(before, report, sizeof(report)) == 0);

		enc.clear(report);
		assert(report[switch2_imu::OFF_FORMAT] == 0);
	}

	// Report 0x05, decoded as SDL does (data includes the ID; gyro_coeff 34.8 for us timestamps).
	{
		uint8_t data[64] = { 0x05 };
		const int16_t a1[3] = { 1024, 2048, 4096 };   // 0.25 g front, 0.5 g left, 1 g up
		const int16_t g1[3] = { 0, 0, 1428 };          // 100 deg/s yaw left (CCW from above)
		switch2_imu::write_unified(&data[1], 5000, a1, g1);
		const float as = 9.80665f * 8.f / 32767;
		const auto s16 = [&](int i) { return static_cast<int16_t>(data[i] | (data[i + 1] << 8)); };
		assert(near(s16(0x31) * as, -0.5f * 9.80665f, 0.01f));  // SDL x right
		assert(near(s16(0x35) * as, 9.80665f, 0.01f));          // SDL y up
		assert(near(s16(0x33) * -as, -0.25f * 9.80665f, 0.01f)); // SDL z toward player
		assert(near(s16(0x3b) * 34.8f / 32767, r100, 0.01f));   // SDL gyro y (yaw)
		assert(s16(0x37) == 0 && s16(0x39) == 0);
		assert((data[0x2b] | (data[0x2c] << 8)) == 5000);
	}

	std::puts("switch2 imu ok");
	return 0;
}
#endif
