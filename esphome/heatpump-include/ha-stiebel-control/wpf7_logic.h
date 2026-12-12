// Pure WPF 7 control and measurement rules shared by ESPHome and the host tests.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace wpf7 {

constexpr uint32_t REPLY_WINDOW_MS = 5000;
constexpr uint32_t TEMP_TTL_MS = 90000;    // 30 s polling + jitter
constexpr uint32_t RELAY_TTL_MS = 35000;   // 10 s polling + jitter
constexpr uint32_t STATUS_TTL_MS = 150000; // 60 s polling + jitter

struct Stamp {
    uint32_t received{0};
    bool valid{false};

    void mark(uint32_t now) { received = now; valid = true; }
    bool expire(uint32_t now, uint32_t ttl) {
        if (!valid || uint32_t(now - received) < ttl) return false;
        valid = false;
        return true;
    }
};

inline bool responseFor(const uint8_t *data, std::size_t size, uint16_t receiver) {
    if (size < 7 || (data[0] & 0x0f) != 2) return false;
    return (((data[0] & 0xf0) << 3) | (data[1] & 0x7f)) == receiver;
}

inline bool isUnavailable(uint16_t raw) { return raw == 0x8000; }

inline bool waitingForReply(uint32_t now, uint32_t sent) {
    return uint32_t(now - sent) < REPLY_WINDOW_MS;
}

struct ScanHit {
    uint16_t canId, index, raw;
};

// One retained topic per (member, index). Phase 2 may revisit phase 1 probes.
inline bool rememberScanHit(std::vector<ScanHit> &hits, ScanHit incoming, std::size_t limit) {
    auto existing = std::find_if(hits.begin(), hits.end(), [&](const ScanHit &hit) {
        return hit.canId == incoming.canId && hit.index == incoming.index;
    });
    if (isUnavailable(incoming.raw)) {
        if (existing != hits.end()) hits.erase(existing);
    } else if (existing != hits.end()) {
        *existing = incoming;
    } else {
        if (hits.size() >= limit) return false;
        hits.push_back(incoming);
    }
    return true;
}

// Keep an outstanding command separate from the last readback. A reversal
// must still be sent when the old cached value equals the new target.
struct PendingWrite {
    int target{0};
    Stamp sent;

    bool needed(int requested, int current, uint32_t now) const {
        // A failed retry must not silently cancel the outstanding change.
        if (sent.valid) return requested != target || !waitingForReply(now, sent.received);
        return current != requested;
    }
    void record(int requested, uint32_t now) {
        target = requested;
        sent.mark(now);
    }
    void observe(int current) {
        if (current == target) sent.valid = false;
    }
};

// Fixed-width NVS layout for sg_v1. Fields are saved together so a reboot
// cannot combine the pending operation with another operation's baseline.
struct SgState {
    int32_t state{2}, pending{0}, room{0}, mode{-1}, attempts{0};

    bool valid(int lastMode) const {
        if (state < 1 || state > 4 || pending < 0 || pending > 4 ||
            attempts < 0 || attempts > 3 || (pending == 0 && attempts != 0)) return false;
        if (room == 0 && mode == -1) return state == 2 && pending != 2 && attempts == 0;
        return room >= 100 && room <= 300 && mode > 0 && mode <= lastMode;
    }
    // Withdrawing a request before the first CAN write is safe even
    // during the minimum interval. Once a write was attempted, verify again.
    bool canWithdraw(int target) const {
        return target == state && pending != 0 && attempts == 0 && (state != 2 || room == 0);
    }
    void request(int target) { pending = target; attempts = 0; }
    void confirm() {
        state = pending;
        if (state == 2) { room = 0; mode = -1; }
        request(0);
    }
};
static_assert(sizeof(SgState) == 20, "Version the persisted SG record before changing its layout");

// Each SG decision uses one pair of fresh replies, including confirmation
// after a write. An expired or incomplete pair cannot release the baseline.
struct ManagerPair {
    Stamp started;
    int room{-1};  // tenths of a degree
    int mode{-1};  // BetriebsartList index

    void begin(uint32_t now) {
        room = mode = -1;
        started.mark(now);
    }
    bool waiting(uint32_t now) {
        started.expire(now, REPLY_WINDOW_MS);
        return started.valid;
    }
    bool complete(uint32_t now) {
        return waiting(now) && room >= 100 && room <= 300 && mode > 0;
    }
    bool matches(int requested_room, int requested_mode, uint32_t now) {
        return complete(now) && room == requested_room && mode == requested_mode;
    }
};

// Official ComfortSoft 4.2.0 CWpmIStatusPage bitmask for SAMMEL_RELAISSTATUS (0x0a20)
static constexpr uint16_t RELAY_BIT_DHC1            = 0x0001u;
static constexpr uint16_t RELAY_BIT_DHC2            = 0x0002u;
static constexpr uint16_t RELAY_MASK_VERDICHTER     = 0x000Cu; // Bits 2 & 3 (AreAllBitsSet(12))
static constexpr uint16_t RELAY_BIT_WW_VENTIL       = 0x0010u;
static constexpr uint16_t RELAY_BIT_HEIZKREISPUMPE  = 0x0020u;
static constexpr uint16_t RELAY_BIT_PUFFERLADEPUMPE = 0x0040u;
static constexpr uint16_t RELAY_BIT_QUELLENPUMPE    = 0x0100u;
static constexpr uint16_t RELAY_BIT_KUEHLEN         = 0x0200u;

inline bool relaisVerdichterOn(uint16_t v)
{
    return (v & RELAY_MASK_VERDICHTER) == RELAY_MASK_VERDICHTER;
}

// ressl 2.9.0: R410A saturation temperature (degC) from gauge pressure (bar).
// Fit to NIST Chemistry WebBook R410A (0..65 degC, max error 0.015 degC), P_abs = P_gauge + 1.01325 bar.
inline float r410aCondensingTempC(float pressureBarGauge)
{
    if (std::isnan(pressureBarGauge) || pressureBarGauge < 0.5f || pressureBarGauge > 48.0f) {
        return NAN;
    }
    double lp = std::log((double)pressureBarGauge + 1.01325);
    double t = -48.038088 + lp * (15.509594 + lp * (3.389605 + lp * 0.128850));
    return static_cast<float>(t);
}

// ressl 2.9.0: human-readable relay status from ComfortSoft 4.2.0 CWpmIStatusPage
inline std::string relaisKlartext(uint16_t v)
{
    std::string out;
    auto add = [&](const char *label) {
        if (!out.empty()) out += ", ";
        out += label;
    };
    if (relaisVerdichterOn(v))           add("Verdichter");
    if (v & RELAY_BIT_QUELLENPUMPE)      add("Quellenpumpe");
    if (v & RELAY_BIT_PUFFERLADEPUMPE)   add("Pufferladepumpe");
    if (v & RELAY_BIT_HEIZKREISPUMPE)    add("Heizkreispumpe");
    if (v & RELAY_BIT_DHC1)              add("DHC1");
    if (v & RELAY_BIT_DHC2)              add("DHC2");
    if (v & RELAY_BIT_WW_VENTIL)         add("WW-Ventil");
    if (v & RELAY_BIT_KUEHLEN)           add("Kühlen");
    return out.empty() ? std::string("Alle aus") : out;
}

inline bool readingChanged(float previous, float current, float tolerance) {
    return std::isfinite(current) != std::isfinite(previous) ||
           (std::isfinite(current) && std::fabs(current - previous) > tolerance);
}

enum class Compressor { UNKNOWN, OFF, ON };

inline Compressor compressor(bool fresh, uint16_t mask, float watts) {
    if (fresh) {
        const bool running = relaisVerdichterOn(mask);
        const bool heater = (mask & (RELAY_BIT_DHC1 | RELAY_BIT_DHC2)) != 0;
        // Power can anticipate the next relay poll, except during DHC-only operation.
        return running || (!heater && std::isfinite(watts) && watts > 350.0f)
            ? Compressor::ON : Compressor::OFF;
    }
    if (!std::isfinite(watts)) return Compressor::UNKNOWN;
    return watts > 200.0f ? Compressor::ON : Compressor::OFF;
}

inline bool validFlow(float flow) { return std::isfinite(flow) && flow >= 0.0f; }

inline float temperatureDelta(float supply, float ret) {
    if (!std::isfinite(supply) || !std::isfinite(ret) || supply <= -50.0f || ret <= -50.0f)
        return NAN;
    return supply - ret;
}

inline float thermalPower(Compressor state, float flow, float supply, float ret) {
    if (state == Compressor::OFF) return 0.0f;
    const float delta = temperatureDelta(supply, ret);
    if (state != Compressor::ON || !validFlow(flow) || !std::isfinite(delta)) return NAN;
    return delta < 0.5f ? 0.0f : flow * 1.163f * delta;
}

inline float systemCop(float heat_kw, float watts) {
    if (!std::isfinite(heat_kw) || !std::isfinite(watts) || watts <= 100.0f) return NAN;
    const float cop = heat_kw * 1000.0f / watts;
    return cop >= 1.0f && cop <= 10.0f ? cop : NAN;
}

struct FlowGuard {
    Stamp low;
    bool alarm{false};

    bool update(uint32_t now, bool demand, bool confirmed_idle, float flow) {
        if (!demand || !validFlow(flow)) {
            low.valid = false;
            if (confirmed_idle) alarm = false;
        } else if (flow < 0.75f) {
            if (!low.valid) low.mark(now);
            if (uint32_t(now - low.received) >= 15000) alarm = true;
        } else {
            low.valid = false;
            if (flow >= 0.78f) alarm = false;
        }
        return alarm;
    }
};

inline bool validDate(int year, int month, int day) {
    if (year < 0 || year > 99 || month < 1 || month > 12 || day < 1) return false;
    static constexpr int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    return day <= days[month - 1] + (month == 2 && year % 4 == 0);
}

inline bool validTime(int hour, int minute, int second) {
    return hour >= 0 && hour < 24 && minute >= 0 && minute < 60 && second >= 0 && second < 60;
}

inline int twoDigits(const char *s) {
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9') return -1;
    return 10 * (s[0] - '0') + s[1] - '0';
}

inline bool parseTime(const char *s) {
    return s && std::strlen(s) == 8 && s[2] == ':' && s[5] == ':' &&
           validTime(twoDigits(s), twoDigits(s + 3), twoDigits(s + 6));
}

inline bool parseDate(const char *s) {
    return s && std::strlen(s) == 10 && s[0] == '2' && s[1] == '0' &&
           s[4] == '-' && s[7] == '-' &&
           validDate(twoDigits(s + 2), twoDigits(s + 5), twoDigits(s + 8));
}

// Bracket the clock with a repeated minute and the date with a repeated day.
// The whole sequence must fit within one minute, even when replies are slow.
struct ClockSnapshot {
    inline static constexpr const char *fields[] = {
        "TAG", "JAHR", "MONAT", "MINUTE", "STUNDE", "SEKUNDE", "MINUTE", "TAG"
    };
    int year{0}, month{0}, day{0}, hour{0}, minute{0}, second{0};
    unsigned step{0};
    Stamp started, request;

    static bool isField(const char *name) {
        for (const char *field : fields)
            if (std::strcmp(field, name) == 0) return true;
        return false;
    }
    void reset() { step = 0; started.valid = request.valid = false; }
    const char *next() const { return fields[step]; }
    void sent(uint32_t now) {
        if (step == 0) started.mark(now);
        request.mark(now);
    }
    bool timedOut(uint32_t now) {
        return started.expire(now, 30000) || request.expire(now, REPLY_WINDOW_MS);
    }
    bool accept(const char *field, int value, uint32_t now) {
        if (timedOut(now)) reset();
        if (!request.valid || std::strcmp(field, next()) != 0) return false;
        request.valid = false;
        switch (step) {
            case 0: day = value; break;
            case 1: year = value; break;
            case 2: month = value; break;
            case 3: minute = value; break;
            case 4: hour = value; break;
            case 5: second = value; break;
            case 6:
                if (minute != value) { reset(); return false; }
                break;
            case 7:
                reset();
                return day == value && validDate(year, month, day) && validTime(hour, minute, second);
        }
        ++step;
        return false;
    }
};

}  // namespace wpf7
