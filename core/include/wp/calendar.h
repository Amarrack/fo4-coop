#pragma once
// The game's calendar as plain numbers, and moving it forward. The game keeps the hour of
// the day (0..24), the days passed since the game began, and day / month / year; moving
// the clock by hand (a party sleep) has to roll all of them together.
#include <cmath>

namespace wp {

struct GameDate {
    float hour = 0.f;        // 0..24
    float daysPassed = 0.f;
    int   day = 1;           // 1..31
    int   month = 0;         // 0 = January .. 11 = December (the game's own numbering)
    int   year = 0;
    bool  operator==(const GameDate&) const = default;
};

inline int daysInMonth(int month) {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};  // the game has no leap years
    return kDays[((month % 12) + 12) % 12];
}

// `hours` later (never earlier: below zero or not a number changes nothing).
inline GameDate advance(GameDate d, float hours) {
    if (!(hours > 0.f) || !std::isfinite(hours)) return d;
    d.daysPassed += hours / 24.f;
    d.hour += hours;
    while (d.hour >= 24.f) {
        d.hour -= 24.f;
        if (++d.day > daysInMonth(d.month)) {
            d.day = 1;
            if (++d.month > 11) {
                d.month = 0;
                ++d.year;
            }
        }
    }
    return d;
}

}  // namespace wp
