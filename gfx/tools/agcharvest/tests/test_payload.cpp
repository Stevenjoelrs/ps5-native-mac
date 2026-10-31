// Synthetic UE/AGC payloads (hand-built, no game data): layout, relative pointer resolution, program address
// patch, refusals; LZ4 block round trips.
// SPDX-License-Identifier: GPL-2.0-only
#include "AgcPayload.hpp"
#include "Harvest.hpp"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace agcharvest;

static int failures = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

template <typename T> static void Put(std::vector<std::byte>& b, std::size_t at, T v) { if (b.size() < at + sizeof(T)) b.resize(at + sizeof(T)); std::memcpy(b.data() + at, &v, sizeof(T)); }
template <typename T> static T Get(const std::vector<std::byte>& b, std::size_t at) { T v; std::memcpy(&v, b.data() + at, sizeof(T)); return v; }

static std::string Code(const std::function<void()>& f) {
    try { f(); } catch (const PayloadError& e) { return e.code; }
    return "";
}

// A compute payload: prefix of `prefix` bytes, header 0xa0 bytes: fixed 0x60, specials at 0x60 (0x30 bytes),
// sh registers at 0x90 (2 regs: COMPUTE_PGM_LO/HI with entry offset 0x100).
static std::vector<std::byte> ComputePayload(std::size_t prefix, std::uint32_t entryLo = 1, std::uint32_t loReg = 0x20c) {
    const std::uint32_t headerSize = 0xa0, codeSize = 0x200;
    std::vector<std::byte> b(prefix + 16 + headerSize + codeSize + 21, std::byte{0});
    Put<std::uint64_t>(b, prefix, headerSize);
    Put<std::uint64_t>(b, prefix + 8, codeSize);
    const auto h = prefix + 16;
    Put<std::uint32_t>(b, h + 0, AgcFileHeader);
    Put<std::uint32_t>(b, h + 4, AgcVersion);
    Put<std::uint64_t>(b, h + 0x20, 0x90 - 0x20);  // sh_registers, relative to the field
    Put<std::uint64_t>(b, h + 0x28, 0x60 - 0x28);  // specials
    Put<std::uint32_t>(b, h + 0x40, headerSize);
    Put<std::uint32_t>(b, h + 0x44, codeSize);
    Put<std::uint8_t>(b, h + 0x5a, 0);   // Cs
    Put<std::uint8_t>(b, h + 0x5c, 2);   // num_sh_registers
    Put<std::uint32_t>(b, h + 0x90, loReg);
    Put<std::uint32_t>(b, h + 0x94, entryLo);       // entry offset >> 8
    Put<std::uint32_t>(b, h + 0x98, loReg + 1);
    Put<std::uint32_t>(b, h + 0x9c, 0x12345600u);   // high bits of the hi register are kept
    for (std::uint32_t w = 0; w < codeSize / 4; ++w) Put<std::uint32_t>(b, h + headerSize + 4 * w, 0xbf800000u + w);
    Put<std::int32_t>(b, b.size() - 4, 17);
    return b;
}

static std::vector<std::byte> Lz4Literals(const std::vector<std::byte>& raw) {
    // a valid LZ4 block made of one literal run (+ a match test below)
    std::vector<std::byte> out;
    std::size_t n = raw.size();
    out.push_back(std::byte{0xf0});
    std::size_t rest = n - 15;
    while (rest >= 255) { out.push_back(std::byte{255}); rest -= 255; }
    out.push_back(static_cast<std::byte>(rest));
    out.insert(out.end(), raw.begin(), raw.end());
    return out;
}

int main() {
    for (const std::size_t prefix : {40u, 48u, 112u, 220u}) {
        const auto payload = ComputePayload(prefix);
        const auto s = ParsePayload(payload);
        CHECK(s.headerOffset == prefix + 16);
        CHECK(s.type == 0);
        CHECK(s.header.size() == 0xa0);
        CHECK(s.code.size() == 0x80);
        CHECK(s.code[0] == 0xbf800000u && s.code[0x7f] == 0xbf80007fu);
        CHECK(Get<std::uint64_t>(s.header, 0x20) == FakeHeaderAddress + 0x90);
        CHECK(Get<std::uint64_t>(s.header, 0x28) == FakeHeaderAddress + 0x60);
        CHECK(Get<std::uint64_t>(s.header, 0x08) == 0);  // null user data stays null
        CHECK(Get<std::uint64_t>(s.header, 0x10) == FakeCodeAddress);
        const auto entry = FakeCodeAddress + 0x100;
        CHECK(Get<std::uint32_t>(s.header, 0x94) == static_cast<std::uint32_t>(entry >> 8));
        CHECK(Get<std::uint32_t>(s.header, 0x9c) == (0x12345600u | static_cast<std::uint32_t>((entry >> 40) & 0xff)));
    }
    // refusals
    {
        auto p = ComputePayload(40);
        Put<std::uint64_t>(p, 40 + 8, 0x204);
        CHECK(Code([&] { ParsePayload(p); }) == "size-mismatch");
    }
    {
        auto p = ComputePayload(40);
        Put<std::uint32_t>(p, 56 + 4, 0x17);
        CHECK(Code([&] { ParsePayload(p); }) == "no-agc-header");
    }
    {
        auto p = ComputePayload(40, 1, 0x20c);
        Put<std::uint32_t>(p, 56 + 0x98, 0x999);  // hi register missing
        CHECK(Code([&] { ParsePayload(p); }) == "program-address");
    }
    {
        auto p = ComputePayload(40);
        Put<std::uint64_t>(p, 56 + 0x28, 0x1000);  // specials outside the header
        CHECK(Code([&] { ParsePayload(p); }) == "bad-pointer");
    }
    {
        auto p = ComputePayload(40);
        p.resize(56 + 0xa0 + 0x100);
        CHECK(Code([&] { ParsePayload(p); }) == "truncated");
    }
    // LZ4: literal-only block, and a block with an overlapping match (RLE)
    {
        const auto raw = ComputePayload(48);
        const auto block = Lz4Literals(raw);
        CHECK(Lz4BlockDecompress(block, raw.size()) == raw);
        CHECK(Code([&] { Lz4BlockDecompress(block, raw.size() + 1); }) == "lz4");
        std::vector<std::byte> rle{std::byte{0x1f}, std::byte{0xab}, std::byte{0x01}, std::byte{0x00}, std::byte{0x05}, std::byte{0x10}, std::byte{0xcd}};
        const auto out = Lz4BlockDecompress(rle, 1 + 24 + 1);
        CHECK(out.size() == 26 && out[0] == std::byte{0xab} && out[24] == std::byte{0xab} && out[25] == std::byte{0xcd});
        std::vector<std::byte> bad{std::byte{0x10}, std::byte{0x11}, std::byte{0x05}, std::byte{0x00}};
        CHECK(Code([&] { Lz4BlockDecompress(bad, 10); }) == "lz4");
    }
    // error buckets
    CHECK(ClassifyRecompileError("Unsupported instruction V_FOO") == "unsupported-opcode");
    CHECK(ClassifyRecompileError("s_swappc_b64 with a computed target") == "indirect-branch");
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
