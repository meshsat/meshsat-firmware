// Host test for src/meshsat/ChargeGuard.h (MESHSAT-1774). Not a PlatformIO suite (no test_ prefix):
// the CI job test:meshsat-host builds and runs it with g++.
//   g++ -std=c++17 -Wall -Wextra -Werror -I src test/meshsat_host/charge_guard_test.cpp -o /tmp/t && /tmp/t

#include "meshsat/ChargeGuard.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using meshsat::ChargeGuard;
using meshsat::ChargeGuardView;
using meshsat::ChargeVerdict;

static int failures = 0;
#define CHECK(cond)                                                                                                              \
    do {                                                                                                                         \
        if (!(cond)) {                                                                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                          \
            failures++;                                                                                                          \
        }                                                                                                                        \
    } while (0)

static constexpr uint32_t MIN = 60 * 1000UL;

// The rule alone, without the charger chip's rise or the warm-up.
static meshsat::ChargeGuardLimits plain()
{
    meshsat::ChargeGuardLimits l;
    l.chargerRiseC = 0.0f;
    l.warmUpMs = 0;
    return l;
}

static void noReadingNoCharging()
{
    ChargeGuard g;
    CHECK(g.evaluate(1000) == ChargeVerdict::NoReading);
    // A modem reading alone is not enough: the charger's own reading is required.
    g.noteModem(1000, 22.0f);
    CHECK(g.evaluate(1000) == ChargeVerdict::NoReading);
    // A failed read (NaN) is no reading.
    g.noteCharger(1000, NAN);
    CHECK(g.evaluate(1000) == ChargeVerdict::NoReading);
}

static void warmUpThenTheRoomEstimate()
{
    // Unit 0001 at 21 C: the charger chip reads about 36,5 C at rest.
    ChargeGuard g;
    uint32_t now = 1000;
    g.noteCharger(now, 36.5f);
    CHECK(g.evaluate(now) == ChargeVerdict::WarmingUp);
    now += 10 * MIN - 1;
    g.noteCharger(now, 36.5f);
    CHECK(g.evaluate(now) == ChargeVerdict::WarmingUp);
    now += 1;
    g.noteCharger(now, 36.5f);
    CHECK(g.evaluate(now) == ChargeVerdict::Allowed);
    CHECK(g.chargerRoomC(now) > 21.4f && g.chargerRoomC(now) < 21.6f);
    // 38 C in the room: the chip near 53 C.
    g.noteCharger(now, 53.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::TooHot);
}

static void aColdStartIsCaughtDuringWarmUp()
{
    // Out of a cold night: the chip has not warmed yet, so its raw reading is the room.
    ChargeGuard g;
    uint32_t now = 1000;
    g.noteCharger(now, 2.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::TooCold);
    // It warms within minutes, the cell does not; still cold once the room estimate applies (10 + 15 = 25 C needed).
    now += 11 * MIN;
    g.noteCharger(now, 18.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::TooCold);
    const uint32_t lastCold = now;
    now += MIN;
    g.noteCharger(now, 36.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::ColdHold);
    now = lastCold + 60 * MIN;
    g.noteCharger(now, 36.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::Allowed);
}

static void insideTheWindowCharges()
{
    ChargeGuard g(plain());
    g.noteCharger(1000, 22.0f);
    CHECK(g.evaluate(1000) == ChargeVerdict::Allowed);
    g.noteCharger(2000, 10.0f);
    CHECK(g.evaluate(2000) == ChargeVerdict::Allowed);
    g.noteCharger(3000, 35.0f);
    CHECK(g.evaluate(3000) == ChargeVerdict::Allowed);
}

static void coldStopsThenHoldsAnHour()
{
    ChargeGuard g(plain());
    uint32_t now = 1000;
    g.noteCharger(now, 4.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::TooCold);
    now += 5 * MIN;
    g.noteCharger(now, 9.5f);
    CHECK(g.evaluate(now) == ChargeVerdict::TooCold);
    const uint32_t lastCold = now;
    now += MIN;
    g.noteCharger(now, 18.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::ColdHold);
    CHECK(g.holdLeftMs(now, ChargeVerdict::ColdHold) == 59 * MIN);
    now = lastCold + 60 * MIN - 1;
    g.noteCharger(now, 20.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::ColdHold);
    now = lastCold + 60 * MIN;
    g.noteCharger(now, 20.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::Allowed);
}

static void hotStopsThenHoldsHalfAnHour()
{
    ChargeGuard g(plain());
    uint32_t now = 1000;
    g.noteCharger(now, 38.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::TooHot);
    now += MIN;
    g.noteCharger(now, 30.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::HotHold);
    now = 1000 + 30 * MIN;
    g.noteCharger(now, 30.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::Allowed);
}

static void theModemCountsForColdAndForGreatHeat()
{
    uint32_t now = 1000;
    // A warm modem board (its own rise unknown) does not stop charging below 50 C ...
    ChargeGuard w(plain());
    w.noteCharger(now, 25.0f);
    w.noteModem(now, 45.0f);
    CHECK(w.evaluate(now) == ChargeVerdict::Allowed);
    // ... above it does.
    w.noteModem(now, 52.0f);
    CHECK(w.evaluate(now) == ChargeVerdict::TooHot);
    // A cold modem board stops charging.
    ChargeGuard c(plain());
    c.noteCharger(now, 12.0f);
    c.noteModem(now, 8.0f);
    CHECK(c.evaluate(now) == ChargeVerdict::TooCold);
    // A modem reading older than 15 minutes no longer counts (the modem is off).
    ChargeGuard s(plain());
    s.noteModem(now, 2.0f);
    now += 16 * MIN;
    s.noteCharger(now, 24.0f);
    CHECK(s.evaluate(now) == ChargeVerdict::Allowed);
    CHECK(!s.modemFresh(now));
}

static void aStaleChargerReadingStopsCharging()
{
    ChargeGuard g(plain());
    g.noteCharger(1000, 24.0f);
    CHECK(g.evaluate(1000 + 15 * MIN) == ChargeVerdict::Allowed);
    CHECK(g.evaluate(1000 + 15 * MIN + 1) == ChargeVerdict::NoReading);
}

static void impossibleValuesAreNoReading()
{
    ChargeGuard g;
    g.noteCharger(1000, -100.0f);
    CHECK(g.evaluate(1000) == ChargeVerdict::NoReading);
    g.noteCharger(1000, 200.0f);
    CHECK(g.evaluate(1000) == ChargeVerdict::NoReading);
}

static void aHotReadingRightAfterChargingWaitsForTheChipToCool()
{
    // Unit 0001, 12 Nov 2026: 24 C room (chip about 39 C at rest), cell at 16 %, 500 mA. After a 10 min run and the
    // 45 s pause the chip still carries its own charging heat.
    ChargeGuard g;
    uint32_t now = 1000;
    g.noteCharger(now, 39.0f);
    now += 10 * MIN;
    g.noteCharger(now, 39.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::Allowed);
    for (int i = 0; i < 120; ++i) {
        now += 5000;
        g.noteCharging(now);
    }
    now += 45 * 1000;
    g.noteCharger(now, 52.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::Cooling);
    now += 2 * MIN;
    g.noteCharger(now, 50.5f);
    CHECK(g.evaluate(now) == ChargeVerdict::Cooling);
    // Under the limit again: charging resumes at once, with no hot hold.
    now += MIN;
    g.noteCharger(now, 49.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::Allowed);
}

static void stillHotTenMinutesAfterChargingIsTooHot()
{
    ChargeGuard g(plain());
    uint32_t now = 1000;
    g.noteCharger(now, 24.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::Allowed);
    const uint32_t stopped = now + MIN;
    g.noteCharging(stopped);
    now = stopped + 45 * 1000;
    g.noteCharger(now, 37.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::Cooling);
    now = stopped + 10 * MIN - 1;
    g.noteCharger(now, 36.5f);
    CHECK(g.evaluate(now) == ChargeVerdict::Cooling);
    now = stopped + 10 * MIN;
    g.noteCharger(now, 36.5f);
    CHECK(g.evaluate(now) == ChargeVerdict::TooHot);
    now += MIN;
    g.noteCharger(now, 30.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::HotHold);
    // A run long ago is no excuse: the next hot reading counts at once.
    now += 30 * MIN;
    g.noteCharger(now, 36.0f);
    CHECK(g.evaluate(now) == ChargeVerdict::TooHot);
}

static void coldCountsAtOnceAfterCharging()
{
    ChargeGuard g(plain());
    g.noteCharger(1000, 20.0f);
    CHECK(g.evaluate(1000) == ChargeVerdict::Allowed);
    g.noteCharging(2000);
    g.noteCharger(2000 + 45 * 1000, 8.0f);
    CHECK(g.evaluate(2000 + 45 * 1000) == ChargeVerdict::TooCold);
}

static void theModemsHeatIsNeverDeferred()
{
    ChargeGuard g(plain());
    g.noteCharger(1000, 24.0f);
    g.noteCharging(2000);
    g.noteModem(3000, 55.0f);
    g.noteCharger(3000, 37.0f);
    CHECK(g.evaluate(3000) == ChargeVerdict::TooHot);
}

static bool lines(const ChargeGuardView &v, const char *one, const char *two)
{
    char a[40] = "";
    char b[48] = "";
    if (!meshsat::chargeScreenLines(v, a, sizeof(a), b, sizeof(b)))
        return one == nullptr;
    if (one == nullptr || std::strcmp(a, one) != 0 || std::strcmp(b, two) != 0) {
        std::printf("  screen: \"%s\" / \"%s\"\n", a, b);
        return false;
    }
    return true;
}

static void theScreenNamesWhatHoldsCharging()
{
    ChargeGuardView v;
    v.roomC = 24.2f;
    v.verdict = ChargeVerdict::Allowed;
    CHECK(lines(v, nullptr, nullptr));
    v.verdict = ChargeVerdict::Cooling;
    CHECK(lines(v, nullptr, nullptr));
    v.verdict = ChargeVerdict::WarmingUp;
    CHECK(lines(v, nullptr, nullptr));
    // The hold after a hot reading: the room is fine now, so the screen gives the minutes, not a limit it meets.
    v.verdict = ChargeVerdict::HotHold;
    v.holdLeftMs = 21 * MIN + 1;
    CHECK(lines(v, "Cell cooling after heat.", "Charging in 22 min"));
    v.holdLeftMs = 0;
    CHECK(lines(v, "Cell cooling after heat.", "Charging in 1 min"));
    v.verdict = ChargeVerdict::ColdHold;
    v.holdLeftMs = 59 * MIN;
    CHECK(lines(v, "Cell warming after cold.", "Charging in 59 min"));
    v.verdict = ChargeVerdict::TooHot;
    v.roomC = 37.4f;
    CHECK(lines(v, "Not charging: too hot.",
                "37 \xC2\xB0"
                "C here, max 35 \xC2\xB0"
                "C"));
    // Hot by the modem with the room fine: name the modem.
    v.roomC = 24.0f;
    v.modemFresh = true;
    v.modemC = 52.0f;
    CHECK(lines(v, "Not charging: modem hot.",
                "Modem 52 \xC2\xB0"
                "C, max 50 \xC2\xB0"
                "C"));
    v.verdict = ChargeVerdict::TooCold;
    v.modemC = 6.0f;
    CHECK(lines(v, "Not charging: modem cold.",
                "Modem 6 \xC2\xB0"
                "C, min 10 \xC2\xB0"
                "C"));
    v.roomC = 4.6f;
    CHECK(lines(v, "Not charging: too cold.",
                "5 \xC2\xB0"
                "C here, min 10 \xC2\xB0"
                "C"));
}

int main()
{
    noReadingNoCharging();
    warmUpThenTheRoomEstimate();
    aColdStartIsCaughtDuringWarmUp();
    insideTheWindowCharges();
    coldStopsThenHoldsAnHour();
    hotStopsThenHoldsHalfAnHour();
    theModemCountsForColdAndForGreatHeat();
    aStaleChargerReadingStopsCharging();
    impossibleValuesAreNoReading();
    aHotReadingRightAfterChargingWaitsForTheChipToCool();
    stillHotTenMinutesAfterChargingIsTooHot();
    coldCountsAtOnceAfterCharging();
    theModemsHeatIsNeverDeferred();
    theScreenNamesWhatHoldsCharging();
    if (failures != 0) {
        std::printf("%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("charge_guard_test: all passed\n");
    return EXIT_SUCCESS;
}
