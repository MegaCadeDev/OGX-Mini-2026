#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <pico/mutex.h>
#include <pico/cyw43_arch.h>
#include <pico/time.h>
#include <hardware/watchdog.h>

#include <btstack.h>
#include "ble/gatt-service/hids_host.h"
#include "btstack_run_loop.h"
#include "gap.h"
#include "uni.h"
#include "bt/uni_bt.h"
#include "bt/uni_bt_bredr.h"
#include "bt/uni_bt_le.h"
#include "uni_hid_device.h"

#include "sdkconfig.h"

#if defined(CONFIG_TARGET_PICO_W) && defined(CONFIG_EN_USB_HOST)
/** Core0 USB mux reads this while Core1 BT stack updates connections — mirror bt_devices_[].connected. */
static std::atomic<bool> s_bt_any_connected_cached{false};
#endif

#include "Bluepad32/Bluepad32.h"
#include "Bluepad32/ClassicPairingDebug.h"
#include "Board/board_api.h"
#include "Board/ogxm_log.h"
#include "Bluepad32/JoyConSettings.h"
#include "Bluepad32/RumbleTiming.h"
#include "Bluepad32/ScanPolicy.h"
#include "Diagnostics/Diagnostics.h"
#include "uni_diag_hooks.h"
#include "Input/InputSlot.h"
#include "USBHost/HostDriver/FlydigiApex4Wukong/FlydigiApex4WukongBtProbe.h"
#include "USBHost/HostDriver/FlydigiApex4Wukong/FlydigiApex4WukongBt.h"
#include "USBHost/HostDriver/GameSirCyclone2/Cyclone2BtProbe.h"
#include "parser/uni_hid_parser_ds5.h"
#include "controller/uni_controller.h"
#include "parser/uni_hid_parser_wii.h"
#include "Gamepad/MotionImu.h"
#include "USBDevice/DeviceDriver/MotionOutputActive.h"
#include "USBDevice/DeviceDriver/Steam/SteamActive.h"
#include "USBDevice/DeviceDriver/Steam/SteamBtReport.h"
#include "USBDevice/DeviceDriver/Steam/SteamPassthrough.h"
#include "USBDevice/DeviceDriver/Steam/SteamTouchpad.h"

#ifndef CONFIG_BLUEPAD32_PLATFORM_CUSTOM
    #error "Pico W must use BLUEPAD32_PLATFORM_CUSTOM"
#endif

static_assert((CONFIG_BLUEPAD32_MAX_DEVICES >= MAX_GAMEPADS),
              "Bluepad32 must allow at least as many BT devices as USB gamepad slots");

namespace bluepad32 {

#if defined(CONFIG_OGXM_DEBUG)
static void log_ogx_slots(const char* tag) {
    printf("\n%s\n", tag ? tag : "[INPUT SLOTS]");
    for (uint8_t i = 0; i < MAX_GAMEPADS; ++i) {
        const InputSlot::State st = InputSlot::get(i);
        if (st.transport == InputTransport::USB) {
            printf("INPUT SLOT %u\ntransport=USB\ndriver=%s\naddr=%u\ninstance=%u\n",
                   static_cast<unsigned>(i), InputSlot::driver_name(st.physical_driver),
                   static_cast<unsigned>(st.usb_addr), static_cast<unsigned>(st.usb_instance));
        } else {
            printf("INPUT SLOT %u\ntransport=%s\n", static_cast<unsigned>(i),
                   InputSlot::transport_name(st.transport));
        }
    }
}
#endif

/** Prefer a free OGX pad; never reuse a USB-owned pad for Bluetooth output. */
static int resolve_bt_output_pad_idx(int preferred_idx) {
    if (preferred_idx >= 0 && preferred_idx < static_cast<int>(MAX_GAMEPADS) &&
        !InputSlot::usb_owns(static_cast<uint8_t>(preferred_idx))) {
        return preferred_idx;
    }
    for (uint8_t i = 0; i < MAX_GAMEPADS; ++i) {
        if (!InputSlot::usb_owns(i)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

static bool bp32_is_switch_joycon(const uni_hid_device_t* d) {
    return d != nullptr && (d->controller_type == CONTROLLER_TYPE_SwitchJoyConLeft ||
                            d->controller_type == CONTROLLER_TYPE_SwitchJoyConRight);
}

static bool bp32_is_joycon_pair_secondary(const uni_hid_device_t* d) {
    if (uni_hid_parser_switch2_is_ble_device(d))
        return uni_hid_parser_switch2_is_joycon_pair_secondary(d);
    if (bp32_is_switch_joycon(d))
        return uni_hid_parser_switch_is_joycon_pair_secondary(d);
    return false;
}

static int bp32_get_gamepad_output_idx(uni_hid_device_t* d) {
    if (uni_hid_parser_switch2_is_ble_device(d))
        return uni_hid_parser_switch2_get_gamepad_output_idx(d);
    if (bp32_is_switch_joycon(d))
        return uni_hid_parser_switch_get_gamepad_output_idx(d);
    return uni_hid_device_get_idx_for_instance(d);
}

static int bp32_get_pair_partner_idx(uni_hid_device_t* d) {
    if (uni_hid_parser_switch2_is_ble_device(d))
        return uni_hid_parser_switch2_get_pair_partner_idx(d);
    if (bp32_is_switch_joycon(d))
        return uni_hid_parser_switch_get_pair_partner_idx(d);
    return -1;
}

static void bp32_disconnect_controller_and_joycon_partner(uni_hid_device_t* d) {
    if (!d)
        return;
    const int partner_idx = bp32_get_pair_partner_idx(d);
    if (partner_idx >= 0 && partner_idx < CONFIG_BLUEPAD32_MAX_DEVICES) {
        uni_hid_device_t* partner = uni_hid_device_get_instance_for_idx(partner_idx);
        if (partner && partner != d) {
            printf("[BP32] Disconnect combo: also disconnecting Joy-Con partner slot %d\n", partner_idx);
            uni_hid_device_disconnect(partner);
        }
    }
    uni_hid_device_disconnect(d);
}

/* The disconnect combo is detected while parsing the pad's own input report. Disconnecting it
 * (and its Joy-Con partner) right there tore the pair down under the parser's feet and hung the
 * BT core. Defer the disconnect to a run-loop timer instead. */
static btstack_timer_source_t s_disconnect_combo_timer;
static int s_disconnect_combo_idx = -1;

/* After the disconnect combo the adapter stopped accepting controller-initiated reconnections
 * (no HCI connection request ever arrived), while a fresh boot always accepts them. So reboot
 * (same output mode) for a clean radio. The reboot is armed on the hardware watchdog *before*
 * touching the pads: a run-loop timer never fired when the BT core hung while the pads were
 * going away. Nothing feeds the watchdog, so it always resets. */
static constexpr uint32_t DISCONNECT_COMBO_REBOOT_DELAY_MS = 1500;
/* Safety net for the reboot after the last ready pad disconnects (normally 500 ms). */
static constexpr uint32_t DISCONNECT_REBOOT_WATCHDOG_MS = 3000;

static void disconnect_combo_timer_cb(btstack_timer_source_t* ts)
{
    (void)ts;
    const int idx = s_disconnect_combo_idx;
    s_disconnect_combo_idx = -1;
    if (idx < 0 || idx >= CONFIG_BLUEPAD32_MAX_DEVICES)
        return;
    uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(idx);
    if (!d || d->conn.handle == UNI_BT_CONN_HANDLE_INVALID)
        return;
    printf("[BP32] Disconnect combo: reboot in %lu ms for a clean reconnect\n",
           static_cast<unsigned long>(DISCONNECT_COMBO_REBOOT_DELAY_MS));
    watchdog_enable(DISCONNECT_COMBO_REBOOT_DELAY_MS, true);
    if (bp32_is_switch_joycon(d)) {
        /* gap_disconnect() does not complete on live Joy-Con links: ask them to sleep. */
        const int partner_idx = bp32_get_pair_partner_idx(d);
        if (partner_idx >= 0 && partner_idx < CONFIG_BLUEPAD32_MAX_DEVICES) {
            uni_hid_device_t* partner = uni_hid_device_get_instance_for_idx(partner_idx);
            if (partner && partner != d)
                uni_hid_parser_switch_request_sleep(partner);
        }
        uni_hid_parser_switch_request_sleep(d);
    } else {
        bp32_disconnect_controller_and_joycon_partner(d);
    }
}

static void schedule_disconnect_combo(int idx)
{
    if (s_disconnect_combo_idx >= 0)
        return;  // already pending
    s_disconnect_combo_idx = idx;
    s_disconnect_combo_timer.process = disconnect_combo_timer_cb;
    s_disconnect_combo_timer.context = nullptr;
    btstack_run_loop_set_timer(&s_disconnect_combo_timer, 0);
    btstack_run_loop_add_timer(&s_disconnect_combo_timer);
}

static constexpr uint32_t FEEDBACK_TIME_MS = 250;
static_assert(FEEDBACK_TIME_MS == switch_rumble::kFeedbackPeriodMs, "keep Bluepad32/RumbleTiming.h in sync");
static constexpr uint32_t LED_CHECK_TIME_MS = 500;
static constexpr uint32_t LED_FAST_BLINK_MS = 250;   // full search for new controllers
static constexpr uint32_t LED_SLOW_BLINK_MS = 1000;  // reduced search

/* Search for new controllers while others are connected (Bluepad32/ScanPolicy.h). */
static void apply_scan_policy(int exclude_idx, bool force = false);
static bool scan_reduced();
/** Idle pairing health check — restarts BR/LE scan if they died during long USB suspend (e.g. 360 standby). */
static constexpr uint32_t PAIRING_WATCHDOG_MS = 45000;
/** If no HID input report reaches us for this long while "connected", the BT link is zombie
 *  (L2CAP stops delivering; OG Xbox then holds last USB report). Force disconnect so user can reconnect. */
static constexpr uint32_t BT_INPUT_STALL_DISCONNECT_MS = 8000;
/** BLE Xbox: host→pad output while idle (no rumble) or controller sleeps link ~1 min */
static constexpr uint32_t XBOX_BLE_KEEPALIVE_MS = 12000;
/** Switch 2 Pro BLE drops link (HCI 0x08) without periodic vibration writes. */
static constexpr uint32_t SW2_BLE_KEEPALIVE_MS = 8;

/** One-second rumble when a pad becomes ready so the user knows it is connected. */
static constexpr uint16_t CONNECT_RUMBLE_DURATION_MS = 1000;
static constexpr uint8_t CONNECT_RUMBLE_WEAK = 160;
static constexpr uint8_t CONNECT_RUMBLE_STRONG = 160;
/** DS4: defer FF slightly — early output reports can destabilize the link (see s_ps4_rumble_ok_ms). */
static constexpr uint16_t CONNECT_RUMBLE_DELAY_PS4_MS = 1200;
static constexpr uint16_t CONNECT_RUMBLE_DELAY_DEFAULT_MS = 300;

static uint32_t s_last_bt_input_ms[CONFIG_BLUEPAD32_MAX_DEVICES]{};
static uint32_t s_xbox_ble_ka_last_ms[CONFIG_BLUEPAD32_MAX_DEVICES]{};
struct XboxInputRecovery {
    uint32_t ready_ms;
    unsigned attempts;
    bool saw_report;
    bool done;
};
static XboxInputRecovery xbox_input[CONFIG_BLUEPAD32_MAX_DEVICES]{};
static uint32_t s_sw2_ble_ka_last_ms[CONFIG_BLUEPAD32_MAX_DEVICES]{};
/** Ignore Start+Select disconnect combo for this long after connect (DS4 can glitch both on first reports). */
/* The per-pad state arrays below are indexed both by OGX pad and by Bluetooth slot
 * (disconnect callback, feedback loop). Sized MAX_GAMEPADS (1 on single-player builds), a pad in
 * slot 1 (e.g. the right Joy-Con of a pair, on every disconnect) wrote past them into other
 * variables. Size them for every Bluetooth slot (CONFIG_BLUEPAD32_MAX_DEVICES >= MAX_GAMEPADS). */
static uint32_t s_bt_disconnect_combo_grace_until_ms[CONFIG_BLUEPAD32_MAX_DEVICES]{};
/** DS4 BT: delay rumble output (host can request rumble immediately; early FF reports can drop link). */
static uint32_t s_ps4_rumble_ok_ms[CONFIG_BLUEPAD32_MAX_DEVICES]{};

struct BTDevice {
    bool connected{false};
    Gamepad* gamepad{nullptr};
};

BTDevice bt_devices_[CONFIG_BLUEPAD32_MAX_DEVICES];
/* The reboot after the last controller disconnects stores the diagnostics session summary first
 * (Diagnostics/Diagnostics.h). Flash is written from Core0 (the USB loop), which BT cannot park,
 * so the BT core asks and Core0 stores and reboots; the watchdog armed for that reboot still
 * fires if Core0 does not. */
static std::atomic<bool> s_store_session_and_reboot{false};

btstack_timer_source_t feedback_timer_;
btstack_timer_source_t led_timer_;
bool led_timer_set_{false};
bool feedback_timer_set_{false};

/** Core0 USB mux may run before Core1 finishes uni_init(); BTstack asserts if
 *  execute_on_main_thread is used with the_run_loop == NULL (boot loop with pad plugged). */
static std::atomic<bool> s_btstack_run_loop_ready{false};
/** Wired USB asked to silence BT before the stack was up — apply after init. */
static std::atomic<bool> s_bt_quiet_for_usb_pending{false};

static constexpr uint32_t GPIO_PROCESS_INTERVAL_MS = 4;
static btstack_timer_source_t gpio_process_timer_;
static void (*gpio_process_cb_)(void*) = nullptr;
static void* gpio_process_ctx_ = nullptr;

static void (*s_pico_w_pio_usb_mux_tick)(void) = nullptr;
static btstack_timer_source_t s_pico_w_usb_mux_timer_;
static btstack_context_callback_registration_t s_pico_w_usb_mux_main_reg;

// Timer callbacks must not call sleep_* (Pico panics). TinyUSB host enumeration does; run mux on main thread.
static void pico_w_usb_mux_run_on_main(void* ctx) {
    (void)ctx;
    if (s_pico_w_pio_usb_mux_tick != nullptr) {
        s_pico_w_pio_usb_mux_tick();
    }
}

static void pico_w_usb_mux_timer_cb(btstack_timer_source_t* ts) {
    s_pico_w_usb_mux_main_reg.callback = pico_w_usb_mux_run_on_main;
    s_pico_w_usb_mux_main_reg.context = nullptr;
    btstack_run_loop_execute_on_main_thread(&s_pico_w_usb_mux_main_reg);
    btstack_run_loop_set_timer(ts, 1);
    btstack_run_loop_add_timer(ts);
}

static void gpio_process_timer_cb(btstack_timer_source_t* ts) {
    if (gpio_process_cb_ != nullptr && gpio_process_ctx_ != nullptr) {
        gpio_process_cb_(gpio_process_ctx_);
    }
    btstack_run_loop_set_timer(ts, GPIO_PROCESS_INTERVAL_MS);
    btstack_run_loop_add_timer(ts);
}

// PS5: touchpad click toggles adaptive triggers (per-controller state)
static bool adaptive_trigger_enabled_[CONFIG_BLUEPAD32_MAX_DEVICES]{false};
static bool prev_touchpad_clicked_[CONFIG_BLUEPAD32_MAX_DEVICES]{false};
// Defer sending adaptive trigger effect out of BT callback to avoid l2cap_send in callback (reduces input lag)
static bool pending_adaptive_trigger_send_[CONFIG_BLUEPAD32_MAX_DEVICES]{false};
/* Regression guard: keep the arrays above sized per Bluetooth slot. */
template <typename T, size_t N>
constexpr size_t bt_slots_of(const T (&)[N]) { return N; }
static_assert(bt_slots_of(s_bt_disconnect_combo_grace_until_ms) >= CONFIG_BLUEPAD32_MAX_DEVICES, "sized per BT slot");
static_assert(bt_slots_of(s_ps4_rumble_ok_ms) >= CONFIG_BLUEPAD32_MAX_DEVICES, "sized per BT slot");
static_assert(bt_slots_of(adaptive_trigger_enabled_) >= CONFIG_BLUEPAD32_MAX_DEVICES, "sized per BT slot");
static_assert(bt_slots_of(prev_touchpad_clicked_) >= CONFIG_BLUEPAD32_MAX_DEVICES, "sized per BT slot");
static_assert(bt_slots_of(pending_adaptive_trigger_send_) >= CONFIG_BLUEPAD32_MAX_DEVICES, "sized per BT slot");

bool any_connected()
{
#if defined(CONFIG_TARGET_PICO_W) && defined(CONFIG_EN_USB_HOST)
    return s_bt_any_connected_cached.load(std::memory_order_acquire);
#else
    for (auto& device : bt_devices_)
    {
        if (device.connected)
        {
            return true;
        }
    }
    return false;
#endif
}

bool is_wii_controller_connected(uint8_t idx)
{
    if (idx >= MAX_GAMEPADS) {
        return false;
    }
    uni_hid_device_t* bp_device = uni_hid_device_get_instance_for_idx(idx);
    return (bp_device != nullptr && bp_device->controller_type == CONTROLLER_TYPE_WiiController);
}

bool any_wii_controller_connected()
{
    for (uint8_t i = 0; i < MAX_GAMEPADS; ++i)
    {
        if (bt_devices_[i].connected && is_wii_controller_connected(i))
        {
            return true;
        }
    }
    return false;
}

/** TV-style Wiimote (not Wii U Pro, Classic, or Balance Board). */
static bool ogxm_is_handheld_wiimote(const uni_hid_device_t* device)
{
    if (device == nullptr || device->controller_type != CONTROLLER_TYPE_WiiController) {
        return false;
    }
    switch (device->controller_subtype) {
        case CONTROLLER_SUBTYPE_WIIUPRO:
        case CONTROLLER_SUBTYPE_WII_CLASSIC:
        case CONTROLLER_SUBTYPE_WII_BALANCE_BOARD:
            return false;
        default:
            return true;
    }
}

//This solves a function pointer/crash issue with bluepad32
void set_rumble(uni_hid_device_t* bp_device, uint16_t length, uint8_t rumble_l, uint8_t rumble_r)
{
    /* The host's left motor (rumble_l) is the strong / low-frequency one and the right motor
     * (rumble_r) the weak one, while Bluepad32's *_play_dual_rumble() take (weak, strong). */
    const uint8_t weak = rumble_r;
    const uint8_t strong = rumble_l;
    switch (bp_device->controller_type)
    {
        case CONTROLLER_TYPE_XBoxOneController:
            uni_hid_parser_xboxone_play_dual_rumble(bp_device, 0, length + 10, weak, strong);
            break;
        case CONTROLLER_TYPE_AndroidController:
            if (bp_device->vendor_id == UNI_HID_PARSER_STADIA_VID && bp_device->product_id == UNI_HID_PARSER_STADIA_PID) 
            {
                uni_hid_parser_stadia_play_dual_rumble(bp_device, 0, length, weak, strong);
            }
            break;
        case CONTROLLER_TYPE_PSMoveController:
            uni_hid_parser_psmove_play_dual_rumble(bp_device, 0, length, weak, strong);
            break;
        case CONTROLLER_TYPE_PS3Controller:
            uni_hid_parser_ds3_play_dual_rumble(bp_device, 0, length, weak, strong);
            break;
        case CONTROLLER_TYPE_PS4Controller:
            uni_hid_parser_ds4_play_dual_rumble(bp_device, 0, length, weak, strong);
            break;
        case CONTROLLER_TYPE_PS5Controller:
            uni_hid_parser_ds5_play_dual_rumble(bp_device, 0, length, weak, strong);
            break;
        case CONTROLLER_TYPE_WiiController:
            uni_hid_parser_wii_play_dual_rumble(bp_device, 0, length, weak, strong);
            break;
        case CONTROLLER_TYPE_SwitchProController:
        case CONTROLLER_TYPE_SwitchJoyConRight:
        case CONTROLLER_TYPE_SwitchJoyConLeft:
            /* Outlive the feedback period so a long rumble isn't stopped and restarted on
             * every cycle (see Bluepad32/RumbleTiming.h). */
            (void)length;
            uni_hid_parser_switch_play_dual_rumble(bp_device, 0, switch_rumble::kRumbleDurationMs, weak, strong);
            break;
        case CONTROLLER_TYPE_Switch2ProController:
        case CONTROLLER_TYPE_Switch2JoyConRight:
        case CONTROLLER_TYPE_Switch2JoyConLeft:
            uni_hid_parser_switch2_play_dual_rumble(bp_device, 0, length, weak, strong);
            break;
        case CONTROLLER_TYPE_SteamControllerTriton:
            uni_hid_parser_steam_triton_play_dual_rumble(bp_device, 0, length, weak, strong);
            break;
        default:
            break;
    }
}

/* Last lightbar colour sent to each DS4 / DualSense. */
using Lightbar = Gamepad::Lightbar;
static Lightbar s_lightbar_applied[CONFIG_BLUEPAD32_MAX_DEVICES];

/* Send the host's lightbar colour (STEAM mode) to a DS4 / DualSense when it changes. Waits out
 * the DS4 post-connect window like rumble does. */
static void apply_host_lightbar(uni_hid_device_t* d, int bt_idx, const Lightbar& want, uint32_t now_ms)
{
    if (!want.valid || d->report_parser.set_lightbar_color == nullptr)
        return;
    if (d->controller_type != CONTROLLER_TYPE_PS4Controller &&
        d->controller_type != CONTROLLER_TYPE_PS5Controller)
        return;
    if (d->controller_type == CONTROLLER_TYPE_PS4Controller && now_ms < s_ps4_rumble_ok_ms[bt_idx])
        return;
    Lightbar& have = s_lightbar_applied[bt_idx];
    if (have.valid && have.r == want.r && have.g == want.g && have.b == want.b)
        return;
    d->report_parser.set_lightbar_color(d, want.r, want.g, want.b);
    have = want;
}

static void send_feedback_cb(btstack_timer_source *ts)
{
    uni_hid_device_t* bp_device = nullptr;
    const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    /* Rumble read once per gamepad per tick (both Joy-Cons of a pair share one). */
    Gamepad::PadOut pad_out[MAX_GAMEPADS];
    bool pad_out_read[MAX_GAMEPADS] = {};

    for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i)
    {
        if (!bt_devices_[i].connected ||
            !(bp_device = uni_hid_device_get_instance_for_idx(i)))
        {
            continue;
        }
        // The parser stops polling on the first report, even a single GET response.
        // Only retry startup if that snapshot never transitioned to live notifications.
        if (bp_device->controller_type == CONTROLLER_TYPE_XBoxOneController && bp_device->hids_cid) {
            auto& recovery = xbox_input[i];
            if (!recovery.done && recovery.saw_report && now_ms - recovery.ready_ms >= 10000) {
                if (hids_host_input_notified(bp_device->hids_cid, 1)) {
                    recovery.done = true;
                } else {
                    hids_host_send_get_report(bp_device->hids_cid, 1, HID_REPORT_TYPE_INPUT);
                    recovery.done = ++recovery.attempts >= 120;
                }
            }
        }
        /* BLE Xbox (Series) and Switch 2 BLE may not send reports every poll interval. */
        const bool skip_stall_disconnect =
            (bp_device->controller_type == CONTROLLER_TYPE_XBoxOneController && bp_device->hids_cid != 0) ||
            uni_hid_parser_switch2_is_ble_device(bp_device) ||
            uni_hid_parser_steam_triton_is_device(bp_device);
        /* Virtual slot (e.g. DS4's BT "mouse"): never gets gamepad HID → would always stall-disconnect
         * and drop the real controller. */
        if (uni_hid_device_is_virtual_device(bp_device))
            goto after_stall_check;
        if (uni_hid_parser_switch2_is_joycon_pair_secondary(bp_device))
            goto after_stall_check;
        if (bp32_is_joycon_pair_secondary(bp_device))
            goto after_stall_check;
        if (!skip_stall_disconnect)
        {
        const int stall_idx = bp32_get_gamepad_output_idx(bp_device);
        const unsigned stall_slot =
            (stall_idx >= 0 && stall_idx < static_cast<int>(MAX_GAMEPADS))
                ? static_cast<unsigned>(stall_idx)
                : static_cast<unsigned>(i);
        
        }
    after_stall_check:

        const int out_i = bp32_get_gamepad_output_idx(bp_device);
        const int gp_idx =
            (out_i >= 0 && out_i < static_cast<int>(MAX_GAMEPADS)) ? out_i : static_cast<int>(i);
        if (gp_idx < 0 || gp_idx >= static_cast<int>(MAX_GAMEPADS) || bt_devices_[gp_idx].gamepad == nullptr)
            continue;

        /* Peak since the last tick, so host pulses shorter than FEEDBACK_TIME_MS still play. */
        if (!pad_out_read[gp_idx])
        {
            pad_out[gp_idx] = bt_devices_[gp_idx].gamepad->take_pad_out_peak();
            pad_out_read[gp_idx] = true;
        }
        const Gamepad::PadOut gp_out = pad_out[gp_idx];
        if (bp_device->controller_type == CONTROLLER_TYPE_XBoxOneController && bp_device->hids_cid != 0 &&
            gp_out.rumble_l == 0 && gp_out.rumble_r == 0)
        {
            const uint32_t last_ka = s_xbox_ble_ka_last_ms[i];
            if (last_ka == 0u || (now_ms - last_ka) >= XBOX_BLE_KEEPALIVE_MS)
            {
                uni_hid_parser_xboxone_ble_keepalive(bp_device);
                s_xbox_ble_ka_last_ms[i] = now_ms;
            }
        }
        if (uni_hid_parser_switch2_is_ble_device(bp_device) && uni_hid_parser_switch2_is_ready(bp_device) &&
            !uni_hid_parser_switch2_is_joycon_pair_secondary(bp_device) &&
            !uni_hid_parser_switch2_keepalive_timer_active(bp_device) &&
            gp_out.rumble_l == 0 && gp_out.rumble_r == 0)
        {
            const uint32_t last_ka = s_sw2_ble_ka_last_ms[i];
            if (last_ka == 0u || (now_ms - last_ka) >= SW2_BLE_KEEPALIVE_MS)
            {
                uni_hid_parser_switch2_send_keepalive(bp_device);
                s_sw2_ble_ka_last_ms[i] = now_ms;
            }
        }
        if (gp_out.rumble_l > 0 || gp_out.rumble_r > 0)
        {
            if (bp_device->controller_type == CONTROLLER_TYPE_PS4Controller &&
                now_ms < s_ps4_rumble_ok_ms[i])
                ;
            else if (!bp32_is_joycon_pair_secondary(bp_device))
            {
                set_rumble(bp_device, static_cast<uint16_t>(FEEDBACK_TIME_MS), gp_out.rumble_l, gp_out.rumble_r);
                const int partner = bp32_get_pair_partner_idx(bp_device);
                if (partner >= 0 && partner < CONFIG_BLUEPAD32_MAX_DEVICES) {
                    uni_hid_device_t* pd = uni_hid_device_get_instance_for_idx(partner);
                    if (pd)
                        set_rumble(pd, static_cast<uint16_t>(FEEDBACK_TIME_MS), gp_out.rumble_l, gp_out.rumble_r);
                }
            }
        }
        apply_host_lightbar(bp_device, i, bt_devices_[gp_idx].gamepad->get_host_lightbar(), now_ms);
    }
    /* Diagnostics: rates roll over; whether new controllers are accepted. */
    diag::tick(now_ms);
    diag::searching(uni_bt_enable_new_connections_is_enabled());
    apply_scan_policy(-1);  // the slot-open time, and a Joy-Con pair completed after device_ready
    if (feedback_timer_set_)
	{
        btstack_run_loop_set_timer(ts, FEEDBACK_TIME_MS);
        btstack_run_loop_add_timer(ts);
	}
}

static void check_led_cb(btstack_timer_source *ts)
{
    static bool led_state = false;

    led_state = !led_state;

#if defined(CONFIG_TARGET_PICO_W) && defined(CONFIG_EN_USB_HOST)
    const bool wired_host_pad = board_api::usb::host_any_pad_mounted();
#else
    const bool wired_host_pad = false;
#endif
    /* The LED shows the search for new controllers (Bluepad32/ScanPolicy.h): fast blink = full
     * search, slow blink = reduced (a slot open for over a minute, e.g. a lone Joy-Con), solid =
     * no search (every slot in use, or a wired USB host controller active on the Pico W mux).
     * Written only when it changes: on a Pico W the LED is on the CYW43, each write is a bus
     * transfer. */
    static int s_led_shown = -1;
    const bool searching = !wired_host_pad && uni_bt_enable_new_connections_is_enabled();
    const int led = (searching ? led_state : true) ? 1 : 0;
    if (led != s_led_shown) {
        board_api::set_led(led != 0);
        s_led_shown = led;
    }

    btstack_run_loop_set_timer(ts, searching && scan_reduced() ? LED_SLOW_BLINK_MS : LED_FAST_BLINK_MS);
    btstack_run_loop_add_timer(ts);
}

//BT Driver

static void init(int argc, const char** arg_V) {
}

static void init_complete_cb(void) {
    // Keep Bluepad32 defaults (inquiry=3, max=5, min=4 in 1.28s units).
    // Shorter inquiry (2) breaks discovery for 8BitDo SN30 Pro / Pro 2 in D-input /
    // Android modes — see uni_bt_defines.h. (#86)
    uni_bt_set_gap_inquiry_length(UNI_BT_INQUIRY_LENGTH);
    uni_bt_set_gap_max_peridic_length(UNI_BT_MAX_PERIODIC_LENGTH);
    uni_bt_set_gap_min_peridic_length(UNI_BT_MIN_PERIODIC_LENGTH);

    uni_bt_enable_new_connections_unsafe(true);
    // uni_bt_del_keys_unsafe();  // use -DOGXM_BT_CLEAR_KEYS_ON_BOOT=1 or ogxm_bt_debug_clear_keys()
    uni_property_dump_all();
    ogxm_classic_pairing_debug_init();
    OGXM_LOG("BT: stack ready — BR/EDR inquiry + BLE scan (8BitDo: use Switch or Android mode)\n");
}

static uni_error_t device_discovered_cb(bd_addr_t addr, const char* name, uint16_t cod, uint8_t rssi) {
    uint8_t minor = cod & UNI_BT_COD_MINOR_MASK;

    if (!(minor & (UNI_BT_COD_MINOR_GAMEPAD |
                   UNI_BT_COD_MINOR_JOYSTICK |
                   UNI_BT_COD_MINOR_REMOTE_CONTROL))) {
        return UNI_ERROR_IGNORE_DEVICE;
    }

    /* Cyclone 2 green/"Game Pair Mode" is not a usable direct-BT XInput gamepad. */
    if (gamesir_cyclone2_bt_should_ignore_discovered(name)) {
        gamesir_cyclone2_bt_on_discovered(addr, name, cod, rssi);
        return UNI_ERROR_IGNORE_DEVICE;
    }

#if defined(CONFIG_OGXM_DEBUG)
    printf("\n[BT DEVICE FOUND]\naddr=%s\nname=%s\n", bd_addr_to_str(addr),
           name && name[0] ? name : "(none)");
    log_ogx_slots("BEFORE (discovery; BT idx != OGX slot)");
#endif
    (void)rssi;
    flydigi_apex4_bt_on_discovered(addr, name, cod, rssi);
    gamesir_cyclone2_bt_on_discovered(addr, name, cod, rssi);
    return UNI_ERROR_SUCCESS;
}

static void device_connected_cb(uni_hid_device_t* device) {
    if (device == nullptr) {
        return;
    }
    /* Safety net if name arrives only after ACL create. */
    if (gamesir_cyclone2_bt_reject_game_pair_mode_if_needed(device)) {
        return;
    }
    const int bt_idx = uni_hid_device_get_idx_for_instance(device);
#if defined(CONFIG_OGXM_DEBUG)
    printf("\n[BT DEVICE CREATE]\nbt_index=%d\nname=%s\n", bt_idx,
           device->name[0] ? device->name : "(none)");
    log_ogx_slots("BEFORE create/connect");
#endif
    flydigi_apex4_bt_on_connected(device);
    gamesir_cyclone2_bt_on_connected(device);
    if (uni_hid_parser_switch2_is_ble_device(device)) {
        OGXM_LOG("SW2: connected pid=0x%04x — waiting for encryption/GATT\n", device->product_id);
    }
#if defined(CONFIG_OGXM_DEBUG)
    log_ogx_slots("AFTER create/connect (USB slots must be unchanged)");
    if (bt_idx >= 0 && bt_idx < static_cast<int>(MAX_GAMEPADS) &&
        InputSlot::usb_owns(static_cast<uint8_t>(bt_idx))) {
        printf("[BT] NOTE: Bluepad idx=%d overlaps USB-owned OGX slot %d — "
               "will not write PadIn / reset that slot\n",
               bt_idx, bt_idx);
    }
#else
    (void)bt_idx;
#endif
}

/** CYW43: resume OGX BLE advertising when no Classic (BR/EDR) gamepad remains connected. */
static void ogxm_resume_ble_ads_if_no_acl_pad(int disconnected_idx) {
#if defined(CONFIG_TARGET_PICO_W)
    for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
        if (i == static_cast<unsigned>(disconnected_idx))
            continue;
        if (!bt_devices_[i].connected)
            continue;
        uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(static_cast<int>(i));
        if (!d || uni_bt_conn_get_state(&d->conn) != UNI_BT_CONN_STATE_DEVICE_READY)
            continue;
        if (gap_get_connection_type(d->conn.handle) == GAP_CONNECTION_ACL)
            return;
    }
    gap_advertisements_enable(1);
#endif
}

/** CYW43: any active BLE gamepad link (HOGP or Triton Valve GATT) needs scans off. */
static bool device_is_ble_hogp(const uni_hid_device_t* d) {
    if (d == nullptr)
        return false;
    if (d->hids_cid != 0 && d->hids_cid != 0xffff)
        return true;
    /* Triton skips HIDS — still needs quiet radio while LE link is up. */
    if (uni_hid_parser_steam_triton_is_device(d) && d->conn.handle != UNI_BT_CONN_HANDLE_INVALID &&
        gap_get_connection_type(d->conn.handle) == GAP_CONNECTION_LE)
        return true;
    return false;
}

/* Search for new controllers only as hard as the free slots need (Bluepad32/ScanPolicy.h). */
static scan_policy::Scan s_scan_state = scan_policy::Scan::Full;

static bool scan_reduced()
{
    return s_scan_state == scan_policy::Scan::Reduced;
}

/* Restart the periodic inquiry with new timing. gap_inquiry_stop() only asks the controller to
 * leave periodic inquiry; gap_inquiry_periodic_start() refuses (COMMAND_DISALLOWED) until that is
 * done, so the restart is retried from a timer until BTstack accepts it. */
static btstack_timer_source_t s_inquiry_restart_timer;
static uint8_t s_inquiry_restart_tries = 0;
static uint16_t s_inquiry_min = scan_policy::kFullMinPeriod, s_inquiry_max = scan_policy::kFullMaxPeriod;

static void inquiry_restart_cb(btstack_timer_source_t* ts)
{
    /* The search may have been turned off meanwhile (the other Joy-Con paired). */
    if (s_scan_state == scan_policy::Scan::Off || !uni_bt_enable_new_connections_is_enabled())
        return;
    const uint8_t status = gap_inquiry_periodic_start(scan_policy::kInquiryLength, s_inquiry_max, s_inquiry_min);
    if (status == ERROR_CODE_COMMAND_DISALLOWED && ++s_inquiry_restart_tries < 40) {
        btstack_run_loop_set_timer(ts, 50);
        btstack_run_loop_add_timer(ts);
    }
}

static void restart_inquiry(uint16_t min_period, uint16_t max_period)
{
    s_inquiry_min = min_period;
    s_inquiry_max = max_period;
    uni_bt_set_gap_min_peridic_length(min_period);  // later starts by Bluepad32 use it too
    uni_bt_set_gap_max_peridic_length(max_period);
    gap_inquiry_stop();
    btstack_run_loop_remove_timer(&s_inquiry_restart_timer);
    s_inquiry_restart_tries = 0;
    s_inquiry_restart_timer.process = inquiry_restart_cb;
    btstack_run_loop_set_timer(&s_inquiry_restart_timer, 20);
    btstack_run_loop_add_timer(&s_inquiry_restart_timer);
}

/* exclude_idx: a pad that is going away. force: apply again even if the state did not change
 * (on every pad change: the Joy-Con code turns the search back on by itself for a lone Joy-Con). */
static void apply_scan_policy(int exclude_idx, bool force)
{
#if defined(CONFIG_TARGET_PICO_W)
    bool used[MAX_GAMEPADS]{};
    int outputs = 0;
    bool classic = false, hogp = false;
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
        if (i == exclude_idx || !bt_devices_[i].connected)
            continue;
        uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(i);
        if (!d)
            continue;
        if (device_is_ble_hogp(d)) hogp = true;
        else if (gap_get_connection_type(d->conn.handle) == GAP_CONNECTION_ACL) classic = true;
        const int out = bp32_get_gamepad_output_idx(d);
        if (out >= 0 && out < static_cast<int>(MAX_GAMEPADS) && !used[out]) {
            used[out] = true;
            ++outputs;
        }
    }
    const bool awaiting = uni_hid_parser_switch_any_awaiting_partner();
    const uint32_t now = to_ms_since_boot(get_absolute_time());

    /* How long a slot has been open with pads connected; a pad going away restarts the count. */
    static bool s_open = false;
    static uint32_t s_open_since = 0;
    if (exclude_idx >= 0)
        s_open = false;
    const bool open = awaiting || (outputs > 0 && outputs < static_cast<int>(MAX_GAMEPADS));
    if (open && !s_open)
        s_open_since = now;
    s_open = open;
    const scan_policy::Scan want = scan_policy::decide(outputs, MAX_GAMEPADS, awaiting, open ? now - s_open_since : 0);

    const bool off_undone = want == scan_policy::Scan::Off && uni_bt_enable_new_connections_is_enabled();
    if (want == s_scan_state && !force && !off_undone)
        return;
    const scan_policy::Scan previous = s_scan_state;
    s_scan_state = want;

    switch (want) {
        case scan_policy::Scan::Off:
            uni_bt_enable_new_connections_unsafe(false);  // stops BR/EDR inquiry and the BLE scan
            uni_bt_bredr_scan_stop();                     // also when started outside that flag
            uni_bt_le_scan_stop();
            if (previous != scan_policy::Scan::Off) {
                if (open)
                    diag::event(now, "search for new controllers off: search time over");
                else
                    diag::event(now, "search for new controllers off: all %d slot(s) in use", outputs);
            }
            break;
        case scan_policy::Scan::Reduced:
        case scan_policy::Scan::Full: {
            const bool reduced = want == scan_policy::Scan::Reduced;
            gap_set_scan_parameters(0, reduced ? scan_policy::kReducedInterval : scan_policy::kFullInterval,
                                    reduced ? scan_policy::kReducedWindow : scan_policy::kFullWindow);
            const uint16_t min_period = reduced ? scan_policy::kReducedMinPeriod : scan_policy::kFullMinPeriod;
            const uint16_t max_period = reduced ? scan_policy::kReducedMaxPeriod : scan_policy::kFullMaxPeriod;
            if (outputs <= 0 && !awaiting) {
                /* No pad: the pairing paths (restore_bt_pairing_mode) run the search. */
                uni_bt_set_gap_min_peridic_length(min_period);
                uni_bt_set_gap_max_peridic_length(max_period);
                break;
            }
            if (!uni_bt_enable_new_connections_is_enabled())
                uni_bt_enable_new_connections_unsafe(true);  // starts BR/EDR inquiry and the BLE scan
            if (awaiting) {
                /* Lone Joy-Con: BLE scan off (as its own path does), inquiry with this timing. */
                uni_bt_le_scan_stop();
                if (force || previous != want)
                    restart_inquiry(min_period, max_period);
            } else {
                uni_bt_set_gap_min_peridic_length(min_period);
                uni_bt_set_gap_max_peridic_length(max_period);
                uni_bt_le_scan_stop();  // new parameters apply when the scan starts
                if (!hogp)
                    uni_bt_le_scan_start();
                if (classic || hogp)
                    uni_bt_bredr_scan_stop();  // as device_ready does with a pad connected
            }
            if (previous != want)
                diag::event(now, reduced ? "search for new controllers reduced" : "search for new controllers full");
            break;
        }
    }
#else
    (void)exclude_idx;
    (void)force;
#endif
}

/** CYW43: periodic BR/EDR inquiry while a Classic ACL link is up can drop DS4/PS3 in ~1–2 s. */
static void maybe_restart_bredr_inquiry_after_disconnect(int disconnected_idx) {
#if defined(CONFIG_TARGET_PICO_W)
    if (!uni_bt_enable_new_connections_is_enabled())
        return;
    for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
        if (i == static_cast<unsigned>(disconnected_idx))
            continue;
        if (!bt_devices_[i].connected)
            continue;
        uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(static_cast<int>(i));
        if (!d || uni_bt_conn_get_state(&d->conn) != UNI_BT_CONN_STATE_DEVICE_READY)
            continue;
        if (gap_get_connection_type(d->conn.handle) == GAP_CONNECTION_ACL)
            return;
        /* Any BLE HOGP pad: keep BR inquiry off (same radio contention as Xbox). */
        if (device_is_ble_hogp(d))
            return;
    }
    uni_bt_bredr_scan_start();
#endif
}

/**
 * CYW43: Xbox Series (BLE) connect stops LE scan (and BR inquiry) to avoid supervision timeout,
 * but leaves Bluepad32 "new connections" enabled. On disconnect, enable_new_connections(true) is a
 * no-op, so LE scan never resumes and the pad cannot reconnect without power-cycling the Pico.
 * Restart LE scan unless another pad still requires it off.
 */
static void maybe_restart_ble_scan_after_disconnect(int disconnected_idx) {
#if defined(CONFIG_TARGET_PICO_W)
    if (!uni_bt_enable_new_connections_is_enabled())
        return;
    for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
        if (i == static_cast<unsigned>(disconnected_idx))
            continue;
        if (!bt_devices_[i].connected)
            continue;
        uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(static_cast<int>(i));
        if (!d || uni_bt_conn_get_state(&d->conn) != UNI_BT_CONN_STATE_DEVICE_READY)
            continue;
        if (device_is_ble_hogp(d))
            return;
        /* Solo Switch Joy-Con keeps LE scan off while waiting for partner over Classic BT. */
        if (uni_hid_parser_switch_solo_needs_partner(d))
            return;
    }
    uni_bt_le_scan_start();
#endif
}

/** Set in device_ready — only reboot after a fully working pad disconnects (not failed pair attempts). */
static bool s_bt_slot_was_ready[CONFIG_BLUEPAD32_MAX_DEVICES]{};

/** Full chip reset after last ready BT pad drops — next pair is always a clean first connect. */
static btstack_timer_source_t s_bt_disconnect_reboot_timer;
static bool s_bt_disconnect_reboot_pending = false;

static void bt_disconnect_reboot_cb(btstack_timer_source_t* ts) {
    (void)ts;
    s_bt_disconnect_reboot_pending = false;
    printf("[BP32] Last controller disconnected — storing the session, then restarting\n");
    s_store_session_and_reboot.store(true);  // Core0: UserSettings stores it and reboots
}

/** Xbox Series / One S over BLE (HOGP) — in-place reconnect leaves HIDS/bond state bad. */
static bool device_is_xbox_ble(const uni_hid_device_t* d) {
    return d != nullptr && d->controller_type == CONTROLLER_TYPE_XBoxOneController && d->hids_cid != 0;
}

/**
 * Drop LE links that never reached DEVICE_READY (stuck DIS/HIDS after USB suspend).
 * Classic ACL pads are left alone so 8BitDo Android/Switch can reconnect cleanly.
 */
static void drop_incomplete_ble_slots(void) {
#if defined(CONFIG_TARGET_PICO_W)
    for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
        uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(static_cast<int>(i));
        if (!d || d->conn.handle == UNI_BT_CONN_HANDLE_INVALID)
            continue;
        if (uni_bt_conn_get_state(&d->conn) == UNI_BT_CONN_STATE_DEVICE_READY)
            continue;
        if (gap_get_connection_type(d->conn.handle) != GAP_CONNECTION_LE)
            continue;
        printf("[BP32] Dropping incomplete BLE slot %u (stale after suspend)\n",
               static_cast<unsigned>(i));
        uni_hid_device_disconnect(d);
    }
#endif
}

static void restore_bt_pairing_mode(int disconnected_idx);

#if defined(CONFIG_EN_BLUETOOTH) && defined(CONFIG_TARGET_PICO_W)
/** True while a BLE pad is connected but not yet DEVICE_READY (pairing / DIS / HIDS). */
static bool any_ble_connect_in_progress() {
    for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
        uni_hid_device_t* d = uni_hid_device_get_instance_for_idx(static_cast<int>(i));
        if (!d || d->conn.handle == UNI_BT_CONN_HANDLE_INVALID)
            continue;
        if (uni_bt_conn_get_state(&d->conn) == UNI_BT_CONN_STATE_DEVICE_READY)
            continue;
        if (gap_get_connection_type(d->conn.handle) == GAP_CONNECTION_LE)
            return true;
    }
    return false;
}

static bool is_pairing_idle() {
#if defined(CONFIG_EN_USB_HOST)
    if (board_api::usb::host_any_pad_mounted())
        return false;
#endif
    /* Mid HOGP discovery still looks "disconnected" to bt_devices_[], but scans
     * must stay off or Triton's HIDS discovery never finishes. */
    if (any_ble_connect_in_progress())
        return false;
    return !any_connected();
}

/** Restart BR/LE scans when idle; no-op if a pad or wired host controller is active. */
static void ensure_idle_pairing_scans(int disconnected_idx) {
    if (!is_pairing_idle())
        return;
    maybe_restart_bredr_inquiry_after_disconnect(disconnected_idx);
    maybe_restart_ble_scan_after_disconnect(disconnected_idx);
    ogxm_resume_ble_ads_if_no_acl_pad(disconnected_idx);
    if (!uni_bt_enable_new_connections_is_enabled())
        uni_bt_enable_new_connections_unsafe(true);
}

static btstack_timer_source_t s_pairing_watchdog_timer;

static void pairing_watchdog_cb(btstack_timer_source_t* ts) {
    ensure_idle_pairing_scans(-1);
    btstack_run_loop_set_timer(ts, PAIRING_WATCHDOG_MS);
    btstack_run_loop_add_timer(ts);
}

static btstack_context_callback_registration_t s_usb_resume_bt_reg;

static void usb_resume_on_bt_main(void* ctx) {
    (void)ctx;
    drop_incomplete_ble_slots();
    if (!is_pairing_idle())
        return;
    printf("[BP32] USB resume — restoring BT pairing scans\n");
    restore_bt_pairing_mode(-1);
}
#endif /* CONFIG_EN_BLUETOOTH && CONFIG_TARGET_PICO_W */

static void restore_bt_pairing_mode(int disconnected_idx) {
    if (led_timer_set_)
        btstack_run_loop_remove_timer(&led_timer_);
    led_timer_set_ = true;
    led_timer_.process = check_led_cb;
    led_timer_.context = nullptr;
    /* No board_api::set_led() here. On Pico W the LED sits on the CYW43 chip, and this runs
     * inside the HCI/L2CAP disconnect event: the LED ioctl deadlocked the BT core when the last
     * pad of a Joy-Con pair disconnected. check_led_cb (timer context) takes over the LED right
     * away. */
    btstack_run_loop_set_timer(&led_timer_, 1);
    btstack_run_loop_add_timer(&led_timer_);

#if defined(CONFIG_EN_BLUETOOTH) && defined(CONFIG_TARGET_PICO_W)
    ensure_idle_pairing_scans(disconnected_idx);
#else
    maybe_restart_bredr_inquiry_after_disconnect(disconnected_idx);
    maybe_restart_ble_scan_after_disconnect(disconnected_idx);
    ogxm_resume_ble_ads_if_no_acl_pad(disconnected_idx);
    uni_bt_enable_new_connections_unsafe(true);
#endif
}

static void device_disconnected_cb(uni_hid_device_t* device) {
    int idx = uni_hid_device_get_idx_for_instance(device);
    if (idx >= CONFIG_BLUEPAD32_MAX_DEVICES || idx < 0) {
        return;
    }

    if (uni_hid_parser_switch2_is_ble_device(device)) {
        OGXM_LOG("SW2: disconnected slot %d\n", idx);
    }
    flydigi_apex4_bt_on_disconnected(device);
    gamesir_cyclone2_bt_on_disconnected(device);
    {
        const uint32_t now = to_ms_since_boot(get_absolute_time());
        /* The last ready controller going away ends the session: freeze its summary while the
         * controller is still in it (it is stored before the reboot below). */
        bool others = false;
        for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i)
            others |= i != idx && bt_devices_[i].connected;
        if (!others && s_bt_slot_was_ready[idx])
            diag::session_freeze(now);
        diag::slot_disconnected(static_cast<size_t>(idx), now);
        diag::event(now, "slot %d disconnected: %s", idx, device->name);
    }

    const bool was_ready = s_bt_slot_was_ready[idx];
    s_bt_slot_was_ready[idx] = false;

    bt_devices_[idx].connected = false;
    bool any_other_connected = false;
    for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
        if (bt_devices_[i].connected) {
            any_other_connected = true;
            break;
        }
    }
#if defined(CONFIG_TARGET_PICO_W) && defined(CONFIG_EN_USB_HOST)
    s_bt_any_connected_cached.store(any_other_connected, std::memory_order_release);
#endif
    s_last_bt_input_ms[idx] = 0;
    s_xbox_ble_ka_last_ms[idx] = 0;
    s_sw2_ble_ka_last_ms[idx] = 0;
    s_bt_disconnect_combo_grace_until_ms[idx] = 0;
    s_ps4_rumble_ok_ms[idx] = 0;
    s_lightbar_applied[idx] = Lightbar();
    prev_touchpad_clicked_[idx] = false;
    pending_adaptive_trigger_send_[idx] = false;
    /* Never clear PadIn for an OGX slot owned by USB (BT idx often equals USB pad 0). */
    const int out_for_reset = bp32_get_gamepad_output_idx(device);
    const int pad_for_reset =
        (out_for_reset >= 0 && out_for_reset < static_cast<int>(MAX_GAMEPADS)) ? out_for_reset
        : (idx < static_cast<int>(MAX_GAMEPADS) ? idx : -1);
    if (pad_for_reset >= 0 && !InputSlot::usb_owns(static_cast<uint8_t>(pad_for_reset))) {
        if (pad_for_reset < CONFIG_BLUEPAD32_MAX_DEVICES &&
            bt_devices_[pad_for_reset].gamepad != nullptr) {
            bt_devices_[pad_for_reset].gamepad->reset_pad_in();
        }
    } else if (pad_for_reset >= 0) {
#if defined(CONFIG_OGXM_DEBUG)
        printf("[BT DISCONNECT] skip reset_pad_in: OGX slot %d owned by USB\n", pad_for_reset);
#endif
    }
    SteamPassthrough::clear();

    if (feedback_timer_set_ && !any_other_connected) {
        feedback_timer_set_ = false;
        btstack_run_loop_remove_timer(&feedback_timer_);
    }

    apply_scan_policy(idx, true);  // a slot is free again
    if (any_other_connected)
        return;

    /* Immediately show pairing mode (LED blink + BT scan). */
    restore_bt_pairing_mode(idx);

   /*
	 * Reboot after a controller that previously reached DEVICE_READY disconnects.
	 *
	 * The original behavior intentionally avoided rebooting Classic BT and non-Xbox
	 * BLE devices because, on OG Xbox, the adapter briefly disappearing and
	 * re-enumerating can look like a short freeze.
	 *
	 * We are changing that behavior because some Classic HID controllers can leave
	 * Bluepad32 / BTstack in a stale state after a real disconnect. In that state the
	 * controller may reconnect at the Bluetooth level but never resume usable input
	 * until the adapter itself is power-cycled.
	 *
	 * A brief reboot after a confirmed, previously-ready disconnect is preferable to
	 * requiring the user to physically unplug and reconnect the adapter.
	 *
	 * Failed pairing attempts must NOT reboot. A device that never reached
	 * DEVICE_READY leaves was_ready == false, which allows pairing mode to remain
	 * active instead of entering a reboot loop after every failed connection attempt.
	 */
	if (was_ready && !s_bt_disconnect_reboot_pending) {
		s_bt_disconnect_reboot_pending = true;
		s_bt_disconnect_reboot_timer.process = bt_disconnect_reboot_cb;
		s_bt_disconnect_reboot_timer.context = nullptr;
		btstack_run_loop_set_timer(&s_bt_disconnect_reboot_timer, 500);
		btstack_run_loop_add_timer(&s_bt_disconnect_reboot_timer);
		/* The reboot above is a run-loop timer on the BT core, which never fires if that core
		 * hangs while the pads go away (seen with the disconnect combo, and a suspected freeze
		 * after turning a Joy-Con pair off). Arm the hardware watchdog too (nothing feeds it),
		 * like the combo does, so the board always reboots. */
		watchdog_enable(DISCONNECT_REBOOT_WATCHDOG_MS, true);
		printf("[BP32] Pairing mode on — reboot in 500 ms for clean reconnect\n");
	}
}

static void ogxm_play_connection_rumble(uni_hid_device_t* device)
{
    if (device == nullptr || device->report_parser.play_dual_rumble == nullptr) {
        return;
    }
    const uint16_t start_delay =
        (device->controller_type == CONTROLLER_TYPE_PS4Controller)
            ? CONNECT_RUMBLE_DELAY_PS4_MS
            : CONNECT_RUMBLE_DELAY_DEFAULT_MS;
    device->report_parser.play_dual_rumble(
        device,
        start_delay,
        CONNECT_RUMBLE_DURATION_MS,
        CONNECT_RUMBLE_WEAK,
        CONNECT_RUMBLE_STRONG);
}

static uni_error_t device_ready_cb(uni_hid_device_t* device) {
    /* DS4/DS5 BT create a second "virtual mouse" device on the same ACL. OGX-Mini only uses
     * gamepad input; accepting the virtual slot destabilized the link (disconnect ~2 s). */
    if (uni_hid_device_is_virtual_device(device))
        return UNI_ERROR_INVALID_CONTROLLER;

    int idx = uni_hid_device_get_idx_for_instance(device);
    if (idx < 0 || idx >= CONFIG_BLUEPAD32_MAX_DEVICES) {
        return UNI_ERROR_SUCCESS;
    }

    const int out_idx = bp32_get_gamepad_output_idx(device);
    const int pad_idx = resolve_bt_output_pad_idx(out_idx >= 0 ? out_idx : idx);
    if (pad_idx < 0) {
#if defined(CONFIG_OGXM_DEBUG)
        printf("\n[BT READY REJECTED]\nbt_idx=%d preferred_out=%d — no free OGX slot "
               "(USB occupies all MAX_GAMEPADS=%u)\n",
               idx, out_idx, static_cast<unsigned>(MAX_GAMEPADS));
        log_ogx_slots("REJECT reason: USB ownership");
#endif
        return UNI_ERROR_NO_SLOTS;
    }
#if defined(CONFIG_OGXM_DEBUG)
    if (pad_idx != idx || pad_idx != out_idx) {
        printf("[BT READY] bt_idx=%d out_idx=%d -> OGX pad %d (avoid USB collision)\n",
               idx, out_idx, pad_idx);
    }
#endif

    if (gamesir_cyclone2_bt_is_game_pair_mode(device->name)) {
        gamesir_cyclone2_bt_on_ready(device);
        gamesir_cyclone2_bt_reject_game_pair_mode_if_needed(device);
        return UNI_ERROR_INVALID_CONTROLLER;
    }

    bt_devices_[idx].connected = true;
    {
        const bool le = gap_get_connection_type(device->conn.handle) == GAP_CONNECTION_LE;
        const uint32_t now = to_ms_since_boot(get_absolute_time());
        diag::slot_connected(static_cast<size_t>(idx), now, device->name, device->vendor_id,
                             device->product_id, static_cast<uint8_t>(device->controller_type), le,
                             device->conn.handle, device->conn.btaddr);
        diag::event(now, "slot %d ready: %s (%04x:%04x, %s)", idx, device->name, device->vendor_id,
                    device->product_id, le ? "LE" : "Classic");
    }
    s_bt_slot_was_ready[idx] = true;
    flydigi_apex4_bt_on_ready(device);
    gamesir_cyclone2_bt_on_ready(device);
#if defined(CONFIG_OGXM_DEBUG)
    if (uni_hid_parser_switch2_is_ble_device(device)) {
        OGXM_LOG("SW2: READY slot %d pid=0x%04x out=%d — input active\n", idx, device->product_id, pad_idx);
    } else if (bp32_is_switch_joycon(device)) {
        OGXM_LOG("SW1: READY slot %d Joy-Con out=%d — input active\n", idx, pad_idx);
    }
#endif
#if defined(CONFIG_TARGET_PICO_W) && defined(CONFIG_EN_USB_HOST)
    s_bt_any_connected_cached.store(true, std::memory_order_release);
#endif
#if defined(CONFIG_TARGET_PICO_W)
    if (device_is_ble_hogp(device)) {
        /* CYW43439: BLE scan + BR inquiry during an active LE HOGP link stalls GATT / drops link. */
        uni_bt_le_scan_stop();
        uni_bt_bredr_scan_stop();
        gap_advertisements_enable(0);
    } else if (gap_get_connection_type(device->conn.handle) == GAP_CONNECTION_ACL) {
        gap_advertisements_enable(0);
        if (uni_hid_parser_switch_solo_needs_partner(device)) {
            /* Solo Joy-Con (L or R): keep inquiry + page scan for the partner; pause BLE scan. */
            uni_bt_le_scan_stop();
            gap_connectable_control(1);
            uni_bt_bredr_scan_start();
        } else if (!uni_hid_parser_switch_any_awaiting_partner()) {
            uni_bt_bredr_scan_stop();
        }
    }
#endif
    const uint32_t tnow = to_ms_since_boot(get_absolute_time());
    /* pad_idx already resolved above to avoid USB-owned OGX slots. */
    s_last_bt_input_ms[pad_idx] = tnow;
    s_bt_disconnect_combo_grace_until_ms[pad_idx] = tnow + 3500u;
    if (device->controller_type == CONTROLLER_TYPE_PS4Controller)
        s_ps4_rumble_ok_ms[pad_idx] = tnow + 6000u;
    /* Xbox BLE: 0 = send keepalive on next feedback tick (wakes Series/SW2 pad link immediately). */
    if (device->controller_type == CONTROLLER_TYPE_XBoxOneController && device->hids_cid != 0) {
        s_xbox_ble_ka_last_ms[idx] = 0;
        xbox_input[idx] = {tnow, 0, false, false};
    }
    if (uni_hid_parser_switch2_is_ble_device(device))
        s_sw2_ble_ka_last_ms[idx] = 0;

    // Set controller player LED to match slot (e.g. Wii U: LED 1 = player 1, LED 2 = player 2).
    // Joy-Con pairs set LEDs in the parser when merged; skip secondary to avoid player-2 LED.
    if (device->report_parser.set_player_leds != nullptr &&
        !bp32_is_joycon_pair_secondary(device)) {
        device->report_parser.set_player_leds(device, static_cast<uint8_t>(1u << pad_idx));
    }

    /* Wiimote: Bluepad32 defaults to sideways (horizontal) mapping; OGX uses TV-style vertical.
     * set_mode() overwrites controller_subtype — save extension info first. */
    if (ogxm_is_handheld_wiimote(device)) {
        const uint8_t saved_subtype = device->controller_subtype;
        const bool has_nunchuk =
            saved_subtype == CONTROLLER_SUBTYPE_WIIMOTE_NUNCHUK ||
            saved_subtype == CONTROLLER_SUBTYPE_WIIMOTE_NUNCHUK_ACCEL;

        uni_hid_parser_wii_set_mode(device, WII_MODE_VERTICAL);

        /* Motion output: request accel reports. With a nunchuk, DRM_KA (0x31) is ignored /
         * has no extension bytes — use DRM_KAE (0x35) so stick + accel both work.
         * Byte 0x04 = continuous reporting (wiibrew); without it the Wiimote only sends on
         * large changes, so Switch gyro-pointer feels dead except when shaking hard.
         * Keep mode VERTICAL (not WII_MODE_ACCEL) so button layouts stay correct. */
        if (MotionOutputActive::is_enabled()) {
            if (has_nunchuk) {
                device->controller_subtype = CONTROLLER_SUBTYPE_WIIMOTE_NUNCHUK_ACCEL;
                static constexpr uint8_t kWiiReqAccelNunchuk[] = {0xa2, 0x12, 0x04, 0x35};
                uni_hid_device_send_intr_report(device, kWiiReqAccelNunchuk, sizeof(kWiiReqAccelNunchuk));
            } else {
                device->controller_subtype = CONTROLLER_SUBTYPE_WIIMOTE_ACCEL;
                static constexpr uint8_t kWiiReqAccel[] = {0xa2, 0x12, 0x04, 0x31};
                uni_hid_device_send_intr_report(device, kWiiReqAccel, sizeof(kWiiReqAccel));
            }
        } else if (has_nunchuk) {
            device->controller_subtype = CONTROLLER_SUBTYPE_WIIMOTE_NUNCHUK;
        }
    }

    // PS5: start with adaptive triggers off; touchpad click toggles them.
    if (device->controller_type == CONTROLLER_TYPE_PS5Controller) {
        adaptive_trigger_enabled_[pad_idx] = false;
        ds5_adaptive_trigger_effect_t off = ds5_new_adaptive_trigger_effect_off();
        ds5_set_adaptive_trigger_effect(device, UNI_ADAPTIVE_TRIGGER_TYPE_LEFT, &off);
        ds5_set_adaptive_trigger_effect(device, UNI_ADAPTIVE_TRIGGER_TYPE_RIGHT, &off);
    }

    /* The LED timer keeps running: check_led_cb shows the search state (solid once it stops). */
    apply_scan_policy(-1, true);  // a pad is ready
    if (!feedback_timer_set_) {
        feedback_timer_set_ = true;
        feedback_timer_.process = send_feedback_cb;
        feedback_timer_.context = nullptr;
        btstack_run_loop_set_timer(&feedback_timer_, FEEDBACK_TIME_MS);
        btstack_run_loop_add_timer(&feedback_timer_);
    }

    ogxm_play_connection_rumble(device);

    return UNI_ERROR_SUCCESS;
}

static void oob_event_cb(uni_platform_oob_event_t event, void* data) {
	return;
}

// Set to 1 to print all Bluepad32 controller inputs to UART (only when state changes)
#ifndef BLUEPAD32_UART_LOG_INPUT
#if defined(CONFIG_OGXM_DEBUG)
#define BLUEPAD32_UART_LOG_INPUT 1
#else
#define BLUEPAD32_UART_LOG_INPUT 0
#endif
#endif

static void controller_data_cb(uni_hid_device_t* device, uni_controller_t* controller) {
    static uni_gamepad_t prev_uni_gp[MAX_GAMEPADS] = {};

    if (controller->klass != UNI_CONTROLLER_CLASS_GAMEPAD){
        return;
    }

    uni_gamepad_t *uni_gp = &controller->gamepad;
    const int bt_slot = uni_hid_device_get_idx_for_instance(device);
    if (bt_slot >= 0) {  // battery for the diagnostics (report timing: uni_diag_on_input_report)
        if (controller->battery != UNI_CONTROLLER_BATTERY_NOT_AVAILABLE)
            diag::slot_battery(static_cast<size_t>(bt_slot), controller->battery);
    }
    int idx = bp32_get_gamepad_output_idx(device);
    if (idx < 0)
        idx = bt_slot;
    idx = resolve_bt_output_pad_idx(idx);
    if (idx < 0)
        return;
    {
        const uint32_t now_cb = to_ms_since_boot(get_absolute_time());
        s_last_bt_input_ms[static_cast<unsigned>(idx)] = now_cb;
        if (bt_slot >= 0 && bt_slot < CONFIG_BLUEPAD32_MAX_DEVICES && bt_slot != idx)
            s_last_bt_input_ms[static_cast<unsigned>(bt_slot)] = now_cb;
    }

    /* USB-owned OGX pad must not receive Bluetooth PadIn (MAX_GAMEPADS=1 collision). */
    if (InputSlot::usb_owns(static_cast<uint8_t>(idx))) {
        return;
    }

#if defined(CONFIG_OGXM_DEBUG)
    if (flydigi_apex4_bt_parser_installed(device)) {
        static uint32_t s_apex_plat_log_ms[MAX_GAMEPADS]{};
        const uint32_t now = to_ms_since_boot(get_absolute_time());
        if (idx >= 0 && idx < static_cast<int>(MAX_GAMEPADS) &&
            (now - s_apex_plat_log_ms[idx] >= 500u ||
             (uni_gp->buttons | uni_gp->misc_buttons | uni_gp->dpad) != 0)) {
            if (now - s_apex_plat_log_ms[idx] >= 250u) {
                s_apex_plat_log_ms[idx] = now;
                OGXM_LOG("[3] BLUEPAD PLATFORM CALLBACK idx=%d buttons=0x%04x misc=0x%02x "
                         "Lx=%ld Ly=%ld Rx=%ld Ry=%ld\n",
                         idx, uni_gp->buttons, uni_gp->misc_buttons,
                         static_cast<long>(uni_gp->axis_x), static_cast<long>(uni_gp->axis_y),
                         static_cast<long>(uni_gp->axis_rx), static_cast<long>(uni_gp->axis_ry));
            }
        }
    }
#endif

#if BLUEPAD32_UART_LOG_INPUT
    {
        bool changed = std::memcmp(uni_gp, &prev_uni_gp[idx], sizeof(uni_gamepad_t)) != 0;
        if (changed && device->controller_type != CONTROLLER_TYPE_Switch2ProController) {
            printf("[BP32 idx=%d] dpad=0x%02x btns=0x%04x misc=0x%02x brake=%u throttle=%u "
                   "Lx=%d Ly=%d Rx=%d Ry=%d\n",
                   idx, (unsigned)uni_gp->dpad, (unsigned)uni_gp->buttons, (unsigned)uni_gp->misc_buttons,
                   (unsigned)uni_gp->brake, (unsigned)uni_gp->throttle,
                   (int)uni_gp->axis_x, (int)uni_gp->axis_y, (int)uni_gp->axis_rx, (int)uni_gp->axis_ry);
        }
    }
#endif

    Gamepad* gamepad = bt_devices_[idx].gamepad;
    Gamepad::PadIn gp_in;

    switch (uni_gp->dpad) 
    {
        case DPAD_UP:
            gp_in.dpad = gamepad->MAP_DPAD_UP;
            break;
        case DPAD_DOWN:
            gp_in.dpad = gamepad->MAP_DPAD_DOWN;
            break;
        case DPAD_LEFT:
            gp_in.dpad = gamepad->MAP_DPAD_LEFT;
            break;
        case DPAD_RIGHT:
            gp_in.dpad = gamepad->MAP_DPAD_RIGHT;
            break;
        case DPAD_UP | DPAD_RIGHT:
            gp_in.dpad = gamepad->MAP_DPAD_UP_RIGHT;
            break;
        case DPAD_DOWN | DPAD_RIGHT:
            gp_in.dpad = gamepad->MAP_DPAD_DOWN_RIGHT;
            break;
        case DPAD_DOWN | DPAD_LEFT:
            gp_in.dpad = gamepad->MAP_DPAD_DOWN_LEFT;
            break;
        case DPAD_UP | DPAD_LEFT:
            gp_in.dpad = gamepad->MAP_DPAD_UP_LEFT;
            break;
        default:
            break;
    }

    if (is_wii_controller_connected(idx)) {
        if (uni_gp->buttons & BUTTON_A) gp_in.buttons |= gamepad->MAP_BUTTON_A;
        if (uni_gp->buttons & BUTTON_B) gp_in.buttons |= gamepad->MAP_BUTTON_B;
        if (uni_gp->buttons & BUTTON_X) gp_in.buttons |= gamepad->MAP_BUTTON_X;
        if (uni_gp->buttons & BUTTON_Y) gp_in.buttons |= gamepad->MAP_BUTTON_Y;
        if (uni_gp->buttons & BUTTON_SHOULDER_L) gp_in.buttons |= gamepad->MAP_BUTTON_LB;
        if (uni_gp->buttons & BUTTON_SHOULDER_R) gp_in.buttons |= gamepad->MAP_BUTTON_RB;
        //if (uni_gp->buttons & BUTTON_THUMB_L)    gp_in.buttons |= gamepad->MAP_BUTTON_L3;  
        //if (uni_gp->buttons & BUTTON_THUMB_R)    gp_in.buttons |= gamepad->MAP_BUTTON_R3;
        if (uni_gp->misc_buttons & MISC_BUTTON_BACK)    gp_in.buttons |= gamepad->MAP_BUTTON_BACK;
        if (uni_gp->misc_buttons & MISC_BUTTON_START)   gp_in.buttons |= gamepad->MAP_BUTTON_START;
        if (uni_gp->misc_buttons & MISC_BUTTON_SYSTEM)  gp_in.buttons |= gamepad->MAP_BUTTON_SYS;
        /* Capture (Switch pads) is the Misc button; the DS4 / DualSense touchpad press is added
         * below. (On a DualSense, MISC_BUTTON_CAPTURE is the mute button: left out.) */
        if ((uni_gp->misc_buttons & MISC_BUTTON_CAPTURE) && device->controller_type != CONTROLLER_TYPE_PS5Controller)
            gp_in.buttons |= gamepad->MAP_BUTTON_MISC;
    }
    else {
        if (uni_gp->buttons & BUTTON_A) gp_in.buttons |= gamepad->MAP_BUTTON_A;
        if (uni_gp->buttons & BUTTON_B) gp_in.buttons |= gamepad->MAP_BUTTON_B;
        if (uni_gp->buttons & BUTTON_X) gp_in.buttons |= gamepad->MAP_BUTTON_X;
        if (uni_gp->buttons & BUTTON_Y) gp_in.buttons |= gamepad->MAP_BUTTON_Y;
        if (uni_gp->buttons & BUTTON_SHOULDER_L) gp_in.buttons |= gamepad->MAP_BUTTON_LB;
        if (uni_gp->buttons & BUTTON_SHOULDER_R) gp_in.buttons |= gamepad->MAP_BUTTON_RB;
        if (uni_gp->buttons & BUTTON_THUMB_L)    gp_in.buttons |= gamepad->MAP_BUTTON_L3;  
        if (uni_gp->buttons & BUTTON_THUMB_R)    gp_in.buttons |= gamepad->MAP_BUTTON_R3;
        if (uni_gp->misc_buttons & MISC_BUTTON_BACK)    gp_in.buttons |= gamepad->MAP_BUTTON_BACK;
        if (uni_gp->misc_buttons & MISC_BUTTON_START)   gp_in.buttons |= gamepad->MAP_BUTTON_START;
        if (uni_gp->misc_buttons & MISC_BUTTON_SYSTEM)  gp_in.buttons |= gamepad->MAP_BUTTON_SYS; 
        /* Capture (Switch pads) is the Misc button; the DS4 / DualSense touchpad press is added
         * below. (On a DualSense, MISC_BUTTON_CAPTURE is the mute button: left out.) */
        if ((uni_gp->misc_buttons & MISC_BUTTON_CAPTURE) && device->controller_type != CONTROLLER_TYPE_PS5Controller)
            gp_in.buttons |= gamepad->MAP_BUTTON_MISC;
    }

    // Check for disconnect combo: Start+Select for most controllers, L3+R3 for OUYA (no Start/Select)
    /* Hold time is measured in ms (report rates differ per pad) and matches the 3 s of the
     * mode-change combos. */
    static constexpr uint32_t DISCONNECT_COMBO_HOLD_MS = 3000;
    static uint32_t disconnect_combo_since_ms[MAX_GAMEPADS] = {0};
    const uint32_t now_cb = to_ms_since_boot(get_absolute_time());
    const bool combo_grace =
        (idx >= 0 && idx < MAX_GAMEPADS && now_cb < s_bt_disconnect_combo_grace_until_ms[idx]);
    bool is_ouya = (device->controller_type == CONTROLLER_TYPE_OUYAController);
    bool combo_pressed = is_ouya
        ? ((uni_gp->buttons & BUTTON_THUMB_L) && (uni_gp->buttons & BUTTON_THUMB_R))
        : ((uni_gp->misc_buttons & MISC_BUTTON_START) && (uni_gp->misc_buttons & MISC_BUTTON_BACK));

    if (combo_grace) {
        disconnect_combo_since_ms[idx] = 0;
    } else if (combo_pressed) {
        if (disconnect_combo_since_ms[idx] == 0)
            disconnect_combo_since_ms[idx] = now_cb ? now_cb : 1;
        if (now_cb - disconnect_combo_since_ms[idx] >= DISCONNECT_COMBO_HOLD_MS) {
            printf("[BP32] Disconnect combo detected, disconnecting controller %d\n", idx);
            schedule_disconnect_combo(idx);
            disconnect_combo_since_ms[idx] = 0;
            return; // Don't process further input after disconnect
        }
    } else {
        disconnect_combo_since_ms[idx] = 0;
    }

    // Prefer analog triggers (brake / throttle) when present, but fall back to
    // digital trigger buttons (e.g. Wii U LT / RT) when analog value is zero.
    // For Wii controllers: Z button (shoulder) reports brake/throttle, but we only want it to map to LB/RB, not triggers
    // So skip trigger mapping when shoulder buttons are pressed on Wii controllers
    bool wii_shoulder_pressed = is_wii_controller_connected(idx) && 
                                 ((uni_gp->buttons & BUTTON_SHOULDER_L) || (uni_gp->buttons & BUTTON_SHOULDER_R));
    
    if (!wii_shoulder_pressed) {
        gp_in.trigger_l = gamepad->scale_trigger_l<10>(static_cast<uint16_t>(uni_gp->brake));
        gp_in.trigger_r = gamepad->scale_trigger_r<10>(static_cast<uint16_t>(uni_gp->throttle));

        if (gp_in.trigger_l == 0 && (uni_gp->buttons & BUTTON_TRIGGER_L)) {
            gp_in.trigger_l = 0xFF;
        }
        if (gp_in.trigger_r == 0 && (uni_gp->buttons & BUTTON_TRIGGER_R)) {
            gp_in.trigger_r = 0xFF;
        }
    }
    
    /* Nunchuk stick is Bluepad's right axis; map to left stick for character movement. */
    const bool wii_nunchuk =
        device->controller_type == CONTROLLER_TYPE_WiiController &&
        (device->controller_subtype == CONTROLLER_SUBTYPE_WIIMOTE_NUNCHUK ||
         device->controller_subtype == CONTROLLER_SUBTYPE_WIIMOTE_NUNCHUK_ACCEL);
    if (wii_nunchuk) {
        std::tie(gp_in.joystick_lx, gp_in.joystick_ly) =
            gamepad->scale_joystick_l<10>(uni_gp->axis_rx, uni_gp->axis_ry);
        gp_in.joystick_rx = 0;
        gp_in.joystick_ry = 0;
    } else {
        std::tie(gp_in.joystick_lx, gp_in.joystick_ly) =
            gamepad->scale_joystick_l<10>(uni_gp->axis_x, uni_gp->axis_y);
        std::tie(gp_in.joystick_rx, gp_in.joystick_ry) =
            gamepad->scale_joystick_r<10>(uni_gp->axis_rx, uni_gp->axis_ry);
    }

    gp_in.motion_source = Gamepad::PadIn::MOTION_SRC_NONE;
    switch (device->controller_type) {
        case CONTROLLER_TYPE_PS4Controller:
            gp_in.motion_source = Gamepad::PadIn::MOTION_SRC_DS4;
            break;
        case CONTROLLER_TYPE_PS5Controller:
            gp_in.motion_source = Gamepad::PadIn::MOTION_SRC_DS5;
            break;
        case CONTROLLER_TYPE_SwitchProController:
        case CONTROLLER_TYPE_Switch2ProController:
        /* Joy-Cons too. The parser already aligns the right Joy-Con's axes with the left/Pro
         * ones, and a merged pair carries the selected half's IMU. */
        case CONTROLLER_TYPE_SwitchJoyConLeft:
        case CONTROLLER_TYPE_SwitchJoyConRight:
            gp_in.motion_source = Gamepad::PadIn::MOTION_SRC_SWITCH_PRO;
            break;
        case CONTROLLER_TYPE_WiiController:
            if (device->controller_subtype == CONTROLLER_SUBTYPE_WIIMOTE_ACCEL ||
                device->controller_subtype == CONTROLLER_SUBTYPE_WIIMOTE_NUNCHUK_ACCEL) {
                gp_in.motion_source = Gamepad::PadIn::MOTION_SRC_WII_BT;
            } else {
                const int32_t l1 = (uni_gp->accel[0] >= 0 ? uni_gp->accel[0] : -uni_gp->accel[0]) +
                                   (uni_gp->accel[1] >= 0 ? uni_gp->accel[1] : -uni_gp->accel[1]) +
                                   (uni_gp->accel[2] >= 0 ? uni_gp->accel[2] : -uni_gp->accel[2]);
                if (l1 > 16) {
                    gp_in.motion_source = Gamepad::PadIn::MOTION_SRC_WII_BT;
                }
            }
            break;
        default:
            break;
    }
    if (gp_in.motion_source == Gamepad::PadIn::MOTION_SRC_WII_BT) {
        MotionImu::fill_from_wii_bt(gp_in.accel, gp_in.gyro, uni_gp->accel);
        /* Switch cursor/aim uses gyro; synthesize rate from accel (no MotionPlus parse yet). */
        if (idx >= 0 && idx < static_cast<int>(MAX_GAMEPADS)) {
            static MotionImu::WiiPseudoGyroState s_wii_gyro[MAX_GAMEPADS]{};
            MotionImu::apply_wii_pseudo_gyro(gp_in.accel, gp_in.gyro, s_wii_gyro[idx],
                                             to_ms_since_boot(get_absolute_time()));
        }
    } else if (gp_in.motion_source != Gamepad::PadIn::MOTION_SRC_NONE) {
        for (int i = 0; i < 3; i++) {
            gp_in.accel[i] = uni_gp->accel[i];
            gp_in.gyro[i] = uni_gp->gyro[i];
        }
        /* Joy-Con motion is in the upright frame; rotate for how it is held. */
        if (bp32_is_switch_joycon(device)) {
            const auto jc = joycon_settings::get();
            const bool paired = bp32_get_pair_partner_idx(device) >= 0;
            const bool left = paired ? !jc.pair_imu_right
                                     : device->controller_type == CONTROLLER_TYPE_SwitchJoyConLeft;
            /* PadIn is packed, so accel / gyro are not 4-byte aligned: rotate aligned copies (a
             * plain int32_t* to them lets the compiler use paired loads, which fault there). */
            int32_t accel[3], gyro[3];
            for (int i = 0; i < 3; i++) {
                accel[i] = gp_in.accel[i];
                gyro[i] = gp_in.gyro[i];
            }
            joycon_settings::apply_orientation(left, paired ? jc.pair_orientation : jc.solo_orientation,
                                               accel, gyro);
            for (int i = 0; i < 3; i++) {
                gp_in.accel[i] = accel[i];
                gp_in.gyro[i] = gyro[i];
            }
        }
    }

    /* Touchpad (DS4 and DualSense) and battery, for the output modes that report them. */
    gp_in.battery = device->controller.battery;
    if (device->controller_type == CONTROLLER_TYPE_PS4Controller ||
        device->controller_type == CONTROLLER_TYPE_PS5Controller) {
        uint8_t touch_points[8]{};
        bool touchpad_click = false;
        if (device->controller_type == CONTROLLER_TYPE_PS5Controller)
            uni_hid_parser_ds5_get_touchpad(device, touch_points, &touchpad_click);
        else
            uni_hid_parser_ds4_get_touchpad(device, touch_points, &touchpad_click);
        std::memcpy(gp_in.touch_raw, touch_points, sizeof(gp_in.touch_raw));
        gp_in.touchpad_click = touchpad_click ? 1 : 0;
        gp_in.touchpad_valid = 1;
        if (touchpad_click)  // the touchpad press is the Misc button, mappable like the others
            gp_in.buttons |= gamepad->MAP_BUTTON_MISC;
    }

    if (SteamActive::is_enabled()) {
        SteamPassthrough::input_has_touchpad =
            (device->controller_type == CONTROLLER_TYPE_PS5Controller);
        SteamBtReport::update_from_uni_gamepad(uni_gp);
        if (device->controller_type == CONTROLLER_TYPE_PS5Controller)
            SteamTouchpad::apply_to_passthrough(gp_in.touch_raw, gp_in.touchpad_click != 0);
    }

    gamepad->set_pad_in_from_bluetooth(gp_in);

#if defined(CONFIG_OGXM_DEBUG)
    if (flydigi_apex4_bt_parser_installed(device)) {
        static uint32_t s_apex_ogx_log_ms[MAX_GAMEPADS]{};
        const uint32_t now = to_ms_since_boot(get_absolute_time());
        if (idx >= 0 && idx < static_cast<int>(MAX_GAMEPADS) && now - s_apex_ogx_log_ms[idx] >= 500u) {
            s_apex_ogx_log_ms[idx] = now;
            OGXM_LOG("[4] OGX INPUT idx=%d buttons=0x%04x dpad=0x%02x lx=%d ly=%d rx=%d ry=%d\n",
                     idx, gp_in.buttons, gp_in.dpad,
                     static_cast<int>(gp_in.joystick_lx), static_cast<int>(gp_in.joystick_ly),
                     static_cast<int>(gp_in.joystick_rx), static_cast<int>(gp_in.joystick_ry));
        }
    }
#endif

#if BLUEPAD32_UART_LOG_INPUT
    if (idx >= 0 && idx < static_cast<int>(MAX_GAMEPADS) &&
        device->controller_type != CONTROLLER_TYPE_Switch2ProController) {
        std::memcpy(&prev_uni_gp[idx], uni_gp, sizeof(uni_gamepad_t));
    }
#endif

    // PS5: defer adaptive trigger send to main loop so callback never does l2cap_send (reduces input lag)
    if (device->controller_type == CONTROLLER_TYPE_PS5Controller && idx >= 0 && idx < static_cast<int>(MAX_GAMEPADS)) {
        bool touchpad_clicked = (uni_gp->misc_buttons & MISC_BUTTON_CAPTURE) != 0;
        if (touchpad_clicked && !prev_touchpad_clicked_[idx]) {
            adaptive_trigger_enabled_[idx] = !adaptive_trigger_enabled_[idx];
            pending_adaptive_trigger_send_[idx] = true;
        }
        prev_touchpad_clicked_[idx] = touchpad_clicked;
    }
}

const uni_property_t* get_property_cb(uni_property_idx_t idx) 
{
    return nullptr;
}

void process_pending_adaptive_triggers()
{
    for (uint8_t i = 0; i < MAX_GAMEPADS; ++i) {
        if (!pending_adaptive_trigger_send_[i])
            continue;
        pending_adaptive_trigger_send_[i] = false;
        uni_hid_device_t* device = uni_hid_device_get_instance_for_idx(static_cast<int>(i));
        if (!device || device->controller_type != CONTROLLER_TYPE_PS5Controller)
            continue;
        if (adaptive_trigger_enabled_[i]) {
            ds5_adaptive_trigger_effect_t on = ds5_new_adaptive_trigger_effect_feedback(5, 4);
            ds5_set_adaptive_trigger_effect(device, UNI_ADAPTIVE_TRIGGER_TYPE_LEFT, &on);
            ds5_set_adaptive_trigger_effect(device, UNI_ADAPTIVE_TRIGGER_TYPE_RIGHT, &on);
        } else {
            ds5_adaptive_trigger_effect_t off = ds5_new_adaptive_trigger_effect_off();
            ds5_set_adaptive_trigger_effect(device, UNI_ADAPTIVE_TRIGGER_TYPE_LEFT, &off);
            ds5_set_adaptive_trigger_effect(device, UNI_ADAPTIVE_TRIGGER_TYPE_RIGHT, &off);
        }
    }
}

uni_platform* get_driver() 
{
    static uni_platform driver = 
    {
        .name = "OGXMiniW",
        .init = init,
        .on_init_complete = init_complete_cb,
        .on_device_discovered = device_discovered_cb,
        .on_device_connected = device_connected_cb,
        .on_device_disconnected = device_disconnected_cb,
        .on_device_ready = device_ready_cb,
        .on_controller_data = controller_data_cb,
        .get_property = get_property_cb,
        .on_oob_event = oob_event_cb,
    };
    return &driver;
}

//Public API

void set_gpio_device_process_callback(void (*callback)(void* ctx), void* ctx) {
    gpio_process_cb_ = callback;
    gpio_process_ctx_ = ctx;
}

void set_pico_w_pio_usb_mux_tick(void (*tick_cb)(void)) {
    s_pico_w_pio_usb_mux_tick = tick_cb;
}


void wired_usb_takeover_disconnect_bt() {
#if defined(CONFIG_TARGET_PICO_W) && defined(CONFIG_EN_USB_HOST)
    /* Core0 mux uses this atomic; disconnect callbacks run async on Core1. Clear immediately so
     * we do not treat BT as active and tuh_deinit() wired USB during the disconnect window. */
    s_bt_any_connected_cached.store(false, std::memory_order_release);
#endif
    s_bt_quiet_for_usb_pending.store(true, std::memory_order_release);
    if (!s_btstack_run_loop_ready.load(std::memory_order_acquire)) {
        /* Pad plugged during CYW43/uni_init — defer until run loop exists (avoids btstack_assert). */
        return;
    }
    for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
        uni_bt_disconnect_device_safe(i);
    }
    uni_bt_enable_new_connections_safe(false);
}

void wired_usb_release_enable_bt_pairing() {
    s_bt_quiet_for_usb_pending.store(false, std::memory_order_release);
    if (!s_btstack_run_loop_ready.load(std::memory_order_acquire)) {
        return;
    }
#if defined(CONFIG_EN_BLUETOOTH) && defined(CONFIG_TARGET_PICO_W)
    s_usb_resume_bt_reg.callback = usb_resume_on_bt_main;
    s_usb_resume_bt_reg.context = nullptr;
    btstack_run_loop_execute_on_main_thread(&s_usb_resume_bt_reg);
#else
    uni_bt_enable_new_connections_safe(true);
#endif
}

bool take_store_session_and_reboot() {
    return s_store_session_and_reboot.exchange(false);
}

void on_usb_device_resume() {
    if (!s_btstack_run_loop_ready.load(std::memory_order_acquire)) {
        return;
    }
#if defined(CONFIG_EN_BLUETOOTH) && defined(CONFIG_TARGET_PICO_W)
    s_usb_resume_bt_reg.callback = usb_resume_on_bt_main;
    s_usb_resume_bt_reg.context = nullptr;
    btstack_run_loop_execute_on_main_thread(&s_usb_resume_bt_reg);
#endif
}

/* Diagnostics (Diagnostics/Diagnostics.h), from events the stack sends anyway (no command is
 * sent for them): LE connection parameters, link mode, searches and disconnect reasons. */
static_assert(CONFIG_BLUEPAD32_MAX_DEVICES <= diag::kSlots, "diagnostics slots");
static btstack_packet_callback_registration_t s_diag_hci_cb;

static void diag_hci_handler(uint8_t packet_type, uint16_t channel, uint8_t* packet, uint16_t size)
{
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET)
        return;
    const uint32_t now = to_ms_since_boot(get_absolute_time());
    switch (hci_event_packet_get_type(packet)) {
        case HCI_EVENT_LE_META:
            switch (hci_event_le_meta_get_subevent_code(packet)) {
                case HCI_SUBEVENT_LE_CONNECTION_COMPLETE:
                    if (hci_subevent_le_connection_complete_get_status(packet) == 0) {
                        const uint16_t h = hci_subevent_le_connection_complete_get_connection_handle(packet);
                        const uint16_t iv = hci_subevent_le_connection_complete_get_conn_interval(packet);
                        const uint16_t lat = hci_subevent_le_connection_complete_get_conn_latency(packet);
                        const uint16_t to = hci_subevent_le_connection_complete_get_supervision_timeout(packet);
                        diag::le_parameters(h, iv, lat, to);
                        diag::event(now, "LE connected 0x%04x: interval %u.%02u ms, latency %u, timeout %u ms", h,
                                    iv * 125 / 100, iv * 125 % 100, lat, to * 10);
                    }
                    break;
                case HCI_SUBEVENT_LE_ENHANCED_CONNECTION_COMPLETE_V1:
                    if (hci_subevent_le_enhanced_connection_complete_v1_get_status(packet) == 0) {
                        const uint16_t h = hci_subevent_le_enhanced_connection_complete_v1_get_connection_handle(packet);
                        const uint16_t iv = hci_subevent_le_enhanced_connection_complete_v1_get_conn_interval(packet);
                        const uint16_t lat = hci_subevent_le_enhanced_connection_complete_v1_get_conn_latency(packet);
                        const uint16_t to = hci_subevent_le_enhanced_connection_complete_v1_get_supervision_timeout(packet);
                        diag::le_parameters(h, iv, lat, to);
                        diag::event(now, "LE connected 0x%04x: interval %u.%02u ms, latency %u, timeout %u ms", h,
                                    iv * 125 / 100, iv * 125 % 100, lat, to * 10);
                    }
                    break;
                case HCI_SUBEVENT_LE_CONNECTION_UPDATE_COMPLETE:
                    if (hci_subevent_le_connection_update_complete_get_status(packet) == 0) {
                        const uint16_t h = hci_subevent_le_connection_update_complete_get_connection_handle(packet);
                        const uint16_t iv = hci_subevent_le_connection_update_complete_get_conn_interval(packet);
                        const uint16_t lat = hci_subevent_le_connection_update_complete_get_conn_latency(packet);
                        const uint16_t to = hci_subevent_le_connection_update_complete_get_supervision_timeout(packet);
                        diag::le_parameters(h, iv, lat, to);
                        diag::event(now, "LE updated 0x%04x: interval %u.%02u ms, latency %u, timeout %u ms", h,
                                    iv * 125 / 100, iv * 125 % 100, lat, to * 10);
                    }
                    break;
                default:
                    break;
            }
            break;
        case HCI_EVENT_MODE_CHANGE:
            if (hci_event_mode_change_get_status(packet) == 0) {
                const uint16_t h = hci_event_mode_change_get_handle(packet);
                const uint8_t mode = hci_event_mode_change_get_mode(packet);
                const uint16_t iv = hci_event_mode_change_get_interval(packet);
                diag::link_mode(h, mode, iv);
                diag::event(now, "link 0x%04x: %s mode, interval %u.%03u ms", h,
                            mode == 2 ? "sniff" : mode == 0 ? "active" : mode == 1 ? "hold" : "park",
                            iv * 625 / 1000, iv * 625 % 1000);
            }
            break;
        case HCI_EVENT_INQUIRY_COMPLETE:
            diag::inquiry_complete(now);
            break;
        case GAP_EVENT_ADVERTISING_REPORT:
        case GAP_EVENT_EXTENDED_ADVERTISING_REPORT:
            diag::le_adv_report();
            break;
        case HCI_EVENT_DISCONNECTION_COMPLETE:
            diag::event(now, "link 0x%04x closed, reason 0x%02x",
                        hci_event_disconnection_complete_get_connection_handle(packet),
                        hci_event_disconnection_complete_get_reason(packet));
            break;
        default:
            break;
    }
}

} // namespace bluepad32

/* Bluepad32 diagnostics hooks (patches/bluepad32_diagnostics_hooks.diff). */
extern "C" void uni_diag_on_input_report(struct uni_hid_device_s* d, const uint8_t* report, uint16_t len)
{
    const int slot = uni_hid_device_get_idx_for_instance(d);
    if (slot < 0 || !report || len == 0)
        return;
    if (slot < CONFIG_BLUEPAD32_MAX_DEVICES && d->controller_type == CONTROLLER_TYPE_XBoxOneController &&
        d->hids_cid && report[0] == 1)
        bluepad32::xbox_input[slot].saw_report = true;
    /* Input timing per physical device (each half of a merged Joy-Con pair on its own); Switch
     * subcommand replies (0x21) are not input. */
    if (!(d->controller_type == CONTROLLER_TYPE_SwitchJoyConLeft || d->controller_type == CONTROLLER_TYPE_SwitchJoyConRight ||
          d->controller_type == CONTROLLER_TYPE_SwitchProController) || report[0] != 0x21)
        diag::slot_report(static_cast<size_t>(slot), to_ms_since_boot(get_absolute_time()));
    /* The pads' own report counters: DS4 report 0x11 (6 bits, byte 9), DualSense 0x31 (byte 8). */
    if (d->controller_type == CONTROLLER_TYPE_PS4Controller && report[0] == 0x11 && len >= 10)
        diag::slot_counter(static_cast<size_t>(slot), report[9] >> 2, 6);
    else if (d->controller_type == CONTROLLER_TYPE_PS5Controller && report[0] == 0x31 && len >= 9)
        diag::slot_counter(static_cast<size_t>(slot), report[8], 8);
}

extern "C" void uni_diag_on_device_information(const uint8_t* packet, uint16_t size)
{
    (void)size;
    switch (hci_event_gattservice_meta_get_subevent_code(packet)) {
        case GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_MANUFACTURER_NAME:
            if (gattservice_subevent_device_information_manufacturer_name_get_att_status(packet) == 0)
                diag::device_information(gattservice_subevent_device_information_manufacturer_name_get_con_handle(packet),
                                         "manufacturer", gattservice_subevent_device_information_manufacturer_name_get_value(packet));
            break;
        case GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_MODEL_NUMBER:
            if (gattservice_subevent_device_information_model_number_get_att_status(packet) == 0)
                diag::device_information(gattservice_subevent_device_information_model_number_get_con_handle(packet),
                                         "model", gattservice_subevent_device_information_model_number_get_value(packet));
            break;
        case GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_FIRMWARE_REVISION:
            if (gattservice_subevent_device_information_firmware_revision_get_att_status(packet) == 0)
                diag::device_information(gattservice_subevent_device_information_firmware_revision_get_con_handle(packet),
                                         "firmware", gattservice_subevent_device_information_firmware_revision_get_value(packet));
            break;
        case GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_HARDWARE_REVISION:
            if (gattservice_subevent_device_information_hardware_revision_get_att_status(packet) == 0)
                diag::device_information(gattservice_subevent_device_information_hardware_revision_get_con_handle(packet),
                                         "hardware", gattservice_subevent_device_information_hardware_revision_get_value(packet));
            break;
        case GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_SOFTWARE_REVISION:
            if (gattservice_subevent_device_information_software_revision_get_att_status(packet) == 0)
                diag::device_information(gattservice_subevent_device_information_software_revision_get_con_handle(packet),
                                         "software", gattservice_subevent_device_information_software_revision_get_value(packet));
            break;
        case GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_PNP_ID:
            if (gattservice_subevent_device_information_pnp_id_get_att_status(packet) == 0)
                diag::pnp_id(gattservice_subevent_device_information_pnp_id_get_con_handle(packet),
                             gattservice_subevent_device_information_pnp_id_get_vendor_source_id(packet),
                             gattservice_subevent_device_information_pnp_id_get_vendor_id(packet),
                             gattservice_subevent_device_information_pnp_id_get_product_id(packet),
                             gattservice_subevent_device_information_pnp_id_get_product_version(packet));
            break;
        default:
            break;
    }
}

namespace bluepad32 {

void init(Gamepad(&gamepads)[MAX_GAMEPADS])
{
    for (uint8_t i = 0; i < MAX_GAMEPADS; ++i)
    {
        bt_devices_[i].gamepad = &gamepads[i];
    }

    uni_platform_set_custom(get_driver());
    uni_init(0, nullptr);
    s_diag_hci_cb.callback = &diag_hci_handler;
    hci_add_event_handler(&s_diag_hci_cb);
    /* Which half of a merged Joy-Con pair provides motion. */
    uni_hid_parser_switch_set_pair_imu_side(joycon_settings::get().pair_imu_right);

    led_timer_set_ = true;
    led_timer_.process = check_led_cb;
    led_timer_.context = nullptr;
    btstack_run_loop_set_timer(&led_timer_, LED_CHECK_TIME_MS);
    btstack_run_loop_add_timer(&led_timer_);

    if (gpio_process_cb_ != nullptr) {
        gpio_process_timer_.process = gpio_process_timer_cb;
        gpio_process_timer_.context = nullptr;
        btstack_run_loop_set_timer(&gpio_process_timer_, GPIO_PROCESS_INTERVAL_MS);
        btstack_run_loop_add_timer(&gpio_process_timer_);
    }

    if (s_pico_w_pio_usb_mux_tick != nullptr) {
        s_pico_w_usb_mux_timer_.process = pico_w_usb_mux_timer_cb;
        s_pico_w_usb_mux_timer_.context = nullptr;
        btstack_run_loop_set_timer(&s_pico_w_usb_mux_timer_, 1);
        btstack_run_loop_add_timer(&s_pico_w_usb_mux_timer_);
    }

#if defined(CONFIG_EN_BLUETOOTH) && defined(CONFIG_TARGET_PICO_W)
    s_pairing_watchdog_timer.process = pairing_watchdog_cb;
    s_pairing_watchdog_timer.context = nullptr;
    btstack_run_loop_set_timer(&s_pairing_watchdog_timer, PAIRING_WATCHDOG_MS);
    btstack_run_loop_add_timer(&s_pairing_watchdog_timer);
#endif
}

void run_task(Gamepad(&gamepads)[MAX_GAMEPADS])
{
    init(gamepads);
    /* uni_init has installed the run loop — safe for Core0 USB mux BT calls. */
    s_btstack_run_loop_ready.store(true, std::memory_order_release);
    if (s_bt_quiet_for_usb_pending.load(std::memory_order_acquire)) {
        for (uint8_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; ++i) {
            uni_bt_disconnect_device_safe(i);
        }
        uni_bt_enable_new_connections_safe(false);
        OGXM_LOG("BT: applied deferred USB quiet (pad was plugged during BT bring-up)\n");
    }
    /* The lost alarm wake-up (#146) is fixed in the Pico SDK by the timer patches
     * (Firmware/cmake/patch_libs.cmake), so the run loop sleeps until its next timer again. */
    btstack_run_loop_execute();
}

} // namespace bluepad32 