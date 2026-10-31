// GX-EARLY-RETIRE (perf), EarlyRetireDraw: retire a draw packet that cannot change memory before Driver::draw translates it.
// SPDX-License-Identifier: GPL-2.0-only
//
// GX-NOEFFECT-DRAW (device/MetalDevice.cpp) retires draws without attachment stores and without stage stores (UE's
// occlusion-query boxes and other depth-tested, write-less draws, about a fifth of the gameplay draws), but only
// after Driver::draw materialized their stages and the device planned them. The command processor thread pays most
// of a draw's cost for them. Here the same decision is taken before Driver::draw (core/EarlyRetire.hpp has the
// design): registers, then AnyPS5's register decode and the device's HTILE records for the attachments, then the
// store property of the vertex and pixel programs learned from earlier full-path draws of the same programs (guest
// entry address + code hash). Unknown programs, and anything else in doubt, keep the full path.
//
// A retired packet still records the queued labels the full path records before its device draw (lockForDraw ->
// recordLabelsForPacket), bumps the device counters the late retirement bumps (Metal::EarlyRetire::NoteRetired),
// is traced as a drawn draw (verdict Drawn, like the late retirement) and is counted as recorded work by the packet
// loop like every draw packet.
//
// APS5_NO_EARLY_RETIRE=1: off (every draw takes the full path; GX-NOEFFECT-DRAW still retires late).
// APS5_VERIFY_EARLY_RETIRE=1: decide early, run the full path anyway and check that GX-NOEFFECT-DRAW retires every
// draw the early rule would have retired; disagreements are logged ([early-retire] VERIFY MISMATCH) and counted.
// Every 10 s: '[early-retire] N draws ...'.
#pragma once

#include "EarlyRetire.hpp"  // core/: ProgramKey, LateObservation

#include <cstddef>
#include <cstdint>

namespace AgcDriver {
struct QueueState;
}

namespace AgcDriver::DriverDetail {

struct Submission;

namespace EarlyRetireDraw {

// APS5_NO_EARLY_RETIRE unset, GX-NOEFFECT-DRAW on, no draw-shader dump (APS5_DUMP_DRAW_SHADERS / _SLOT1) requested.
bool Enabled();
// APS5_VERIFY_EARLY_RETIRE.
bool VerifyMode();

struct Decision {
    bool evaluated = false;  // registers, decode and attachments allow it: the program keys are valid
    bool retire = false;     // and both programs are known not to store
    Metal::EarlyRetire::ProgramKey vertex;
    Metal::EarlyRetire::ProgramKey fragment;
};

// The early decision for the draw packet `opcode` at the queue's current register state. Never throws: a decode or
// program lookup that throws is a draw the full path handles (and reports) itself.
Decision Evaluate(const QueueState& queue, const Submission& submission, std::uint32_t opcode);

// The full path ran for an evaluated draw with the device observation armed: learn the programs' store property and,
// for a draw the early rule would have retired (verify mode), check the late rule agreed.
void Observe(const Decision& decision, const Metal::EarlyRetire::LateObservation& late, std::uint64_t submissionSerial, std::size_t cursor) noexcept;

// A draw packet retired early.
void CountRetired();

// The '[early-retire]' line, at most every 10 s.
void Report();

}

}
