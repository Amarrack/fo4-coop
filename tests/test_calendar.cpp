#include <doctest/doctest.h>

#include "wp/calendar.h"

using namespace wp;

TEST_CASE("calendar: hours later, over midnight, the end of a month and the end of a year") {
    GameDate d{22.5f, 10.9375f, 23, 9, 2287};
    auto e = advance(d, 1.f);
    CHECK(e.hour == doctest::Approx(23.5f));
    CHECK(e.day == 23);
    CHECK(e.daysPassed == doctest::Approx(10.9375f + 1.f / 24.f));

    e = advance(d, 8.f);                     // over midnight
    CHECK(e.hour == doctest::Approx(6.5f));
    CHECK(e.day == 24);
    CHECK(e.month == 9);

    e = advance(GameDate{20.f, 0.f, 31, 9, 2287}, 6.f);   // October has 31 days
    CHECK(e.day == 1);
    CHECK(e.month == 10);

    e = advance(GameDate{23.f, 0.f, 31, 11, 2287}, 24.f);  // a whole day over New Year
    CHECK(e.hour == doctest::Approx(23.f));
    CHECK(e.day == 1);
    CHECK(e.month == 0);
    CHECK(e.year == 2288);
    CHECK(e.daysPassed == doctest::Approx(1.f));

    e = advance(GameDate{12.f, 5.f, 28, 1, 2288}, 12.f);   // no leap years
    CHECK(e.day == 1);
    CHECK(e.month == 2);

    CHECK(advance(d, 0.f) == d);
    CHECK(advance(d, -3.f) == d);
}
