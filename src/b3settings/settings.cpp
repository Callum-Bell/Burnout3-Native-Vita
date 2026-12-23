// values, presets, ini, HSET (include/b3settings/settings.h).
#include "b3settings/settings.h"
#include "b3port/fileio.h"
#include "b3port/user_dir.h"   // portable mode: folders inside the install kept relative to it

#include <cctype>
#include <algorithm>
#include <iterator>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <tuple>
#include <utility>
#include <cstring>
#include <fstream>
#include <sstream>

namespace b3settings {

namespace {

// Every key, in file order: name, then how to read / write it.
struct Key {
    const char* name;
    bool Settings::* flag;
    int Settings::* num;
    int lo, hi;
};

const Key kKeys[] = {
    {"fullscreen", &Settings::fullscreen, nullptr, 0, 0},
    {"vsync", &Settings::vsync, nullptr, 0, 0},
    {"frame_cap", nullptr, &Settings::frame_cap, -1, 1000},   // -1 Auto
    {"interpolation", &Settings::interpolation, nullptr, 0, 0},
    {"hud_wide", &Settings::hud_wide, nullptr, 0, 0},
    {"fe_layout", nullptr, &Settings::fe_layout, 0, 2},
    {"movie_fill", &Settings::movie_fill, nullptr, 0, 0},
    {"split_layout", nullptr, &Settings::split_layout, 0, 1},
    {"pause_unfocused", &Settings::pause_unfocused, nullptr, 0, 0},
    {"fast_loading", &Settings::fast_loading, nullptr, 0, 0},
    {"hide_save_screens", &Settings::hide_save_screens, nullptr, 0, 0},
    {"latency", nullptr, &Settings::latency, 0, 3},
    {"lead", nullptr, &Settings::lead, -1, 100},
    {"frames_in_flight", nullptr, &Settings::frames_in_flight, -1, 3},
    {"msaa", nullptr, &Settings::msaa, 1, 8},
    {"render_scale", nullptr, &Settings::render_scale, 50, 200},     // effects2; perf4: above 100 supersampled
    {"upscaling", nullptr, &Settings::upscaling, 0, 1},
    {"dither", &Settings::dither, nullptr, 0, 0},
    {"hd_textures", &Settings::hd_textures, nullptr, 0, 0},
    {"xbox_textures", &Settings::xbox_textures, nullptr, 0, 0},   // xboximport
    {"hd_texture_memory", nullptr, &Settings::hd_texture_memory, 0, 2},   // texpack
    {"car_detail_highest", &Settings::car_detail_highest, nullptr, 0, 0},
    {"car_reflections", nullptr, &Settings::car_reflections, 0, 2},
    {"reflect_distance", nullptr, &Settings::reflect_distance, 0, 2},
    {"reflect_detail", nullptr, &Settings::reflect_detail, 0, 2},
    {"reflect_update", nullptr, &Settings::reflect_update, 0, 1},
    {"reflect_resolution", nullptr, &Settings::reflect_resolution, 0, 1},
    {"shadows", &Settings::shadows, nullptr, 0, 0},
    {"skid_marks", &Settings::skid_marks, nullptr, 0, 0},
    {"specular", &Settings::specular, nullptr, 0, 0},
    {"sun", &Settings::sun, nullptr, 0, 0},
    {"coronas", &Settings::coronas, nullptr, 0, 0},
    {"whole_track", &Settings::whole_track, nullptr, 0, 0},
    {"motion_blur", &Settings::motion_blur, nullptr, 0, 0},
    {"radial_blur", nullptr, &Settings::radial_blur, 0, 100},
    {"bloom", &Settings::bloom, nullptr, 0, 0},
    {"bloom_level", nullptr, &Settings::bloom_level, 1, 2},
    {"post_pc", &Settings::post_pc, nullptr, 0, 0},
    {"sparks", nullptr, &Settings::sparks, 0, 3},                           // levels; true / false still read
    {"scrapes", &Settings::scrapes, nullptr, 0, 0},
    {"popcorn", nullptr, &Settings::popcorn, 0, 3},
    {"damage", &Settings::damage, nullptr, 0, 0},
    {"glass_damage", &Settings::glass_damage, nullptr, 0, 0},
    {"fov", nullptr, &Settings::fov, 0, kFovMax},
    {"fov_correction", &Settings::fov_correction, nullptr, 0, 0},
    {"camera_distance", nullptr, &Settings::camera_distance, 90, 150},   // 1.1 (chase camera, drawn only)
    {"camera_height", nullptr, &Settings::camera_height, 0, 100},
    {"car_paint", nullptr, &Settings::car_paint, 0, 1},                   // carpaint (drawn only)
    {"paint_red", nullptr, &Settings::paint_red, 0, 255},
    {"paint_green", nullptr, &Settings::paint_green, 0, 255},
    {"paint_blue", nullptr, &Settings::paint_blue, 0, 255},
    {"car_decals", &Settings::car_decals, nullptr, 0, 0},
    {"p2_car_paint", nullptr, &Settings::p2_car_paint, 0, 1},             // padpaint (drawn only)
    {"p2_paint_red", nullptr, &Settings::p2_paint_red, 0, 255},
    {"p2_paint_green", nullptr, &Settings::p2_paint_green, 0, 255},
    {"p2_paint_blue", nullptr, &Settings::p2_paint_blue, 0, 255},
    {"p2_car_decals", &Settings::p2_car_decals, nullptr, 0, 0},
    {"paint_finish", nullptr, &Settings::paint_finish, 0, 3},   // 3 chrome
    {"decal_paint", nullptr, &Settings::decal_paint, 0, 1},
    {"decal_red", nullptr, &Settings::decal_red, 0, 255},
    {"decal_green", nullptr, &Settings::decal_green, 0, 255},
    {"decal_blue", nullptr, &Settings::decal_blue, 0, 255},
    {"wheel_paint", nullptr, &Settings::wheel_paint, 0, 1},
    {"wheel_red", nullptr, &Settings::wheel_red, 0, 255},
    {"wheel_green", nullptr, &Settings::wheel_green, 0, 255},
    {"wheel_blue", nullptr, &Settings::wheel_blue, 0, 255},
    {"flame_paint", nullptr, &Settings::flame_paint, 0, 1},
    {"flame_red", nullptr, &Settings::flame_red, 0, 255},
    {"flame_green", nullptr, &Settings::flame_green, 0, 255},
    {"flame_blue", nullptr, &Settings::flame_blue, 0, 255},
    {"p2_decal_paint", nullptr, &Settings::p2_decal_paint, 0, 1},
    {"p2_decal_red", nullptr, &Settings::p2_decal_red, 0, 255},
    {"p2_decal_green", nullptr, &Settings::p2_decal_green, 0, 255},
    {"p2_decal_blue", nullptr, &Settings::p2_decal_blue, 0, 255},
    {"p2_wheel_paint", nullptr, &Settings::p2_wheel_paint, 0, 1},
    {"p2_wheel_red", nullptr, &Settings::p2_wheel_red, 0, 255},
    {"p2_wheel_green", nullptr, &Settings::p2_wheel_green, 0, 255},
    {"p2_wheel_blue", nullptr, &Settings::p2_wheel_blue, 0, 255},
    {"p2_flame_paint", nullptr, &Settings::p2_flame_paint, 0, 1},
    {"p2_flame_red", nullptr, &Settings::p2_flame_red, 0, 255},
    {"p2_flame_green", nullptr, &Settings::p2_flame_green, 0, 255},
    {"p2_flame_blue", nullptr, &Settings::p2_flame_blue, 0, 255},
    {"time_of_day", nullptr, &Settings::time_of_day, 0, 1},               // night (drawn only)
    {"moon", &Settings::moon, nullptr, 0, 0},
    {"surface_detail", &Settings::surface_detail, nullptr, 0, 0},
    {"ambient_occlusion", &Settings::ambient_occlusion, nullptr, 0, 0},
    {"sun_shadows", &Settings::sun_shadows, nullptr, 0, 0},                // sunshadow (drawn only)
    {"prop_shadows", &Settings::prop_shadows, nullptr, 0, 0},
    {"tunnel_lights", nullptr, &Settings::tunnel_lights, 0, 3},           // nightfix, xboxglow (drawn only; 3 read as 2)
    {"weather", nullptr, &Settings::weather, 0, 1},                       // weather (drawn only)
    {"rain_volume", nullptr, &Settings::rain_volume, 0, 200},              // weather (the rain's sound)
    {"fps_view", nullptr, &Settings::fps_view, 0, 3},
    {"fps_corner", nullptr, &Settings::fps_corner, 0, 3},
    {"skip_hint", &Settings::skip_hint, nullptr, 0, 0},
    {"button_prompts", nullptr, &Settings::button_prompts, 0, 6},
    {"speed_units", nullptr, &Settings::speed_units, 0, 1},   // units1
    {"date_format", nullptr, &Settings::date_format, 0, 1},
    {"photo_row", &Settings::photo_row, nullptr, 0, 0},
    {"settings_back_keeps", &Settings::settings_back_keeps, nullptr, 0, 0},   // settingsback (SETTINGS BACK BUTTON)
    {"battery_saver", &Settings::battery_saver, nullptr, 0, 0},
    {"launcher_at_start", &Settings::launcher_at_start, nullptr, 0, 0},
    {"playlist_mode", nullptr, &Settings::playlist_mode, 0, 2},   // custom soundtrack (remaster-features)
    {"custom_music_volume", nullptr, &Settings::custom_music_volume, 0, 200},
    {"custom_music_loudness", nullptr, &Settings::custom_music_loudness, 0, 1},   // musicloud (CUSTOM MUSIC LOUDNESS)
    {"sound_output", nullptr, &Settings::sound_output, 0, 1},                   // audioq (SOUND OUTPUT: 0 Clean, 1 Original)
    {"other_music_apps", nullptr, &Settings::other_music_apps, 0, 1},
    {"screen_flashes", nullptr, &Settings::screen_flashes, 0, 1},         // accessibility
    {"hud_colour_filter", nullptr, &Settings::hud_colour_filter, 0, 3},
    {"hud_size", nullptr, &Settings::hud_size, 0, 3},
    {"boost_mode", nullptr, &Settings::boost_mode, 0, 1},
    {"ghost", nullptr, &Settings::ghost, 0, 1},
    {"speedrun_timer", nullptr, &Settings::speedrun_timer, 0, 2},
    {"replays", nullptr, &Settings::replays, 0, 1},                       // replayview
    {"instant_restart", nullptr, &Settings::instant_restart, 0, 1},
    {"mirror_mode", &Settings::mirror_mode, nullptr, 0, 0},              // gameopts (MIRROR MODE)
    {"crashbreaker_all_modes", &Settings::crashbreaker_all, nullptr, 0, 0},   // gameopts (CRASHBREAKER IN EVERY MODE)
    {"crashbreaker_cars", nullptr, &Settings::crashbreaker_cars, 0, 3},   // gameopts (CRASHBREAKER AFTER)
    {"crashbreaker_full", &Settings::crashbreaker_full, nullptr, 0, 0},
    {"party_crazy_ai", nullptr, &Settings::party_crazy_ai, 0, 3},
    {"party_moon_jump", nullptr, &Settings::party_moon_jump, 0, 3},
    {"party_crash_on_demand", &Settings::party_crash, nullptr, 0, 0},
    {"party_ai_driver", &Settings::party_ai_driver, nullptr, 0, 0},
    {"party_kamikaze_traffic", &Settings::party_kamikaze, nullptr, 0, 0},
    {"party_tuk_tuks", &Settings::party_tuk_tuks, nullptr, 0, 0},
    {"traffic_check", nullptr, &Settings::traffic_check, 0, 2},          // trafficcheck (TRAFFIC CHECKING: Off, Revenge, Extreme)
    {"rumble", nullptr, &Settings::rumble, 0, 1},
    {"rumble_strength", nullptr, &Settings::rumble_strength, 10, 100},
    {"rumble_triggers", &Settings::rumble_triggers, nullptr, 0, 0},
    {"analog_pedals", &Settings::analog_pedals, nullptr, 0, 0},
    {"adaptive_triggers", nullptr, &Settings::adaptive_triggers, 0, 1},   // pad1 (DualSense adaptive triggers)
    {"adaptive_triggers_strength", nullptr, &Settings::adaptive_triggers_strength, 10, 100},
    {"series_shoulders", nullptr, &Settings::series_shoulders, 0, 1},     // car series on L1 / R1
    {"car_stats", nullptr, &Settings::car_stats, 0, 1},                   // GRIP / ACCELERATION on SELECT CAR
    {"turn_signals", nullptr, &Settings::turn_signals, 0, 1},
    {"road_rage_parts", nullptr, &Settings::road_rage_parts, 0, 1},
    {"garage_camera", &Settings::garage_camera, nullptr, 0, 0},
    {"orbit_camera", &Settings::orbit_camera, nullptr, 0, 0},
    {"boot_to", nullptr, &Settings::boot_to, 0, 4},
    {"idle_pause", &Settings::idle_pause, nullptr, 0, 0},
    {"long_event_end", &Settings::long_event_end, nullptr, 0, 0},
    // the port's gameplay and content additions, off by default
    {"extra_traffic", &Settings::extra_traffic, nullptr, 0, 0},
    {"extra_laps", &Settings::extra_laps, nullptr, 0, 0},
    {"extra_road_rage_rivals", &Settings::extra_road_rage_rivals, nullptr, 0, 0},
    {"extra_timed_elimination", &Settings::extra_timed_elimination, nullptr, 0, 0},
    {"extra_transmission", &Settings::extra_transmission, nullptr, 0, 0},
    {"extra_start", &Settings::extra_start, nullptr, 0, 0},
    {"extra_rival_style", &Settings::extra_rival_style, nullptr, 0, 0},
    {"extra_burnout_points", &Settings::extra_burnout_points, nullptr, 0, 0},
    {"extra_time_limit", &Settings::extra_time_limit, nullptr, 0, 0},
    {"extra_traffic_pattern", &Settings::extra_traffic_pattern, nullptr, 0, 0},
    {"extra_rivals_cars", &Settings::extra_rivals_cars, nullptr, 0, 0},
    {"extra_traffic_check", &Settings::extra_traffic_check, nullptr, 0, 0},
    {"extra_eliminator", &Settings::extra_eliminator, nullptr, 0, 0},
    {"extra_more_rivals", &Settings::extra_more_rivals, nullptr, 0, 0},
    {"extra_heavyweights", &Settings::extra_heavyweights, nullptr, 0, 0},
    {"extra_traffic_series", &Settings::extra_traffic_series, nullptr, 0, 0},
    {"extra_car_viewer", &Settings::extra_car_viewer, nullptr, 0, 0},
    {"extra_custom_cars", nullptr, &Settings::extra_custom_cars, -1, 1},
    {"extra_night", &Settings::extra_night, nullptr, 0, 0},   // EXPERIMENTAL
    {"extra_rain", &Settings::extra_rain, nullptr, 0, 0},
    {"night_world_tour", nullptr, &Settings::night_world_tour, 0, 2},
    {"rain_world_tour", nullptr, &Settings::rain_world_tour, 0, 2},
    {"extra_beta_cars", nullptr, &Settings::extra_beta_cars, -1, 1},
    {"rpm_meter", &Settings::rpm_meter, nullptr, 0, 0},                   // hudmods (RPM METER, drawn only)
    {"boost_shake", &Settings::boost_shake, nullptr, 0, 0},               // hudmods (BOOST BAR SHAKE, drawn only)
    {"takedown_pitch", &Settings::takedown_pitch, nullptr, 0, 0},         // hudmods (TAKEDOWN STREAK PITCH, sound only)
    {"orbit_style", nullptr, &Settings::orbit_style, 0, 1},
    {"camera_roll", nullptr, &Settings::camera_roll, 0, 2},
    {"finish_camera", nullptr, &Settings::finish_camera, 0, 1},
    {"driver_labels", nullptr, &Settings::driver_labels, 0, 3},           // names / distance over the rival cars
    {"crash_camera", &Settings::crash_camera, nullptr, 0, 0},
    {"replay_camera_stay", &Settings::replay_camera_stay, nullptr, 0, 0}, // replaycams (drawn only)
    {"deformation", nullptr, &Settings::deformation, 0, 4},
    {"record_replays", nullptr, &Settings::record_replays, 0, 1},
    {"developer_mods", nullptr, &Settings::developer_mods, 0, 1},
    {"voices", nullptr, &Settings::voices, 0, 1},                         // 1.3.0 VOICES (0 the language's, 1 English)
    {"upload_batch", &Settings::upload_batch, nullptr, 0, 0},             // uploadbatch (ini only: the route's batched uploads)
    {"graphics_api", nullptr, &Settings::graphics_api, 0, 2},             // d3d12 (GRAPHICS API: Auto / Vulkan / D3D12, Windows)
    {"scene_depth", nullptr, &Settings::scene_depth, -1, 1},              // scenedepth (ini only: -1 the renderer's choice)
#if defined(__vita__)
    // the Vita page's own rows (vita_settings.ini only: the PC file keeps its keys)
    {"vita_msaa", nullptr, &Settings::vita_msaa, 0, 8},                   // ANTI-ALIASING 0 / 2 / 4 (vita_clamp: 8 -> 4)
    {"vita_blur_div", nullptr, &Settings::vita_blur_div, 0, 4},           // BOOST BLUR SIZE 4 Quarter / 2 Half / 0 Off
    {"vita_speed_blur", nullptr, &Settings::vita_speed_blur, 0, 1},       // SPEED BLUR
    {"vita_rear_touch", nullptr, &Settings::vita_rear_touch, 0, 1},       // REAR TOUCH L2 / R2
    {"vita_dynq", nullptr, &Settings::vita_dynq, 0, 2},                   // DYNAMIC QUALITY Off / AA only
    {"vita_fps", nullptr, &Settings::vita_frame_rate, 0, 3},              // FRAME RATE 0 60/30, 1 30, 2 60, 3 45 (new key: older inis held 0)
    {"vita_detail", nullptr, &Settings::vita_detail, 0, 1},               // DETAIL Full / Performance
#endif
};

const char* const kFilterNames[] = {"point", "bilinear", "trilinear", "aniso2", "aniso4", "aniso8", "aniso16"};

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

}  // namespace

const char* preset_name(Preset p) {
    switch (p) {
    case Preset::kPs2: return "PS2 ORIGINAL";
    case Preset::kLow: return "LOW";
    case Preset::kMedium: return "MEDIUM";
    case Preset::kHigh: return "HIGH";
    case Preset::kUltra: return "ULTRA";
    case Preset::kCustom: break;
    }
    return "CUSTOM";
}

const char* level_name(int level) {
    switch (level) {
    case kLevelOff: return "Off";
    case kLevelLow: return "Low";
    case kLevelMedium: return "Medium";
    default: return "High";
    }
}

Settings on_battery(Settings s) {
    if (!s.battery_saver) return s;
    if (s.frame_cap <= 0 || s.frame_cap > 60) s.frame_cap = 60;   // (Auto and unlimited alike)
    s.sparks = std::min(s.sparks, int(kLevelMedium));
    s.popcorn = std::min(s.popcorn, int(kLevelMedium));
    return s;
}

std::size_t render_scale_index(int percent) {
    std::size_t best = 0;
    for (std::size_t i = 1; i < std::size(kRenderScales); ++i)
        if (std::abs(kRenderScales[i] - percent) < std::abs(kRenderScales[best] - percent)) best = i;
    return best;
}

int level_percent(int level) { return level <= kLevelOff ? 0 : level == kLevelLow ? 25 : level == kLevelMedium ? 50 : 100; }

Settings with_preset(Settings s, Preset p) {
    if (p == Preset::kCustom) return s;
    const Settings d{};   // High = the defaults
    s.msaa = d.msaa;
    s.render_scale = d.render_scale;
    s.filter = d.filter;
    s.car_detail_highest = d.car_detail_highest;
    s.car_reflections = d.car_reflections;
    s.reflect_distance = d.reflect_distance;   // the game's map (ULTRA below)
    s.reflect_detail = d.reflect_detail;
    s.reflect_update = d.reflect_update;
    s.reflect_resolution = d.reflect_resolution;
    s.shadows = s.skid_marks = s.specular = s.sun = s.coronas = true;
    s.whole_track = true;
    s.motion_blur = d.motion_blur;
    s.radial_blur = d.radial_blur;
    s.bloom = d.bloom;
    s.bloom_level = d.bloom_level;
    s.post_pc = d.post_pc;
    s.scrapes = true;
    s.sparks = d.sparks;
    s.popcorn = d.popcorn;
    s.damage = s.glass_damage = true;
    switch (p) {
    case Preset::kPs2:      // the PS2's look: no AA, bilinear, the GS's post buffers
        s.msaa = 1;
        s.car_reflections = 1;   // the game's own env pass (the exact original picture)
        s.bloom_level = 2;       // the game's own bloom strength
        s.filter = Filter::kBilinear;
        s.post_pc = false;
        s.whole_track = false;
        s.sun_shadows = false;   // a remaster feature (the other presets leave the row as it is)
        s.tunnel_lights = 0;     // TUNNEL LIGHTS Game, the PS2's look (the other presets leave it)
        break;
    case Preset::kLow:      // weak GPUs: no AA, no full-screen passes
        s.msaa = 1;
        s.car_reflections = 1;
        s.filter = Filter::kTrilinear;
        s.specular = false;
        s.motion_blur = false;
        s.radial_blur = 0;
        s.bloom = false;
        s.post_pc = false;
        s.render_scale = 75;         // the 3D picture at 75 % of the window
        s.sparks = kLevelLow;        // a quarter of the sparks and of the crash debris
        s.popcorn = kLevelLow;
        s.sun_shadows = false;       // the extra pass is for faster cards
        break;
    case Preset::kMedium:
        s.msaa = 2;
        s.filter = Filter::kAniso4;
        s.post_pc = false;
        s.sparks = kLevelMedium;     // half of them
        s.popcorn = kLevelMedium;
        break;
    case Preset::kHigh:
        break;
    case Preset::kUltra:
        s.msaa = 8;
        s.car_detail_highest = true;
        s.reflect_distance = 1;   // 200 m with the props and the cars
        s.reflect_detail = 2;
        s.reflect_resolution = 1;   // 256 px faces
        break;
    case Preset::kCustom:
        break;
    }
    return s;
}

Preset matching_preset(const Settings& s) {
    for (Preset p : {Preset::kHigh, Preset::kPs2, Preset::kLow, Preset::kMedium, Preset::kUltra})
        if (with_preset(s, p) == s) return p;
    return Preset::kCustom;
}

std::string to_ini(const Settings& s) {
    std::string out = "# Burnout 3 port: PC settings (settings1, docs/pc-settings.md). Drawn-only and host-only values.\n";
    out += "version = " + std::to_string(kIniVersion) + "\n";
    for (const Key& k : kKeys) {
        out += k.name;
        out += " = ";
        if (k.flag) out += (s.*(k.flag)) ? "true" : "false";
        else out += std::to_string(s.*(k.num));
        out += '\n';
        if (std::strcmp(k.name, "msaa") == 0) {
            out += "filter = ";
            out += kFilterNames[static_cast<int>(s.filter)];
            out += '\n';
        }
    }
    out += "hd_pack_dir = ";   // a path (the rest of the line, as written)
    out += s.hd_pack_dir;
    out += '\n';
    out += "music_folder = ";   // a path, as hd_pack_dir
    out += s.music_folder;
    out += '\n';
    out += "language = ";   // a disc's language code, empty for English
    out += s.language;
    out += '\n';
    return out;
}

Settings from_ini(std::string_view text, std::vector<std::string>* warnings, int* version_out) {
    Settings s;
    bool have_fps_view = false;   // `fps_view` wins over the older `fps_counter`, whatever their order
    int version = 0;              // the file's `version` (0: none)
    auto warn = [&](const std::string& w) { if (warnings) warnings->push_back(w); };
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = trim(text.substr(0, nl));
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (line.empty() || line.front() == '#' || line.front() == ';' || line.front() == '[') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) { warn("no '=': " + std::string(line)); continue; }
        const std::string_view key = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
        if (key == "version") {
            version = std::atoi(std::string(val).c_str());
            continue;
        }
        if (key == "hd_pack_dir") {   // a path, not a number
            if (val.find_first_of("\r\n") != std::string_view::npos) warn("hd_pack_dir: not one line");
            else s.hd_pack_dir = std::string(val);
            continue;
        }
        if (key == "music_folder") {   // a path, not a number
            if (val.find_first_of("\r\n") != std::string_view::npos) warn("music_folder: not one line");
            else s.music_folder = std::string(val);
            continue;
        }
        if (key == "language") {   // two letters (a disc's GLOBAL<code>.BIN) or empty
            const bool ok = val.empty() || (val.size() == 2 && std::isalpha(static_cast<unsigned char>(val[0])) && std::isalpha(static_cast<unsigned char>(val[1])));
            if (!ok) warn("language: " + std::string(val));
            else {
                s.language = std::string(val);
                for (char& c : s.language) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            }
            continue;
        }
        if (key == "fps_counter") {   // before the views: on = the standard view
            if (val == "true" || val == "1" || val == "on") { if (!have_fps_view) s.fps_view = 2; }
            else if (val == "false" || val == "0" || val == "off") { if (!have_fps_view) s.fps_view = 0; }
            else warn("fps_counter: " + std::string(val));
            continue;
        }
        if (key == "fps_view") have_fps_view = true;
        if (key == "filter") {
            bool ok = false;
            for (int i = 0; i < 7; ++i)
                if (val == kFilterNames[i]) { s.filter = static_cast<Filter>(i); ok = true; }
            if (!ok) warn("filter: " + std::string(val));
            continue;
        }
        const Key* found = nullptr;
        for (const Key& k : kKeys) if (key == k.name) found = &k;
        if (!found) { warn("unknown key " + std::string(key)); continue; }
        if (found->flag) {
            if (val == "true" || val == "1" || val == "on") s.*(found->flag) = true;
            else if (val == "false" || val == "0" || val == "off") s.*(found->flag) = false;
            else warn(std::string(key) + ": " + std::string(val));
        } else {
            std::string v(val);
            if (found->num == &Settings::sparks || found->num == &Settings::popcorn) {   // the old on / off rows
                if (v == "true" || v == "on") v = "3";
                else if (v == "false" || v == "off") v = "0";
            }
            char* end = nullptr;
            const long n = std::strtol(v.c_str(), &end, 10);
            if (v.empty() || *end || n < found->lo || n > found->hi) { warn(std::string(key) + ": " + v); continue; }
            s.*(found->num) = int(n);
        }
    }
    if (s.msaa != 1 && s.msaa != 2 && s.msaa != 4 && s.msaa != 8) { warn("msaa: not 1, 2, 4 or 8"); s.msaa = Settings{}.msaa; }
    if (s.fov != 0 && (s.fov < kFovMin || s.fov > kFovMax)) { warn("fov: out of range"); s.fov = 0; }
    if (s.camera_distance % 10) { warn("camera_distance: 90..150 in steps of 10"); s.camera_distance = 100; }
    if (s.camera_height % 25) { warn("camera_height: 0..100 in steps of 25"); s.camera_height = 0; }
    if (s.frames_in_flight == 0) { warn("frames_in_flight: 1..3 or -1"); s.frames_in_flight = -1; }
    // version 1 -> 2: series_shoulders was written 0 because 0 was its default (nobody chose Off: it was already off);
    // the default is On now
    if (version > 0 && version < 2 && s.series_shoulders == 0) s.series_shoulders = 1;
    // version 1, 2 -> 3 (slowcpu, Fable): frame_cap was written 0 because Unlimited was the default; the default is
    // Auto now (unlimited, or 60 on a CPU of 4 logical processors or fewer).
    if (version > 0 && version < 3 && s.frame_cap == 0) s.frame_cap = kFrameCapAuto;   // (a file without `version`: as written)
    // version 1..3 -> 4 (extras): the CUSTOM / BETA series were there whenever their folder held cars: -1 until the
    // folder is looked at (resolve_extra_cars)
    if (version > 0 && version < 4) s.extra_custom_cars = s.extra_beta_cars = -1;
    if (s.tunnel_lights == 3) s.tunnel_lights = 2;   // the withdrawn Xbox all lamps reads as Xbox
#if defined(__vita__)
    {   // the Vita's load clamps (an old ini cannot keep a harmful value of a row the Vita page hides)
        std::vector<std::string> moved;
        vita_clamp(s, &moved);
        for (const std::string& m : moved) {
            std::printf("[b3settings] VITA-SET clamp: %s\n", m.c_str());
            warn("vita clamp: " + m);
        }
    }
#endif
    if (version_out) *version_out = version;
    return s;
}

void vita_clamp(Settings& s, std::vector<std::string>* changes) {
    const auto put_flag = [&](bool& v, bool to, const char* name) {
        if (v == to) return;
        if (changes) changes->push_back(std::string(name) + (to ? " -> on" : " -> off"));
        v = to;
    };
    const auto put_num = [&](int& v, int to, const char* name) {
        if (v == to) return;
        if (changes) changes->push_back(std::string(name) + " " + std::to_string(v) + " -> " + std::to_string(to));
        v = to;
    };
    put_flag(s.sun_shadows, false, "sun_shadows");   // the GXM draws no shadow map; it fades the car shadows to 30 %
    put_flag(s.prop_shadows, false, "prop_shadows"); // with SUN SHADOWS it turns GPU-20 off (about -2 fps)
    put_flag(s.battery_saver, false, "battery_saver");   // the power stub's ON_BATTERY
    put_num(s.frame_cap, kFrameCapAuto, "frame_cap");    // a set cap runs the CPU limiter against the VBlank
    put_num(s.tunnel_lights, 0, "tunnel_lights");        // Glow / Xbox are not drawn on the Vita
    // CAR PAINT (every layer): nothing on the Vita draws a custom paint; Custom shows the game's reference colour
    for (int* p : {&s.car_paint, &s.p2_car_paint, &s.decal_paint, &s.wheel_paint, &s.flame_paint, &s.p2_decal_paint, &s.p2_wheel_paint,
                   &s.p2_flame_paint})
        put_num(*p, 0, "car paint layer");
    put_num(s.vita_msaa, s.vita_msaa >= 4 ? 4 : s.vita_msaa >= 2 ? 2 : 0, "vita_msaa");
    put_num(s.vita_blur_div, s.vita_blur_div == 2 || s.vita_blur_div == 0 ? s.vita_blur_div : 4, "vita_blur_div");
    put_num(s.vita_speed_blur, s.vita_speed_blur ? 1 : 0, "vita_speed_blur");
    put_num(s.vita_rear_touch, s.vita_rear_touch ? 1 : 0, "vita_rear_touch");
    put_num(s.vita_dynq, std::clamp(s.vita_dynq, 0, 1), "vita_dynq");
    put_num(s.vita_frame_rate, std::clamp(s.vita_frame_rate, 0, 3), "vita_fps");   // FRAMERATE
    put_num(s.vita_detail, std::clamp(s.vita_detail, 0, 1), "vita_detail");
    // those tabs are not on the Vita's page, so their values are the defaults whatever an older ini holds (a hidden row
    // could not be changed back)
    Settings d;
    d.car_reflections = 1;   // the game's own reflections: enhanced (2, the PC default) is slower and not on the PS2
    for (auto [v, to, name] : {std::tuple<int*, int, const char*>{&s.vita_msaa, d.vita_msaa, "vita_msaa"},
                               {&s.vita_blur_div, d.vita_blur_div, "vita_blur_div"}, {&s.vita_speed_blur, d.vita_speed_blur, "vita_speed_blur"},
                               {&s.vita_dynq, d.vita_dynq, "vita_dynq"},
                               {&s.vita_detail, d.vita_detail, "vita_detail"}, {&s.sparks, d.sparks, "sparks"}, {&s.popcorn, d.popcorn, "popcorn"},
                               {&s.car_reflections, d.car_reflections, "car_reflections"}, {&s.reflect_distance, d.reflect_distance, "reflect_distance"},
                               {&s.reflect_detail, d.reflect_detail, "reflect_detail"}, {&s.reflect_update, d.reflect_update, "reflect_update"},
                               {&s.reflect_resolution, d.reflect_resolution, "reflect_resolution"}, {&s.paint_finish, d.paint_finish, "paint_finish"},
                               {&s.series_shoulders, d.series_shoulders, "series_shoulders"}, {&s.turn_signals, d.turn_signals, "turn_signals"}})
        put_num(*v, to, name);
    for (auto [v, to, name] : {std::tuple<bool*, bool, const char*>{&s.motion_blur, d.motion_blur, "motion_blur"},
                               {&s.scrapes, d.scrapes, "scrapes"}, {&s.damage, d.damage, "damage"}, {&s.glass_damage, d.glass_damage, "glass_damage"},
                               {&s.car_decals, d.car_decals, "car_decals"}, {&s.car_detail_highest, d.car_detail_highest, "car_detail_highest"},
                               {&s.garage_camera, d.garage_camera, "garage_camera"}})
        put_flag(*v, to, name);
}

Settings with_vita_preset(Settings s, VitaPreset p) {
    if (p == VitaPreset::kCustom) return s;
    s = with_preset(s, Preset::kPs2);
    s.sun_shadows = s.prop_shadows = false;   // (the clamps' values)
    s.tunnel_lights = 0;
    if (p == VitaPreset::kPs2) {   // the PS2's picture: no MSAA, the blur buffers at its size, its speed blur
        s.vita_msaa = 0;
        s.vita_blur_div = 2;
        s.vita_speed_blur = 1;
    } else {                       // VITA: 2x MSAA, quarter-size blur buffers, the PS2's speed blur (BLUR-4)
        s.vita_msaa = 2;
        s.vita_blur_div = 4;
        s.vita_speed_blur = 1;
    }
    return s;
}

VitaPreset matching_vita_preset(const Settings& s) {
    for (VitaPreset p : {VitaPreset::kVita, VitaPreset::kPs2})
        if (with_vita_preset(s, p) == s) return p;
    return VitaPreset::kCustom;
}

const char* vita_preset_name(VitaPreset p) {
    switch (p) {
    case VitaPreset::kPs2: return "PS2 ORIGINAL";
    case VitaPreset::kVita: return "VITA";
    case VitaPreset::kCustom: break;
    }
    return "CUSTOM";
}

std::uint32_t extras_bits(const Settings& s) {
    std::uint32_t b = 0;
    const std::pair<bool, std::uint32_t> on[] = {
        {s.extra_traffic, kExtraTraffic}, {s.extra_laps, kExtraLaps}, {s.extra_road_rage_rivals, kExtraRoadRageRivals}, {s.extra_timed_elimination, kExtraTimedElimination},
        {s.extra_transmission, kExtraTransmission}, {s.extra_start, kExtraStart}, {s.extra_rival_style, kExtraRivalStyle},
        {s.extra_burnout_points, kExtraBurnoutPoints}, {s.extra_time_limit, kExtraTimeLimit},
        {s.extra_traffic_pattern, kExtraTrafficPattern}, {s.extra_rivals_cars, kExtraRivalsCars},
        {s.extra_traffic_check, kExtraTrafficCheck}, {s.extra_eliminator, kExtraEliminator},
        {s.extra_more_rivals, kExtraMoreRivals}, {s.extra_heavyweights, kExtraHeavyweights},
        {s.extra_traffic_series, kExtraTrafficSeries}, {s.extra_car_viewer, kExtraCarViewer},
        {s.extra_custom_cars != 0, kExtraCustomCars}, {s.extra_beta_cars != 0, kExtraBetaCars},
        {s.extra_night, kExtraNight}, {s.extra_rain, kExtraRain},
    };
    for (const auto& [o, bit] : on) if (o) b |= bit;
    if (s.extra_night) b |= std::uint32_t(std::clamp(s.night_world_tour, 0, 2)) << 25;   // (World Tour's only with its row)
    if (s.extra_rain) b |= std::uint32_t(std::clamp(s.rain_world_tour, 0, 2)) << 27;
    return b;
}

bool resolve_extra_cars(Settings& s, bool custom_has_cars, bool beta_has_cars) {
    bool changed = false;
    if (s.extra_custom_cars < 0) { s.extra_custom_cars = custom_has_cars ? 1 : 0; changed = true; }
    if (s.extra_beta_cars < 0) { s.extra_beta_cars = beta_has_cars ? 1 : 0; changed = true; }
    return changed;
}

bool load_file(const std::string& path, Settings& s, std::string* why) {
    std::ifstream f(b3io::u8path(path), std::ios::binary);   // UTF-8 path (Windows: opened wide)
    if (!f) { if (why) *why = "no file " + path; return false; }
    std::stringstream ss;
    ss << f.rdbuf();
    std::vector<std::string> w;
    s = from_ini(ss.str(), &w);
    paths_from_install(s, b3io::exe_dir());
    if (why && !w.empty()) *why = w.front();
    return true;
}

void paths_to_install(Settings& s, const std::filesystem::path& install) {
    s.hd_pack_dir = b3io::install_relative(s.hd_pack_dir, install);
    s.music_folder = b3io::install_relative(s.music_folder, install);
}
void paths_from_install(Settings& s, const std::filesystem::path& install) {
    s.hd_pack_dir = b3io::install_resolved(s.hd_pack_dir, install);
    s.music_folder = b3io::install_resolved(s.music_folder, install);
}

bool save_file(const std::string& path, const Settings& s, std::string* why) {
    Settings out = s;
    paths_to_install(out, b3io::exe_dir());
    return b3io::replace_file(b3io::u8path(path), to_ini(out), why);   // path.tmp, flushed, then one replace
}

Settings merge_changes(const Settings& base, const Settings& mine, const Settings& disk) {
    Settings out = mine;
    for (const Key& k : kKeys) {
        if (k.flag && mine.*(k.flag) == base.*(k.flag)) out.*(k.flag) = disk.*(k.flag);
        if (k.num && mine.*(k.num) == base.*(k.num)) out.*(k.num) = disk.*(k.num);
    }
    if (mine.filter == base.filter) out.filter = disk.filter;
    if (mine.hd_pack_dir == base.hd_pack_dir) out.hd_pack_dir = disk.hd_pack_dir;
    if (mine.music_folder == base.music_folder) out.music_folder = disk.music_folder;
    if (mine.language == base.language) out.language = disk.language;
    return out;
}

bool save_merged(const std::string& path, const Settings& base, Settings& mine, std::string* why) {
    Settings disk = base;
    load_file(path, disk);   // no file: nothing else wrote it
    mine = merge_changes(base, mine, disk);
    return save_file(path, mine, why);
}

std::vector<std::uint8_t> hset_encode(const Settings& s, std::uint32_t serial) {
    const std::string body = to_ini(s);
    std::vector<std::uint8_t> out(16 + ((body.size() + 15) & ~std::size_t(15)), 0);
    const std::uint32_t head[4] = {kHsetMagic, serial, std::uint32_t(body.size()), 0};
    std::memcpy(out.data(), head, 16);
    std::memcpy(out.data() + 16, body.data(), body.size());
    if (out.size() > kHsetMax) out.resize(0);
    return out;
}

std::optional<std::uint32_t> hset_serial(const std::uint8_t* h, std::uint32_t* bytes) {
    std::uint32_t head[4];
    std::memcpy(head, h, 16);
    if (head[0] != kHsetMagic || head[2] > kHsetMax - 16) return std::nullopt;
    if (bytes) *bytes = head[2];
    return head[1];
}

float fov_tangent_scale(int fov) {
    if (fov <= 0 || fov == kGameFov) return 1.0f;
    const double half = 3.14159265358979323846 / 360.0;
    return float(std::tan(double(fov) * half) / std::tan(double(kGameFov) * half));
}

}  // namespace b3settings
