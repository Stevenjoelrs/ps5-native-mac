#include "minitest.hpp"

#include "../libScePad/Pad.hpp"
#include "prx/libc/include/General.hpp"

#include <array>
#include <cstdint>
#include <cstring>

extern "C" int PadInit_nid_postfix();
extern "C" int PadOpen_nid_postfix(int, int, int, const void*);
extern "C" int PadGetHandle_nid_postfix(int, int, int);
extern "C" int PadClose_nid_postfix(int);
extern "C" int PadReadState_nid_postfix(int, void*);
extern "C" int PadGetControllerInformation_nid_postfix(int, void*);
extern "C" int PadSetVibrationMode_nid_postfix(int, int);

namespace {
struct PadDataProbe {
    std::uint32_t buttons;
    std::uint8_t left, left_y, right, right_y, l2, r2, pad[2];
    float orientation[4];
    float acceleration[3];
    float angular[3];
    std::uint8_t tail[120 - 4 - 8 - 16 - 12 - 12];
};
static_assert(sizeof(PadDataProbe) == 120);
}

TEST(pad_state_and_lifecycle) {
    rt::pad::Reset();
    REQUIRE(PadOpen_nid_postfix(0, 0, 0, nullptr) != 0);
    REQUIRE(PadInit_nid_postfix() == 0);
    REQUIRE(PadOpen_nid_postfix(0, 0, 0, nullptr) == 1);
    REQUIRE(PadGetHandle_nid_postfix(0, 0, 0) == 1);

    rt::pad::State state;
    state.buttons = 0x4000;
    state.left_stick_x = 200;
    state.connected = true;
    state.connected_count = 1;
    state.timestamp = 1234;
    rt::pad::SetState(state);

    PadDataProbe data{};
    REQUIRE(PadReadState_nid_postfix(1, &data) == 0);
    REQUIRE(data.buttons == 0x4000);
    REQUIRE(data.left == 200);
    REQUIRE(data.tail[sizeof(data.tail) - 1] == 0);
    REQUIRE(PadSetVibrationMode_nid_postfix(1, 0) == 0);
    REQUIRE(PadGetControllerInformation_nid_postfix(1, &data) == 0);
    REQUIRE(PadClose_nid_postfix(1) == 0);
    REQUIRE(PadGetHandle_nid_postfix(0, 0, 0) == -2137915384);
}
