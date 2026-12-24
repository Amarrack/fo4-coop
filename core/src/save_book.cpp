#include "wp/save_book.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>

namespace wp::saves {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool endsWith(std::string_view s, std::string_view tail) {
    return s.size() >= tail.size() && s.substr(s.size() - tail.size()) == tail;
}

std::string_view baseName(std::string_view path) {
    const auto slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// Tabs and line ends would break the book's lines.
std::string oneField(std::string_view s) {
    std::string out(s);
    for (auto& c : out)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return out;
}

template <class T>
bool number(std::string_view s, T& out, int base) {
    const auto res = std::from_chars(s.data(), s.data() + s.size(), out, base);
    return res.ec == std::errc{} && res.ptr == s.data() + s.size();
}

std::string lettersAndDigits(std::string_view s, std::size_t max, std::string_view fallback) {
    std::string out;
    for (const char c : s)
        if (out.size() < max && c > 0 && std::isalnum(static_cast<unsigned char>(c))) out.push_back(c);
    return out.empty() ? std::string(fallback) : out;
}

}  // namespace

std::string saveKey(std::string_view fileName) {
    auto key = lower(baseName(fileName));
    if (endsWith(key, ".fos")) key.resize(key.size() - 4);
    return key;
}

void SaveBook::parse(std::string_view text) {
    notes_.clear();
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        std::vector<std::string_view> f;
        while (true) {
            const auto tab = line.find('\t');
            f.push_back(line.substr(0, tab));
            if (tab == std::string_view::npos) break;
            line = line.substr(tab + 1);
        }
        if (f.size() < 7 || f[0] != "1" || f[1].empty()) continue;
        SaveNote n;
        n.name = std::string(f[1]);
        unsigned role = 0;
        if (!number(f[2], n.lineage.own, 16) || !number(f[3], n.lineage.joined, 16) || !number(f[4], role, 10) ||
            !number(f[5], n.when, 10) || role > 2)
            continue;
        n.during = static_cast<Role>(role);
        n.lineage.hostName = std::string(f[6]);
        note(std::move(n));
    }
}

std::string SaveBook::text() const {
    std::string out;
    for (const auto& n : notes_)
        out += std::format("1\t{}\t{:x}\t{:x}\t{}\t{}\t{}\n", oneField(n.name), n.lineage.own, n.lineage.joined,
                           static_cast<unsigned>(n.during), n.when, oneField(n.lineage.hostName));
    return out;
}

void SaveBook::note(SaveNote n) {
    if (saveKey(n.name).empty()) return;
    erase(n.name);
    // Kept in the order of their times, so "newest" and "oldest" need no search.
    const auto at = std::upper_bound(notes_.begin(), notes_.end(), n.when,
                                     [](std::int64_t when, const SaveNote& o) { return when < o.when; });
    notes_.insert(at, std::move(n));
    if (notes_.size() > kMaxNotes) notes_.erase(notes_.begin(), notes_.begin() + (notes_.size() - kMaxNotes));
}

void SaveBook::erase(std::string_view fileName) {
    const auto key = saveKey(fileName);
    std::erase_if(notes_, [&](const SaveNote& n) { return saveKey(n.name) == key; });
}

const SaveNote* SaveBook::find(std::string_view fileName) const {
    const auto key = saveKey(fileName);
    for (const auto& n : notes_)
        if (saveKey(n.name) == key) return &n;
    return nullptr;
}

const SaveNote* SaveBook::newestOf(std::uint64_t campaign, bool hosted) const {
    if (!campaign) return nullptr;
    for (auto it = notes_.rbegin(); it != notes_.rend(); ++it)
        if ((hosted ? it->lineage.own : it->lineage.joined) == campaign) return &*it;
    return nullptr;
}

JoinVerdict judgeJoin(const Lineage& loaded, std::uint64_t hostCampaign) {
    if (hostCampaign && loaded.joined == hostCampaign) return JoinVerdict::Continuing;
    if (loaded.joined) return JoinVerdict::OtherCampaign;
    if (loaded.own) return JoinVerdict::OwnCampaign;
    return JoinVerdict::FirstTime;
}

std::uint64_t newCampaignId(std::uint64_t a, std::uint64_t b) {
    // splitmix64 over both: well spread even when the inputs are small or close.
    auto mix = [](std::uint64_t x) {
        x += 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31);
    };
    const auto id = mix(mix(a) ^ b);
    return id ? id : 1;
}

std::string coopSaveName(std::string_view host, std::string_view player, std::uint64_t campaign, unsigned slot) {
    return std::format("Coop_{}_{}_{:04X}_{}", lettersAndDigits(host, 12, "Host"), lettersAndDigits(player, 12, "Player"),
                       static_cast<unsigned>(campaign & 0xFFFF), slot % 2 + 1);
}

bool isCoopSave(std::string_view fileName) { return saveKey(fileName).starts_with("coop_"); }

bool isRotatingSave(std::string_view fileName) {
    const auto name = lower(baseName(fileName));
    if (!endsWith(name, ".fos") && !endsWith(name, ".f4se")) return false;
    return name.starts_with("quicksave") || name.starts_with("autosave") || name.starts_with("exitsave");
}

bool sameFiles(std::vector<FileInfo> a, std::vector<FileInfo> b) {
    auto prepare = [](std::vector<FileInfo>& v) {
        for (auto& f : v) f.name = lower(f.name);
        std::sort(v.begin(), v.end(), [](const FileInfo& x, const FileInfo& y) { return x.name < y.name; });
    };
    prepare(a);
    prepare(b);
    return a == b;
}

std::vector<std::string> setsToRemove(std::vector<std::string> sets, std::size_t keep) {
    std::sort(sets.begin(), sets.end());
    if (sets.size() <= keep) return {};
    sets.resize(sets.size() - keep);
    return sets;
}

}  // namespace wp::saves
