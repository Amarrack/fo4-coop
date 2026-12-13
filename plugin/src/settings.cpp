#include "settings.h"

#include <algorithm>
#include <fstream>

namespace wp::plugin {
namespace {

std::string trim(std::string s) {
    auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
    return s;
}

}  // namespace

Settings loadSettings(const std::string& path) {
    Settings s;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto key = trim(line.substr(0, eq));
        const auto val = trim(line.substr(eq + 1));
        if (key == "mode") s.mode = val;
        else if (key == "address") s.address = val;
        else if (key == "port") s.port = static_cast<std::uint16_t>(std::stoi(val));
        else if (key == "name") s.name = val.substr(0, 32);
        else if (key == "puppet_base") s.puppetBase = static_cast<std::uint32_t>(std::stoul(val, nullptr, 16));
    }
    return s;
}

}  // namespace wp::plugin
