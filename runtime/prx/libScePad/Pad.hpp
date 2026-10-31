#pragma once

#include <cstdint>

namespace rt::pad {

struct State {
    std::uint32_t buttons = 0;
    std::uint8_t left_stick_x = 128;
    std::uint8_t left_stick_y = 128;
    std::uint8_t right_stick_x = 128;
    std::uint8_t right_stick_y = 128;
    std::uint8_t analog_l2 = 0;
    std::uint8_t analog_r2 = 0;
    bool connected = false;
    std::uint8_t connected_count = 0;
    std::uint64_t timestamp = 0;
};

void SetState(const State& state);
State GetState();
void Reset();

// Merges live host input (GameController/keyboard) over `base`. PadInput.mm provides the
// real one in the launcher; Pad.cpp carries a weak pass-through for test binaries.
State PollHost(const State& base);

// scePadSetVibration motor levels (0..255, large = low-frequency/left, small = high-frequency/right) to the host
// controller. PadInput.mm implements it in the launcher (GCController haptics); Pad.cpp carries a weak no-op.
void ApplyVibration(std::uint8_t large, std::uint8_t small);

}  // namespace rt::pad
