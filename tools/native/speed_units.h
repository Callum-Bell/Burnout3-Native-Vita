// speed_units.h -- the speed units setting of native_play (units1): the game's speeds and distances in miles (the US
// game's) or kilometres, SETTINGS > GAME > LANGUAGE AND UNITS > SPEED UNITS.
#ifndef B3NATIVE_SPEED_UNITS_H
#define B3NATIVE_SPEED_UNITS_H

#include "hook_table.h"

#include "b3host/call.h"
#include "b3host/host.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace b3native {

class SpeedUnits {
public:
    using UnitsFn = int (*)();              // 0 mph (the game's), 1 km/h -- read at every call
    using VblankFn = std::uint64_t (*)();   // the VBlank count, for B3NATIVE_SPEED_LOG (null: no log)
    static constexpr b3host::gaddr kLanguage = 0x004E2918u;
    static constexpr std::uint32_t kMetricLanguage = 2;
    static constexpr b3host::gaddr kSpeedoPrepare = 0x001A3C70u, kSpeedoUpdate = 0x001A3B30u, kRecordsPage = 0x00376F60u;
    struct Site {
        b3host::gaddr address;
        const char* what;
    };
    static constexpr Site kSites[] = {
        {kSpeedoPrepare, "CB3HUDSpeedo::Prepare (the speedometer's label, 2007 kph / 2008 mph)"},
        {kSpeedoUpdate, "CB3HUDSpeedo::Update (the speedometer's number)"},
        {0x001A2700u, "CB3HUDScore::UpdateSmallMessage (the distance messages, 2030 KM / 2031 MILES)"},
        {0x003CAAB0u, "the race score list's distances (km / mi)"},
        {0x003D8920u, "the escape distance (km / mi)"},
        {0x00364300u, "an item's value (m / ft)"},
        {0x003B8670u, "a distance text (m / ft)"},
        {0x00376880u, "a records row (M / FT)"},
        {kRecordsPage, "the records page (M / FT)"},
        {0x0043A420u, "a stat's distance (M / FT)"},
        {0x003F1490u, "Driver Details stats 21 / 24 (M / FT)"},
    };
    static constexpr std::size_t kSiteCount = std::size(kSites);

    // On the hook table's port layer, all the sites or none (then the game's units)
    bool install(HookTable& hooks, UnitsFn units, VblankFn vblank = nullptr) {
        for (const Site& s : kSites)
            if (!hooks.has_row(s.address)) {
                std::fprintf(stderr, "speed_units: %08X (%s) is not native: the game's units\n", s.address, s.what);
                return false;
            }
        slots_.clear();
        slots_.reserve(kSiteCount);   // the bound hooks keep a pointer to their slot
        std::vector<Hook> set;
        for (const Site& s : kSites) {
            slots_.push_back({s.address, this});
            set.push_back(bind_hook(s.address, HookLayer::kPort, &call, &slots_.back()));
        }
        std::string error;
        if (!hooks.install("port:speed_units", set, &error)) {
            std::fprintf(stderr, "speed_units: %s: the game's units\n", error.c_str());
            slots_.clear();
            return false;
        }
        units_ = units;
        env_ = -1;
        if (const char* e = std::getenv("B3NATIVE_SPEED_UNITS"); e && (e[0] == '0' || e[0] == '1') && !e[1]) env_ = e[0] - '0';
        const char* l = std::getenv("B3NATIVE_SPEED_LOG");
        vblank_ = l && *l && std::strcmp(l, "0") != 0 ? vblank : nullptr;
        std::printf("speed_units: the game's speeds and distances follow SETTINGS > GAME > LANGUAGE AND UNITS > SPEED UNITS%s\n",
                    env_ < 0 ? "" : env_ ? " (B3NATIVE_SPEED_UNITS=1: KM/H)" : " (B3NATIVE_SPEED_UNITS=0: MPH)");
        return true;
    }
    // 0 MPH, 1 KM/H: what the sites use now (the environment wins)
    int units() const {
        if (env_ >= 0) return env_;
        return units_ ? (units_() == 1 ? 1 : 0) : 0;
    }

private:
    struct Slot {
        b3host::gaddr address;
        SpeedUnits* self;
    };
    static void call(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        const Slot& s = *static_cast<const Slot*>(user);
        SpeedUnits& p = *s.self;
        int want = p.units();
        if (s.address == kSpeedoPrepare) p.speedo_units_ = want;
        else if (s.address == kSpeedoUpdate && p.speedo_units_ >= 0) want = p.speedo_units_;
        // MPH: nothing stored. Above 1 already (a nested site, or a language that writes kilometres): the game's own
        const std::uint32_t game = want == 1 ? b3host::load<std::uint32_t>(kLanguage) : 0u;
        const bool swap = want == 1 && game <= 1;
        if (swap) b3host::store<std::uint32_t>(kLanguage, kMetricLanguage);
        next(a, r);
        if (swap) b3host::store<std::uint32_t>(kLanguage, game);
        if (p.vblank_ && s.address == kSpeedoUpdate) p.log_speedo(a.gpr[0].w[0], want);
    }
    // the speedometer's text: UTF-16 at self + 0x30 (8 units); its source: self + 0x2C -> +0xB0, the W lane (m/s)
    void log_speedo(b3host::gaddr self, int want) {
        const std::uint64_t v = vblank_();
        if (v == logged_) return;   // a second player's speedometer on the same VBlank: the first one's line only
        logged_ = v;
        std::string t;
        for (b3host::gaddr k = 0; k < 16; k += 2) {
            const std::uint16_t c = b3host::load<std::uint16_t>(self + 0x30u + k);
            if (!c) break;
            t += c < 0x80 ? static_cast<char>(c) : '?';
        }
        const b3host::gaddr src = b3host::load<std::uint32_t>(self + 0x2Cu);
        float ms = 0;
        if (src) {
            const std::uint32_t w = b3host::load<std::uint32_t>(src + 0xB0u + 0xCu);
            std::memcpy(&ms, &w, sizeof ms);
        }
        std::printf("speed_units: VBlank %llu: speedometer %s %s (%.3f m/s)\n", static_cast<unsigned long long>(v), t.c_str(),
                    want == 1 ? "kph" : "mph", static_cast<double>(ms));
    }
    std::vector<Slot> slots_;
    UnitsFn units_ = nullptr;
    VblankFn vblank_ = nullptr;
    int env_ = -1;            // B3NATIVE_SPEED_UNITS (-1: not set)
    int speedo_units_ = -1;   // the setting at the speedometer's last Prepare (-1: none yet)
    std::uint64_t logged_ = ~0ull;
};

}  // namespace b3native

#endif
