#ifndef _SWITCH2_DEVICE_H_
#define _SWITCH2_DEVICE_H_

#include <cstdint>
#include <array>

#include "USBDevice/DeviceDriver/DeviceDriver.h"
#include "USBDevice/DeviceDriver/Switch2/Switch2Imu.h"
#include "Descriptors/Switch2Pro.h"

/**
 * Switch 2 Pro Controller (057E:2069) USB emulation for the Switch 2 console.
 * Port of GP2040-CE's Switch2ProDriver (MIT). The console talks to the pad over the vendor
 * bulk channel (interface 1); input goes out as HID report 0x09 on interface 0.
 *
 * C button: Gamepad::BUTTON_C from any profile remap, or Back + R3 (both consumed).
 * Rumble: HID output report 0x02 is decoded (Switch2Rumble) into PadOut rumble_l / rumble_r.
 * Motion: any source switch_imu supports (DualSense, DS4, Switch Pro). Raw accel/gyro in report
 * 0x05 when the console selects it (command 03/0A), else a quaternion in report 0x09
 * (Switch2Imu). Reports are then sent every USB frame instead of on change.
 */
class Switch2Device : public DeviceDriver
{
public:
    void initialize() override;
    void process(const uint8_t idx, Gamepad& gamepad) override;
    uint16_t get_report_cb(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t* buffer, uint16_t reqlen) override;
    void set_report_cb(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t const* buffer, uint16_t bufsize) override;
    bool vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request) override;
    const uint16_t* get_descriptor_string_cb(uint8_t index, uint16_t langid) override;
    const uint8_t* get_descriptor_device_cb() override;
    const uint8_t* get_hid_descriptor_report_cb(uint8_t itf) override;
    const uint8_t* get_descriptor_configuration_cb(uint8_t index) override;
    const uint8_t* get_descriptor_device_qualifier_cb() override;

    /** Back + R3 → C (Back + Start is taken: held 2.5 s it cycles the input source). */
    static constexpr uint16_t C_COMBO = Gamepad::BUTTON_BACK | Gamepad::BUTTON_R3;

private:
    std::array<uint8_t, Switch2Pro::INPUT_REPORT_LEN> report_{};
    std::array<uint8_t, 12> last_sent_{};
    uint32_t last_sent_ms_ = 0;
    uint8_t counter_ = 0;
    uint8_t last_report_id_ = 0;
    switch2_imu::Encoder imu_;

    // Latest rumble from the console (set_report_cb), applied to the pad in process().
    uint8_t rumble_l_ = 0;
    uint8_t rumble_r_ = 0;
    bool rumble_dirty_ = false;
    uint32_t last_rumble_ms_ = 0;
};

#endif // _SWITCH2_DEVICE_H_
