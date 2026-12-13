#include "wp/bitstream.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace wp {

void BitWriter::writeBits(std::uint32_t value, int bits) {
    for (int i = 0; i < bits; ++i) {
        if ((bits_ & 7) == 0) buf_.push_back(0);
        if ((value >> i) & 1u) buf_.back() |= static_cast<std::uint8_t>(1u << (bits_ & 7));
        ++bits_;
    }
}

void BitWriter::writeU64(std::uint64_t v) {
    writeU32(static_cast<std::uint32_t>(v));
    writeU32(static_cast<std::uint32_t>(v >> 32));
}

void BitWriter::writeFloat(float v) { writeU32(std::bit_cast<std::uint32_t>(v)); }

void BitWriter::writeQuantized(float v, float min, float max, int bits) {
    const std::uint32_t steps = (bits >= 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    const float t = std::clamp((v - min) / (max - min), 0.0f, 1.0f);
    writeBits(static_cast<std::uint32_t>(std::lround(static_cast<double>(t) * steps)), bits);
}

void BitWriter::writeString(std::string_view s) {
    const auto n = static_cast<std::uint16_t>(std::min<std::size_t>(s.size(), 0xFFFF));
    writeU16(n);
    for (std::size_t i = 0; i < n; ++i) writeU8(static_cast<std::uint8_t>(s[i]));
}

const std::vector<std::uint8_t>& BitWriter::finish() {
    bits_ = buf_.size() * 8;  // trailing bits of the last byte are already zero
    return buf_;
}

std::uint32_t BitReader::readBits(int bits) {
    std::uint32_t v = 0;
    for (int i = 0; i < bits; ++i) {
        const std::size_t byte = pos_ >> 3;
        if (byte >= data_.size()) {
            overflow_ = true;
            return 0;
        }
        if ((data_[byte] >> (pos_ & 7)) & 1u) v |= (1u << i);
        ++pos_;
    }
    return v;
}

std::uint64_t BitReader::readU64() {
    const std::uint64_t lo = readU32();
    const std::uint64_t hi = readU32();
    return lo | (hi << 32);
}

float BitReader::readFloat() { return std::bit_cast<float>(readU32()); }

float BitReader::readQuantized(float min, float max, int bits) {
    const std::uint32_t steps = (bits >= 32) ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    const double t = static_cast<double>(readBits(bits)) / steps;
    return static_cast<float>(min + t * (max - min));
}

std::string BitReader::readString() {
    const std::uint16_t n = readU16();
    std::string s;
    s.reserve(n);
    for (std::uint16_t i = 0; i < n && !overflow_; ++i) s.push_back(static_cast<char>(readU8()));
    return s;
}

}  // namespace wp
