// SPDX-License-Identifier: GPL-2.0-only
#include "EncoderPolicy.hpp"
#include "TestMain.hpp"

using namespace AgcDriver::Metal;

namespace {
RenderPassKey Pass(std::uint64_t color, std::uint64_t depth = 0) {
    RenderPassKey k;
    k.colors[0].texture = color;
    k.depth.texture = depth;
    k.width = 1920;
    k.height = 1080;
    return k;
}
ResourceUse Tex(std::uint64_t id, bool write = false) { return {id, true, 0, UINT64_MAX, write}; }
ResourceUse Buf(std::uint64_t piece, std::uint64_t b, std::uint64_t e, bool write = false) { return {piece, false, b, e, write}; }
}

TEST(encoder_render_pass_stays_open_for_same_attachments) {
    EncoderPolicy p;
    auto s = p.Draw(Pass(100, 200), {Tex(1)});
    CHECK(s.begin == EncoderKind::Render && !s.endCurrent);
    CHECK(s.actions[0].has_value() && s.actions[0]->load == Mtl::LoadActionLoad && s.actions[0]->store == Mtl::StoreActionStore);
    CHECK(s.actions[8].has_value());
    s = p.Draw(Pass(100, 200), {Tex(2), Buf(5, 0, 64)});
    CHECK(s.begin == EncoderKind::None && !s.endCurrent);  // same encoder: no tile store/load
    s = p.Draw(Pass(101, 200), {Tex(2)});
    CHECK(s.begin == EncoderKind::Render && s.endCurrent);
}

TEST(encoder_clear_and_discard_load_actions) {
    EncoderPolicy p;
    ClearValue cv;
    cv.color = {0.0, 0.5, 1.0, 1.0};
    p.NoteClear(100, cv);
    p.NoteDiscard(200);
    auto s = p.Draw(Pass(100, 200), {});
    CHECK(s.actions[0]->load == Mtl::LoadActionClear);
    CHECK(s.actions[0]->clear->color[1] == 0.5);
    CHECK(s.actions[8]->load == Mtl::LoadActionDontCare);
    // A clear noted while the pass is open starts a new pass for it.
    p.NoteClear(100, cv);
    s = p.Draw(Pass(100, 200), {});
    CHECK(s.begin == EncoderKind::Render && s.endCurrent);
    CHECK(s.actions[0]->load == Mtl::LoadActionClear);
    s = p.Draw(Pass(100, 200), {});
    CHECK(s.begin == EncoderKind::None);
}

TEST(encoder_msaa_resolve_store) {
    EncoderPolicy p;
    auto k = Pass(100);
    k.samples = 4;
    k.colors[0].resolve = 300;
    auto s = p.Draw(k, {});
    CHECK(s.actions[0]->store == Mtl::StoreActionStoreAndMultisampleResolve);
}

TEST(encoder_feedback_loop_is_refused) {
    EncoderPolicy p;
    CHECK_THROWS(p.Draw(Pass(100), {Tex(100)}));
}

TEST(encoder_fence_chain_spans_command_buffers) {
    EncoderPolicy p;
    auto s = p.Dispatch({Buf(1, 0, 256, true)});  // encoder 1
    CHECK(s.begin == EncoderKind::Compute && s.encoder == 1u && s.waitForEncoders.empty());
    s = p.Draw(Pass(100), {Buf(1, 0, 256)});      // encoder 2 waits for 1
    CHECK(s.endCurrent && s.endingEncoder == 1u && s.encoder == 2u);
    CHECK(s.waitForEncoders == std::vector<std::uint64_t>{1});
    s = p.Close();                                // end of command buffer A
    CHECK(s.endCurrent && s.endingEncoder == 2u);
    // Command buffer B, while A may still run: the fence chain continues (review G-0: submission
    // order is not enough for untracked resources).
    s = p.Blit({Buf(7, 0, 64, true)});
    CHECK(s.encoder == 3u);
    CHECK(s.waitForEncoders == std::vector<std::uint64_t>{2});
    p.Close();
    p.Retire(3);                                  // A and B completed
    s = p.Dispatch({Buf(1, 0, 256)});
    CHECK(s.waitForEncoders.empty());
    CHECK_THROWS(p.Retire(99));
}

TEST(encoder_render_pass_dependency_splits_instead_of_barrier) {
    EncoderPolicy p;
    auto s = p.Draw(Pass(100), {Buf(4, 0, 64, true)});  // fragment storage write
    s = p.Draw(Pass(100), {Buf(4, 0, 64)});             // later draw reads it: no fragment->X barrier exists
    CHECK(s.begin == EncoderKind::Render && s.endCurrent);
    CHECK(s.waitForEncoders == std::vector<std::uint64_t>{1});
    s = p.Draw(Pass(100), {Buf(5, 0x1000, 0x1040)});    // read only, other guest bytes
    CHECK(s.begin == EncoderKind::None);
    s = p.Draw(Pass(100), {Buf(5, 0x1000, 0x1040, true)});  // overwrites what an earlier draw read (WAR)
    CHECK(s.begin == EncoderKind::Render);
}

TEST(encoder_compute_barriers_inside_one_encoder) {
    EncoderPolicy p;
    auto s = p.Dispatch({Buf(1, 0, 256, true)});
    s = p.Dispatch({Buf(1, 512, 1024, true)});  // disjoint: concurrent
    CHECK(s.begin == EncoderKind::None && !s.memoryBarrier);
    s = p.Dispatch({Buf(1, 128, 256)});         // reads what dispatch 1 wrote
    CHECK(s.begin == EncoderKind::None && s.memoryBarrier && s.barrierBuffers && !s.barrierTextures);
    s = p.Dispatch({Tex(9, true)});
    CHECK(!s.memoryBarrier);
    s = p.Dispatch({Tex(9)});
    CHECK(s.memoryBarrier && s.barrierTextures);
}

TEST(encoder_blits_split_on_dependency) {
    EncoderPolicy p;
    auto s = p.Blit({Buf(1, 0, 64, true), Buf(2, 0x100, 0x140)});
    s = p.Blit({Buf(3, 0x200, 0x240, true), Buf(4, 0x300, 0x340)});
    CHECK(s.begin == EncoderKind::None);
    s = p.Blit({Buf(5, 0x400, 0x440, true), Buf(1, 0, 64)});  // reads the first copy's destination
    CHECK(s.begin == EncoderKind::Blit && s.endCurrent);
    CHECK(s.waitForEncoders == std::vector<std::uint64_t>{1});
    s = p.Close();
    CHECK(s.endCurrent);
    CHECK(p.Open() == EncoderKind::None);
}

// Review G-1: guest-memory uses are guest address ranges, and canonical windows overlap by `stride`
// (plus dedicated windows), so the same guest bytes are reachable through two different window
// buffers. Conflicts compared the window id first, so a write through one window and a read of the
// same bytes through another got no barrier (RAW race inside a concurrent compute encoder, no split in
// a render pass, no new blit encoder). Guest uses now conflict by address alone.
TEST(encoder_guest_bytes_conflict_across_aliasing_windows) {
    EncoderPolicy p;
    auto s = p.Dispatch({Buf(1, 0x4000000, 0x4000100, true)});   // writes through window 1
    s = p.Dispatch({Buf(2, 0x4000080, 0x4000090)});               // reads the same bytes through window 2
    CHECK(s.memoryBarrier && s.barrierBuffers);
    s = p.Close();
    s = p.Blit({Buf(1, 0x8000000, 0x8000040, true)});
    s = p.Blit({Buf(3, 0x8000000, 0x8000040)});
    CHECK(s.begin == EncoderKind::Blit && s.endCurrent);
    s = p.Draw(Pass(100), {Buf(1, 0x9000000, 0x9000040, true)});
    s = p.Draw(Pass(100), {Buf(4, 0x9000020, 0x9000030)});
    CHECK(s.begin == EncoderKind::Render && s.endCurrent);
}

// Non-guest device buffers (the LDS-overflow scratch) are compared by resource id and need a buffer
// barrier; they never alias guest bytes or textures.
TEST(encoder_host_buffers_conflict_by_id_with_buffer_scope) {
    EncoderPolicy p;
    const ResourceUse scratchA{77, false, 0, UINT64_MAX, true, true};
    const ResourceUse scratchB{78, false, 0, UINT64_MAX, true, true};
    auto s = p.Dispatch({scratchA});
    s = p.Dispatch({scratchB});
    CHECK(!s.memoryBarrier);
    s = p.Dispatch({Buf(9, 0, UINT64_MAX)});  // guest bytes: not the scratch
    CHECK(!s.memoryBarrier);
    s = p.Dispatch({scratchA});
    CHECK(s.memoryBarrier && s.barrierBuffers && !s.barrierTextures);
}

// Review G-1: render encoders updated their fence after the fragment stage only; storage writes of
// vertex/object/mesh work with no fragment work were not covered by the chain.
TEST(encoder_render_fence_covers_every_writing_stage) {
    CHECK((RenderFenceUpdateStages & Mtl::RenderStageVertex) != 0);
    CHECK((RenderFenceUpdateStages & Mtl::RenderStageObject) != 0);
    CHECK((RenderFenceUpdateStages & Mtl::RenderStageMesh) != 0);
    CHECK((RenderFenceUpdateStages & Mtl::RenderStageFragment) != 0);
    CHECK((RenderFenceWaitStages & Mtl::RenderStageVertex) != 0);
    CHECK((RenderFenceWaitStages & Mtl::RenderStageFragment) == 0);  // earliest readers only
}
