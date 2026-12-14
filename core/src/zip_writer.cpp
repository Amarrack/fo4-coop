#include "wp/zip_writer.h"

#include <array>

namespace wp {
namespace {

const std::array<std::uint32_t, 256>& crcTable() {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    return table;
}

void u16(std::vector<std::uint8_t>& o, std::uint32_t v) {
    o.push_back(static_cast<std::uint8_t>(v));
    o.push_back(static_cast<std::uint8_t>(v >> 8));
}
void u32(std::vector<std::uint8_t>& o, std::uint32_t v) {
    u16(o, v & 0xFFFF);
    u16(o, v >> 16);
}

}  // namespace

std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
    const auto& t = crcTable();
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) c = t[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::vector<std::uint8_t> buildZip(const std::vector<ZipEntry>& entries, std::uint16_t dosDate,
                                   std::uint16_t dosTime) {
    std::vector<std::uint8_t> out;
    std::vector<std::uint8_t> central;
    for (const auto& e : entries) {
        const auto crc = crc32(e.data.data(), e.data.size());
        const auto size = static_cast<std::uint32_t>(e.data.size());
        const auto offset = static_cast<std::uint32_t>(out.size());
        const auto nameLen = static_cast<std::uint32_t>(e.name.size());

        u32(out, 0x04034B50);  // local file header
        u16(out, 20);          // version needed
        u16(out, 0x0800);      // flags: names are UTF-8
        u16(out, 0);           // stored
        u16(out, dosTime);
        u16(out, dosDate);
        u32(out, crc);
        u32(out, size);
        u32(out, size);
        u16(out, nameLen);
        u16(out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.data.begin(), e.data.end());

        u32(central, 0x02014B50);  // central directory header
        u16(central, 20);          // made by
        u16(central, 20);
        u16(central, 0x0800);
        u16(central, 0);
        u16(central, dosTime);
        u16(central, dosDate);
        u32(central, crc);
        u32(central, size);
        u32(central, size);
        u16(central, nameLen);
        u16(central, 0);  // extra
        u16(central, 0);  // comment
        u16(central, 0);  // disk
        u16(central, 0);  // internal attributes
        u32(central, 0);  // external attributes
        u32(central, offset);
        central.insert(central.end(), e.name.begin(), e.name.end());
    }
    const auto centralOffset = static_cast<std::uint32_t>(out.size());
    out.insert(out.end(), central.begin(), central.end());
    u32(out, 0x06054B50);  // end of central directory
    u16(out, 0);
    u16(out, 0);
    u16(out, static_cast<std::uint32_t>(entries.size()));
    u16(out, static_cast<std::uint32_t>(entries.size()));
    u32(out, static_cast<std::uint32_t>(central.size()));
    u32(out, centralOffset);
    u16(out, 0);
    return out;
}

}  // namespace wp
