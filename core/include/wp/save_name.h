#pragma once
// Reads what Fallout 4 writes into a save file's name, so the Join Game screen can list
// the player's characters without opening the files:
//
//   Autosave2_9F5AC14EM4E69636B_Commonwealth_000014_20261218020121_1_2.fos
//   kind+number _ character id (8 hex) + flag letters + the name in hex _ location
//   _ time played (days, hours, minutes) _ when saved (UTC) _ level _ 2
//
// The layout is read off real saves (the names F4SE reports on load and save); the game
// documents none of it, so every field that doesn't look right makes the whole name "not a
// save of this kind" and the file is skipped.
#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wp {

struct SaveName {
    std::string   file;            // the name without ".fos": what the game's "load" takes
    std::string   kind;            // Save, Autosave, Quicksave, Exitsave
    std::uint32_t number = 0;
    std::string   characterId;     // 8 hex digits, the same in every save of one character
    std::string   character;       // the character's name; may be empty
    std::string   location;
    std::uint32_t playedMinutes = 0;
    std::string   stamp;           // yyyymmddhhmmss, UTC: sorts by time as text
    std::uint32_t level = 0;
};

struct SavedCharacter {
    std::string   id;
    std::string   name;
    std::uint32_t level = 0;       // all four from the newest save
    std::string   location;
    std::uint32_t playedMinutes = 0;
    std::string   stamp;
    std::string   newestFile;      // the save to load
    std::uint32_t saves = 0;
};

namespace save_name_detail {
inline bool isHex(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); }
inline int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}
inline bool allDigits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}
inline std::uint32_t number(std::string_view s) {
    std::uint64_t v = 0;
    for (char c : s) v = std::min<std::uint64_t>(v * 10 + static_cast<std::uint64_t>(c - '0'), 0xFFFFFFFFull);
    return static_cast<std::uint32_t>(v);
}
}  // namespace save_name_detail

inline std::optional<SaveName> parseSaveName(std::string_view file) {
    using namespace save_name_detail;
    if (file.size() > 4) {
        const auto ext = file.substr(file.size() - 4);
        if (ext == ".fos" || ext == ".FOS" || ext == ".Fos") file.remove_suffix(4);
    }
    std::vector<std::string_view> parts;
    for (std::size_t at = 0;;) {
        const auto next = file.find('_', at);
        parts.push_back(file.substr(at, next == std::string_view::npos ? next : next - at));
        if (next == std::string_view::npos) break;
        at = next + 1;
    }
    if (parts.size() < 7) return std::nullopt;
    const std::size_t n = parts.size();
    const auto played = parts[n - 4], stamp = parts[n - 3], level = parts[n - 2];
    if (!allDigits(played) || played.size() != 6 || !allDigits(stamp) || stamp.size() != 14 || !allDigits(level) ||
        level.size() > 5)
        return std::nullopt;

    SaveName out;
    out.file = std::string(file);
    // "Autosave2": letters, then the number.
    const auto head = parts[0];
    std::size_t digitsAt = head.size();
    while (digitsAt > 0 && head[digitsAt - 1] >= '0' && head[digitsAt - 1] <= '9') --digitsAt;
    if (digitsAt == 0 || digitsAt == head.size()) return std::nullopt;
    out.kind = std::string(head.substr(0, digitsAt));
    out.number = number(head.substr(digitsAt));

    // "9F5AC14EM4E69636B": id, flag letters that are no hex digits (M: mods, S: survival), name.
    const auto who = parts[1];
    if (who.size() < 8 || !std::all_of(who.begin(), who.begin() + 8, isHex)) return std::nullopt;
    out.characterId = std::string(who.substr(0, 8));
    std::size_t at = 8;
    while (at < who.size() && !isHex(who[at])) ++at;
    auto hex = who.substr(at);
    if (!std::all_of(hex.begin(), hex.end(), isHex)) return std::nullopt;
    if (hex.size() % 2) hex.remove_prefix(1);
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        const char c = static_cast<char>(hexValue(hex[i]) * 16 + hexValue(hex[i + 1]));
        out.character += static_cast<unsigned char>(c) < 0x20 ? '?' : c;
    }

    for (std::size_t i = 2; i + 4 < n; ++i) {
        if (!out.location.empty()) out.location += '_';
        out.location += std::string(parts[i]);
    }
    out.playedMinutes = number(played.substr(0, 2)) * 1440 + number(played.substr(2, 2)) * 60 + number(played.substr(4, 2));
    out.stamp = std::string(stamp);
    out.level = number(level);
    return out;
}

// One entry per character, the most recently played first.
inline std::vector<SavedCharacter> groupCharacters(const std::vector<SaveName>& saves) {
    std::vector<SavedCharacter> out;
    for (const auto& s : saves) {
        auto it = std::find_if(out.begin(), out.end(), [&](const SavedCharacter& c) { return c.id == s.characterId; });
        if (it == out.end()) {
            out.push_back({s.characterId, s.character, s.level, s.location, s.playedMinutes, s.stamp, s.file, 1});
            continue;
        }
        ++it->saves;
        if (s.stamp > it->stamp) {
            it->name = s.character;
            it->level = s.level;
            it->location = s.location;
            it->playedMinutes = s.playedMinutes;
            it->stamp = s.stamp;
            it->newestFile = s.file;
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const SavedCharacter& a, const SavedCharacter& b) { return a.stamp > b.stamp; });
    return out;
}

}  // namespace wp
