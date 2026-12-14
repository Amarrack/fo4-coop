#pragma once
// Writes a plain .zip archive (entries stored, not compressed), for the diagnostics
// report bundle. No dependencies; any zip tool or Windows Explorer opens the result.
#include <cstdint>
#include <string>
#include <vector>

namespace wp {

struct ZipEntry {
    std::string               name;   // path inside the archive, '/' separated
    std::vector<std::uint8_t> data;
};

std::uint32_t crc32(const std::uint8_t* data, std::size_t size);

// The whole archive as bytes. Entry times are set to `dosDate`/`dosTime` (MS-DOS format).
std::vector<std::uint8_t> buildZip(const std::vector<ZipEntry>& entries, std::uint16_t dosDate = 0x5A21,
                                   std::uint16_t dosTime = 0);

}  // namespace wp
