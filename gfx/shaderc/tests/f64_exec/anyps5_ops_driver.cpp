// SPDX-License-Identifier: GPL-2.0-only
//
// Runs the MSL kernel shaderc emitted for tests/spvasm/float64_anyps5_ops.spvasm (float64 lowered
// to the soft-f64 library) on the host and compares every output word with the same computation
// done in host IEEE double. This checks the lowering end to end: which library function each
// SPIR-V instruction became, operand order, unordered-compare negation, integer coercions, the
// FrexpStruct split and the stub splice, on the exact MSL text that goes to xcrun metal.
#include <cmath>
#include <cinttypes>
#include <cstdio>
#include <random>

#include GENERATED_MSL

namespace {

std::uint64_t Bits(double d) { std::uint64_t b; std::memcpy(&b, &d, 8); return b; }
double Dbl(std::uint64_t b) { double d; std::memcpy(&d, &b, 8); return d; }
bool IsNan(std::uint64_t b) { return (b & 0x7fffffffffffffffull) > 0x7ff0000000000000ull; }

// GLSL NMin/NMax (and the library's FMin/FMax, which GLSL leaves undefined for NaN): a NaN operand
// is ignored, signaling or not. std::fmin follows IEEE 754-2008 minNum and turns an sNaN into NaN.
double NMin(double x, double y) { return std::isnan(x) ? y : (std::isnan(y) ? x : std::fmin(x, y)); }
double NMax(double x, double y) { return std::isnan(x) ? y : (std::isnan(y) ? x : std::fmax(x, y)); }

struct Expected {
    std::uint64_t mant;
    std::uint32_t exp, toi, tou;
};

__attribute__((noinline)) Expected Reference(std::uint64_t ua, std::uint64_t ub) {
    const double a = Dbl(ua), b = Dbl(ub);
    const double sum = a + b;
    const double diff = sum - 1.0;
    const double prod = diff * b;
    const double quot = prod / 3.0;
    const double neg = -quot;
    const bool lt = a < b;
    const bool ne = !(neg == a);  // OpFUnordNotEqual
    const double sel = (lt && ne) ? neg : quot;
    const float f32 = static_cast<float>(sel);
    const double back = static_cast<double>(f32);
    const std::uint32_t ia = static_cast<std::uint32_t>(ua);
    const double fromi = static_cast<double>(static_cast<std::int32_t>(ia));
    const double fromu = static_cast<double>(ia);
    const std::int32_t toi = static_cast<std::int32_t>(fromi);
    const std::uint32_t tou = static_cast<std::uint32_t>(fromu);
    const double ab = std::fabs(back);
    const double sq = std::sqrt(ab);
    const double fl = std::floor(sq);
    const double tr = std::trunc(fl);
    const double fr = tr - std::floor(tr);
    const double fm = std::fma(fr, a, b);
    const double mn = NMin(fm, b);
    const double mx = NMax(mn, a);
    const double ld = std::ldexp(mx, -3);
    int e = 0;
    const double mant = std::frexp(ld, &e);
    if (std::isnan(ld) || std::isinf(ld)) e = 0;
    return {Bits(mant), static_cast<std::uint32_t>(e), static_cast<std::uint32_t>(toi), tou};
}

}

int main() {
    std::mt19937_64 rng(1234);
    const double edges[] = {0.0, -0.0, 1.0, -1.0, 0.5, 3.0, -3.0, 1e-310, -1e-310, 1e300, -1e300, 2.5, 7.75, 1e10, -123456.789,
                            INFINITY, -INFINITY, NAN, 4.9e-324, 1.7976931348623157e308, 0.1, 1.0 / 3.0};
    long checks = 0, failures = 0;
    const auto run = [&](std::uint64_t ua, std::uint64_t ub) {
        uint2 storage[16] = {};
        storage[0] = as_type<uint2>(ua);
        storage[1] = as_type<uint2>(ub);
        spvDescriptorSetBuffer0 set;
        void* base = storage;
        static_assert(sizeof(set) == sizeof(void*), "argument buffer layout");
        std::memcpy(&set, &base, sizeof base);
        anyps5_float64_anyps5_ops(set);
        const Expected want = Reference(ua, ub);
        const std::uint64_t mant = as_type<std::uint64_t>(storage[0]);
        bool ok = IsNan(want.mant) ? IsNan(mant) : mant == want.mant;
        ok = ok && storage[2].x == want.exp && storage[2].y == want.toi && storage[3].x == want.tou && storage[3].y == 9u;
        ok = ok && as_type<std::uint64_t>(storage[4]) == 0x123456789ull;
        ++checks;
        if (!ok) {
            if (failures < 20) {
                std::fprintf(stderr, "FAIL a=0x%016" PRIx64 " b=0x%016" PRIx64 ": mant 0x%016" PRIx64 " want 0x%016" PRIx64 ", exp %u/%u toi %u/%u tou %u/%u\n",
                             ua, ub, mant, want.mant, storage[2].x, want.exp, storage[2].y, want.toi, storage[3].x, want.tou);
            }
            ++failures;
        }
    };
    for (double a : edges) for (double b : edges) run(Bits(a), Bits(b));
    std::uniform_real_distribution<double> wide(-1e6, 1e6);
    for (int i = 0; i < 200000; ++i) {
        run(Bits(wide(rng)), Bits(wide(rng)));
        run(rng(), rng());
        const double a = std::ldexp(wide(rng), int(rng() % 200) - 100);
        run(Bits(a), Bits(std::nextafter(a, 0.0)));
    }
    std::printf("f64 exec (float64_anyps5_ops): %ld runs, %ld failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
