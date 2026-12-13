#include <doctest/doctest.h>

#include <cmath>

#include "wp/bitstream.h"

using namespace wp;

TEST_CASE("bit fields round-trip in order") {
    BitWriter w;
    w.writeBits(5, 3);
    w.writeBool(true);
    w.writeU16(0xBEEF);
    w.writeU32(0xDEADBEEF);
    w.writeU64(0x0123456789ABCDEFull);
    w.writeFloat(-3.25f);
    w.writeString("Sanctuary Hills");
    auto bytes = w.finish();

    BitReader r(bytes);
    CHECK(r.readBits(3) == 5);
    CHECK(r.readBool());
    CHECK(r.readU16() == 0xBEEF);
    CHECK(r.readU32() == 0xDEADBEEF);
    CHECK(r.readU64() == 0x0123456789ABCDEFull);
    CHECK(r.readFloat() == -3.25f);
    CHECK(r.readString() == "Sanctuary Hills");
    CHECK_FALSE(r.overflowed());
}

TEST_CASE("quantized floats stay within one step and clamp") {
    for (float v : {-2048.0f, -1.0f, 0.0f, 333.3f, 2048.0f}) {
        BitWriter w;
        w.writeQuantized(v, -2048.0f, 2048.0f, 14);
        auto bytes = w.finish();
        BitReader r(bytes);
        CHECK(std::fabs(r.readQuantized(-2048.0f, 2048.0f, 14) - v) <= 4096.0f / 16383.0f);
    }
    BitWriter w;
    w.writeQuantized(99.0f, 0.0f, 1.0f, 8);
    auto bytes = w.finish();
    BitReader r(bytes);
    CHECK(r.readQuantized(0.0f, 1.0f, 8) == doctest::Approx(1.0f));
}

TEST_CASE("reading past the end is flagged, not a crash") {
    std::vector<std::uint8_t> one{0xFF};
    BitReader r(one);
    r.readU32();
    CHECK(r.overflowed());
}
