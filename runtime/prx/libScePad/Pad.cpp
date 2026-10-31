#include "Pad.hpp"

#include "prx/libc/include/General.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {
constexpr int kInvalidArgument = -2137915391;     // 0x80920001
constexpr int kInvalidHandle = -2137915389;       // 0x80920003
constexpr int kNotInitialized = -2137915387;      // 0x80920005
constexpr int kNoHandle = -2137915384;            // 0x80920008
constexpr int kHandle = 1;

struct PadControllerInformation {
    float touch_pixel_density;
    std::uint16_t touch_resolution_x;
    std::uint16_t touch_resolution_y;
    std::uint8_t stick_dead_zone_left;
    std::uint8_t stick_dead_zone_right;
    std::uint8_t connection_type;
    std::uint8_t connected_count;
    bool connected;
    int device_class;
    std::uint8_t reserve[8];
};

struct PadLightBarParam { std::uint8_t r, g, b, reserve; };
struct PadVibrationParam { std::uint8_t large_motor, small_motor; };
struct PadTriggerEffectCommand { std::uint32_t mode; std::uint8_t reserve[4]; std::uint8_t data[48]; };
struct PadTriggerEffectParam { std::uint8_t trigger_mask; std::uint8_t reserve[7]; PadTriggerEffectCommand command[2]; };
struct PadTriggerEffectStateInformation { std::int32_t state[2]; };

struct PadTouch { std::uint16_t x, y; std::uint8_t id, reserve[3]; };
struct PadTouchData { std::uint8_t touch_num, reserve[3]; std::uint32_t reserve1; PadTouch touch[2]; };
struct PadData {
    std::uint32_t buttons;
    std::uint8_t left_stick_x, left_stick_y, right_stick_x, right_stick_y;
    std::uint8_t analog_buttons_l2, analog_buttons_r2, padding[2];
    float orientation_x, orientation_y, orientation_z, orientation_w;
    float acceleration_x, acceleration_y, acceleration_z;
    float angular_velocity_x, angular_velocity_y, angular_velocity_z;
    PadTouchData touch_data;
    bool connected;
    std::uint64_t timestamp;
    std::uint32_t extension_unit_data_extension_unit_id;
    std::uint8_t extension_unit_data_reserve[1];
    std::uint8_t extension_unit_data_data_length;
    std::uint8_t extension_unit_data_data[10];
    std::uint8_t connected_count;
    std::uint8_t reserve[2];
    std::uint8_t device_unique_data_len;
    std::uint8_t device_unique_data[12];
};

static_assert(sizeof(PadControllerInformation) == 28);
static_assert(sizeof(PadTriggerEffectParam) == 120);
static_assert(sizeof(PadTriggerEffectStateInformation) == 8);
static_assert(sizeof(PadData) == 120);

std::mutex g_mutex;
rt::pad::State g_state;
bool g_override = false;  // set by SetState (tests); disables live host polling until Reset
bool g_initialized = false;
bool g_open = false;
PadVibrationParam g_vibration{};
PadLightBarParam g_lightbar{};
PadTriggerEffectStateInformation g_trigger_state{};

// Live input is used unless a test called SetState, or APS5_HOST_INPUT=0.
// Caller holds g_mutex.
rt::pad::State Live() {
    static const bool disabled = [] { const char* e = std::getenv("APS5_HOST_INPUT"); return e && e[0] == '0'; }();
    if (g_override || disabled) return g_state;
    rt::pad::State s = rt::pad::PollHost(g_state);
    s.timestamp = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    return s;
}

int CheckHandle(int handle) {
    if (!g_initialized) return kNotInitialized;
    if (!g_open || handle != kHandle) return kInvalidHandle;
    return 0;
}
}  // namespace

namespace rt::pad {
__attribute__((weak)) State PollHost(const State& base) { return base; }
__attribute__((weak)) void ApplyVibration(std::uint8_t, std::uint8_t) {}
void SetState(const State& state) { std::lock_guard lock(g_mutex); g_state = state; g_override = true; }
State GetState() { std::lock_guard lock(g_mutex); return g_state; }
void Reset() {
    std::lock_guard lock(g_mutex);
    g_state = State{};
    g_override = false;
    g_initialized = false;
    g_open = false;
    g_vibration = {};
    g_lightbar = {};
    g_trigger_state = {};
}
}  // namespace rt::pad

extern "C" {

int APS5_VABI PadInit_nid_postfix() {
    std::lock_guard lock(g_mutex);
    g_initialized = true;
    return 0;
}

int APS5_VABI PadOpen_nid_postfix(int user_id, int type, int index, const void* param) {
    (void)user_id; (void)type; (void)index; (void)param;
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return kNotInitialized;
    if (g_open) return kHandle;
    g_open = true;
    return kHandle;
}

int APS5_VABI PadGetHandle_nid_postfix(int user_id, int type, int index) {
    (void)user_id; (void)type; (void)index;
    std::lock_guard lock(g_mutex);
    if (!g_initialized) return kNotInitialized;
    return g_open ? kHandle : kNoHandle;
}

int APS5_VABI PadClose_nid_postfix(int handle) {
    std::lock_guard lock(g_mutex);
    const int error = CheckHandle(handle);
    if (error) return error;
    g_open = false;
    return 0;
}

int APS5_VABI PadResetOrientation_nid_postfix(int handle) {
    std::lock_guard lock(g_mutex);
    return CheckHandle(handle);
}

int APS5_VABI PadGetControllerInformation_nid_postfix(int handle, void* out) {
    std::lock_guard lock(g_mutex);
    const int error = CheckHandle(handle);
    if (error) return error;
    if (!out) return kInvalidArgument;
    auto* info = static_cast<PadControllerInformation*>(out);
    std::memset(info, 0, sizeof(*info));
    info->touch_pixel_density = 44.86f;
    info->touch_resolution_x = 1920;
    info->touch_resolution_y = 943;
    info->stick_dead_zone_left = 31;
    info->stick_dead_zone_right = 31;
    const rt::pad::State live = Live();
    info->connected = live.connected;
    info->connected_count = live.connected_count;
    return 0;
}

int APS5_VABI PadReadState_nid_postfix(int handle, void* out) {
    std::lock_guard lock(g_mutex);
    const int error = CheckHandle(handle);
    if (error) return error;
    if (!out) return kInvalidArgument;
    const rt::pad::State g_state = Live();
    auto* data = static_cast<PadData*>(out);
    std::memset(data, 0, sizeof(*data));
    data->buttons = g_state.buttons;
    data->left_stick_x = g_state.left_stick_x;
    data->left_stick_y = g_state.left_stick_y;
    data->right_stick_x = g_state.right_stick_x;
    data->right_stick_y = g_state.right_stick_y;
    data->analog_buttons_l2 = g_state.analog_l2;
    data->analog_buttons_r2 = g_state.analog_r2;
    data->orientation_w = 1.0f;
    data->acceleration_y = 1.0f;
    data->connected = g_state.connected;
    data->connected_count = g_state.connected_count;
    data->timestamp = g_state.timestamp;
    return 0;
}

int APS5_VABI PadSetVibration_nid_postfix(int handle, const void* param) {
    PadVibrationParam v{};
    {
        std::lock_guard lock(g_mutex);
        const int error = CheckHandle(handle);
        if (error) return error;
        if (!param) return kInvalidArgument;
        v = g_vibration = *static_cast<const PadVibrationParam*>(param);
    }
    static std::atomic<unsigned> calls{0};
    if (const unsigned n = ++calls; n <= 8 || (n & (n - 1)) == 0)
        std::fprintf(stderr, "[pad] scePadSetVibration #%u large %u small %u\n", n, v.large_motor, v.small_motor);
    rt::pad::ApplyVibration(v.large_motor, v.small_motor);  // outside g_mutex: the host side may block briefly
    return 0;
}

int APS5_VABI PadSetTriggerEffect_nid_postfix(int handle, const void* param) {
    std::lock_guard lock(g_mutex);
    const int error = CheckHandle(handle);
    if (error) return error;
    return param ? 0 : kInvalidArgument;
}

int APS5_VABI PadGetTriggerEffectState_nid_postfix(int handle, void* out) {
    std::lock_guard lock(g_mutex);
    const int error = CheckHandle(handle);
    if (error) return error;
    if (!out) return kInvalidArgument;
    *static_cast<PadTriggerEffectStateInformation*>(out) = g_trigger_state;
    return 0;
}

int APS5_VABI PadResetLightBar_nid_postfix(int handle) {
    std::lock_guard lock(g_mutex);
    const int error = CheckHandle(handle);
    if (error) return error;
    g_lightbar = {};
    return 0;
}

int APS5_VABI PadSetLightBar_nid_postfix(int handle, const void* param) {
    std::lock_guard lock(g_mutex);
    const int error = CheckHandle(handle);
    if (error) return error;
    if (!param) return kInvalidArgument;
    g_lightbar = *static_cast<const PadLightBarParam*>(param);
    return 0;
}

int APS5_VABI PadSetVibrationMode_nid_postfix(int handle, int mode) {
    (void)mode;
    std::lock_guard lock(g_mutex);
    return CheckHandle(handle);
}

}  // extern "C"

// Sony's Pad NIDs are explicit exports rather than hashes of these short host
// helper names. Keep the aliases beside the implementation so the Mach-O and
// ELF export scanners register the exact title-facing symbols.
APS5_EXPORT("W2G-yoyMF5U", PadSetVibrationMode_nid_postfix);
APS5_EXPORT("xk0AcarP3V4", PadOpen_nid_postfix);
APS5_EXPORT("6ncge5+l5Qs", PadClose_nid_postfix);
APS5_EXPORT("rIZnR6eSpvk", PadResetOrientation_nid_postfix);
APS5_EXPORT("yFVnOdGxvZY", PadSetVibration_nid_postfix);
APS5_EXPORT("2JgFB2n9oUM", PadSetTriggerEffect_nid_postfix);
APS5_EXPORT("RR4novUEENY", PadSetLightBar_nid_postfix);
APS5_EXPORT("DscD1i9HX1w", PadResetLightBar_nid_postfix);
APS5_EXPORT("hv1luiJrqQM", PadInit_nid_postfix);
APS5_EXPORT("znaWI0gpuo8", PadGetTriggerEffectState_nid_postfix);
APS5_EXPORT("YndgXqQVV7c", PadReadState_nid_postfix);
APS5_EXPORT("gjP9-KQzoUk", PadGetControllerInformation_nid_postfix);
APS5_EXPORT("u1GRHp+oWoY", PadGetHandle_nid_postfix);
