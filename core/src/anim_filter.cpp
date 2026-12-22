#include "wp/anim_filter.h"

#include <cctype>
#include <string>

namespace wp {
namespace {

bool startsWith(const std::string& text, std::string_view part) {
    return text.size() >= part.size() && text.compare(0, part.size(), part) == 0;
}

bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

}  // namespace

bool animEventNeedsGameSetup(std::string_view event) {
    std::string name(event);
    for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // Furniture: going in, staying in, coming out.
    if (startsWith(name, "sit") || startsWith(name, "sleep")) return true;
    if (contains(name, "furniture") || contains(name, "idlesit") || contains(name, "idlesleep")) return true;
    // Paired animations.
    if (startsWith(name, "pa_")) return true;
    return false;
}

}  // namespace wp
