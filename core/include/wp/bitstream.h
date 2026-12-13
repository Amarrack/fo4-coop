#pragma once
// Bit-packed reader/writer for network messages.
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wp {

class BitWriter {
public:
    void writeBits(std::uint32_t value, int bits);      // bits in 1..32
    void writeBool(bool v) { writeBits(v ? 1u : 0u, 1); }
    void writeU8(std::uint8_t v) { writeBits(v, 8); }
    void writeU16(std::uint16_t v) { writeBits(v, 16); }
    void writeU32(std::uint32_t v) { writeBits(v, 32); }
    void writeU64(std::uint64_t v);
    void writeFloat(float v);                            // full 32-bit
    // Maps v from [min,max] onto `bits` bits. Values outside are clamped.
    void writeQuantized(float v, float min, float max, int bits);
    void writeString(std::string_view s);                // u16 length + bytes, max 65535

    // Pads to a whole byte and returns the buffer.
    const std::vector<std::uint8_t>& finish();
    std::size_t bitCount() const { return bits_; }

private:
    std::vector<std::uint8_t> buf_;
    std::size_t bits_ = 0;
};

class BitReader {
public:
    explicit BitReader(std::span<const std::uint8_t> data) : data_(data) {}

    std::uint32_t readBits(int bits);
    bool readBool() { return readBits(1) != 0; }
    std::uint8_t readU8() { return static_cast<std::uint8_t>(readBits(8)); }
    std::uint16_t readU16() { return static_cast<std::uint16_t>(readBits(16)); }
    std::uint32_t readU32() { return readBits(32); }
    std::uint64_t readU64();
    float readFloat();
    float readQuantized(float min, float max, int bits);
    std::string readString();

    // True once any read ran past the end. Callers check this once per message.
    bool overflowed() const { return overflow_; }

private:
    std::span<const std::uint8_t> data_;
    std::size_t pos_ = 0;  // in bits
    bool overflow_ = false;
};

}  // namespace wp
