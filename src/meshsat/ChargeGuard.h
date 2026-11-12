#pragma once

// The charge temperature guard (MESHSAT-1774, owner's rule of 2 Nov 2026), with no Arduino in it so a host test can
// drive it.
//
// The T-Beam S3 Core has no thermistor on its cell: LILYGO left the AXP2101's battery temperature input unconnected
// and the firmware switches it off, so the charger charges whatever the cell's temperature. This guard decides from
// what the node can read on its boards instead, with wide margins against the cell's own 0 to 45 C charging range:
//
//   - charging is allowed only while every fresh reading is inside 10 to 35 C;
//   - the cell lags the boards, so after any reading under 10 C charging waits 60 minutes, after any over 35 C
//     30 minutes, counted from the last such reading;
//   - the charger's own reading is required: without a fresh one there is no charging.
//
// Readings: the charger chip (AXP2101 die, read while it does not charge) and, while the modem runs, the RockBLOCK
// 9704's board temperature. Not validated against the cell on a bench (owner's decision of 2 Nov 2026); the margins
// stand in for that.
//
// The charger chip also feeds the ESP32-S3 and the radios, so even at rest it sits above the room: 35,7 to 37,3 C
// at 21 C on unit 0001 (2 Nov 2026). Its reading minus CHARGER_RISE_C stands for the room. Right after a cold
// power-on that rise has not built up yet, so for the first minutes (warm-up) nothing charges and only a cold raw
// reading counts. The 9704's own rise is not known: its raw reading counts for the cold limit, and for heat only above
// modemHotC.
//
// Charging heats the chip and the board around it (about 0,7 W at 500 mA into a low cell) for minutes after it stops,
// so a reading taken within settleMs after the charger last charged can only read high. It counts at once for cold and
// to allow charging; a hot one only waits (Cooling, charging stays off) and counts as too hot once the charger has
// been off for settleMs. Unit 0001, 12 Nov 2026, 24 C room, cell at 16 %: without this the guard called the room too
// hot after its 45 s charging pause, then read the chip at 40,8 C and falling with charging off.

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace meshsat
{
enum class ChargeVerdict : uint8_t {
    Allowed = 0,
    // No fresh reading from the charger chip.
    NoReading,
    // The first minutes after the guard started: the charger chip's own rise is still building.
    WarmingUp,
    TooCold,
    TooHot,
    // Inside the window, waiting for the cell to follow after a cold reading.
    ColdHold,
    // Inside the window, waiting for the cell to follow after a hot reading.
    HotHold,
    // A hot charger reading taken soon after charging: off until the chip has shed its own charging heat.
    Cooling,
};

struct ChargeGuardLimits {
    float lowC = 10.0f;
    float highC = 35.0f;
    uint32_t coldHoldMs = 60 * 60 * 1000UL;
    uint32_t hotHoldMs = 30 * 60 * 1000UL;
    // A reading older than this no longer counts.
    uint32_t staleMs = 15 * 60 * 1000UL;
    // How far the charger chip sits above the room at rest (unit 0001: about 15,5 C at 21 C, 2 Nov 2026).
    float chargerRiseC = 15.0f;
    // After the guard's first reading: no charging, cold raw readings only, while that rise builds.
    uint32_t warmUpMs = 10 * 60 * 1000UL;
    // The 9704 board's raw reading stops charging for heat only above this.
    float modemHotC = 50.0f;
    // After the charger last charged, a hot charger reading counts as too hot only this much later.
    uint32_t settleMs = 10 * 60 * 1000UL;
};

class ChargeGuard
{
  public:
    explicit ChargeGuard(ChargeGuardLimits limits = ChargeGuardLimits()) : l(limits) {}

    // The charger chip's reading (required) and the modem's board reading (when the modem runs).
    void noteCharger(uint32_t now, float c)
    {
        note(charger, now, c);
        chargerAfterCharging = chargedRecently && now - lastChargingMs < l.settleMs;
        if (!chargerAfterCharging)
            chargedRecently = false;
        if (charger.valid && !chargerEverValid) {
            chargerEverValid = true;
            firstChargerMs = now;
        }
    }
    void noteModem(uint32_t now, float c) { note(modem, now, c); }
    // The charger was charging at `now`.
    void noteCharging(uint32_t now)
    {
        chargedRecently = true;
        lastChargingMs = now;
    }

    ChargeVerdict evaluate(uint32_t now)
    {
        if (!fresh(charger, now))
            return ChargeVerdict::NoReading;
        const bool modemOk = fresh(modem, now);
        const bool warming = now - firstChargerMs < l.warmUpMs;
        // Cold: the charger chip raw while it warms up, its estimate of the room after; the modem raw.
        const float chargerRoom = warming ? charger.c : charger.c - l.chargerRiseC;
        float lowest = chargerRoom;
        if (modemOk && modem.c < lowest)
            lowest = modem.c;
        if (lowest < l.lowC) {
            coldSeen = true;
            lastColdMs = now;
            return ChargeVerdict::TooCold;
        }
        if (warming)
            return ChargeVerdict::WarmingUp;
        const bool modemHot = modemOk && modem.c > l.modemHotC;
        const bool chargerHot = chargerRoom > l.highC;
        if (chargerHot && !modemHot && chargerAfterCharging)
            return ChargeVerdict::Cooling;
        if (chargerHot || modemHot) {
            hotSeen = true;
            lastHotMs = now;
            return ChargeVerdict::TooHot;
        }
        if (coldSeen && now - lastColdMs < l.coldHoldMs)
            return ChargeVerdict::ColdHold;
        if (hotSeen && now - lastHotMs < l.hotHoldMs)
            return ChargeVerdict::HotHold;
        return ChargeVerdict::Allowed;
    }

    // The charger chip's estimate of the room once warmed up (its raw reading minus its rise).
    float chargerRoomC(uint32_t now) const { return now - firstChargerMs < l.warmUpMs ? charger.c : charger.c - l.chargerRiseC; }
    // For the log and the screen: the readings that count now (NaN-free: valid flags).
    bool chargerFresh(uint32_t now) const { return fresh(charger, now); }
    bool modemFresh(uint32_t now) const { return fresh(modem, now); }
    float chargerC() const { return charger.c; }
    float modemC() const { return modem.c; }
    const ChargeGuardLimits &limits() const { return l; }
    // Milliseconds left on a running hold (0 when none).
    uint32_t holdLeftMs(uint32_t now, ChargeVerdict v) const
    {
        if (v == ChargeVerdict::ColdHold && now - lastColdMs < l.coldHoldMs)
            return l.coldHoldMs - (now - lastColdMs);
        if (v == ChargeVerdict::HotHold && now - lastHotMs < l.hotHoldMs)
            return l.hotHoldMs - (now - lastHotMs);
        return 0;
    }

  private:
    struct Reading {
        bool valid = false;
        float c = 0.0f;
        uint32_t atMs = 0;
    };

    static void note(Reading &r, uint32_t now, float c)
    {
        // A value that is no number, or outside what either chip can report, is no reading.
        if (!(c > -60.0f && c < 150.0f)) {
            r.valid = false;
            return;
        }
        r.valid = true;
        r.c = c;
        r.atMs = now;
    }

    bool fresh(const Reading &r, uint32_t now) const { return r.valid && now - r.atMs <= l.staleMs; }

    ChargeGuardLimits l;
    Reading charger;
    Reading modem;
    bool chargerEverValid = false;
    uint32_t firstChargerMs = 0;
    bool coldSeen = false;
    bool hotSeen = false;
    uint32_t lastColdMs = 0;
    uint32_t lastHotMs = 0;
    bool chargedRecently = false;
    bool chargerAfterCharging = false;
    uint32_t lastChargingMs = 0;
};

inline const char *chargeVerdictText(ChargeVerdict v)
{
    switch (v) {
    case ChargeVerdict::Allowed:
        return "Charging allowed";
    case ChargeVerdict::NoReading:
        return "Charging paused: no temperature";
    case ChargeVerdict::WarmingUp:
        return "Charging waits: warming up";
    case ChargeVerdict::TooCold:
        return "Charging paused: too cold";
    case ChargeVerdict::TooHot:
        return "Charging paused: too hot";
    case ChargeVerdict::ColdHold:
        return "Charging paused: cell warming";
    case ChargeVerdict::HotHold:
        return "Charging paused: cell cooling";
    case ChargeVerdict::Cooling:
        return "Charging waits: charger cooling";
    }
    return "";
}

// What the guard tells the home screen while USB is in.
struct ChargeGuardView {
    ChargeVerdict verdict = ChargeVerdict::NoReading;
    float roomC = 0.0f;
    bool modemFresh = false;
    float modemC = 0.0f;
    uint32_t holdLeftMs = 0;
    ChargeGuardLimits limits;
};

inline int roundC(float c)
{
    return static_cast<int>(c >= 0.0f ? c + 0.5f : c - 0.5f);
}

// The home screen's two lines while the guard holds charging back; false when it has nothing to say. A line names
// the reading that holds charging, or the minutes a hold has left, never a limit that reading already meets.
inline bool chargeScreenLines(const ChargeGuardView &v, char *line1, size_t size1, char *line2, size_t size2)
{
    const ChargeGuardLimits &l = v.limits;
    switch (v.verdict) {
    case ChargeVerdict::TooHot:
        if (v.roomC <= l.highC && v.modemFresh && v.modemC > l.modemHotC) {
            snprintf(line1, size1, "Not charging: modem hot.");
            snprintf(line2, size2,
                     "Modem %d \xC2\xB0"
                     "C, max %d \xC2\xB0"
                     "C",
                     roundC(v.modemC), roundC(l.modemHotC));
        } else {
            snprintf(line1, size1, "Not charging: too hot.");
            snprintf(line2, size2,
                     "%d \xC2\xB0"
                     "C here, max %d \xC2\xB0"
                     "C",
                     roundC(v.roomC), roundC(l.highC));
        }
        return true;
    case ChargeVerdict::TooCold:
        if (v.roomC >= l.lowC && v.modemFresh && v.modemC < l.lowC) {
            snprintf(line1, size1, "Not charging: modem cold.");
            snprintf(line2, size2,
                     "Modem %d \xC2\xB0"
                     "C, min %d \xC2\xB0"
                     "C",
                     roundC(v.modemC), roundC(l.lowC));
        } else {
            snprintf(line1, size1, "Not charging: too cold.");
            snprintf(line2, size2,
                     "%d \xC2\xB0"
                     "C here, min %d \xC2\xB0"
                     "C",
                     roundC(v.roomC), roundC(l.lowC));
        }
        return true;
    case ChargeVerdict::HotHold:
    case ChargeVerdict::ColdHold: {
        uint32_t minutes = (v.holdLeftMs + 59999) / 60000;
        if (minutes == 0)
            minutes = 1;
        snprintf(line1, size1, "%s",
                 v.verdict == ChargeVerdict::HotHold ? "Cell cooling after heat." : "Cell warming after cold.");
        snprintf(line2, size2, "Charging in %u min", static_cast<unsigned>(minutes));
        return true;
    }
    case ChargeVerdict::Allowed:
    case ChargeVerdict::NoReading:
    case ChargeVerdict::WarmingUp:
    case ChargeVerdict::Cooling:
        return false;
    }
    return false;
}
} // namespace meshsat
