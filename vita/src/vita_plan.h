// the eboot's run plan (vita/src/vita_main.cpp): the ordered test runs, one a launch, and the embedded test card.
#ifndef B3_VITA_PLAN_H
#define B3_VITA_PLAN_H

#include <cstddef>
#include <string>
#include <vector>

#ifndef B3VITA_BEAT_DEFAULT
#define B3VITA_BEAT_DEFAULT ""
#endif

namespace b3vita {
// The plan's run `index`: its name, native_play's arguments and the environment (NAME=VALUE); false past the end.
bool plan_item(int index, std::string& name, std::vector<std::string>& args, std::vector<std::string>& env);
// free play as a player gets it (the 60 mode with the release defaults, the pad, no time limit, no measurements, the
// saves in ux0:data/burnout3/card); name "play"
void play_item(std::string& name, std::vector<std::string>& args, std::vector<std::string>& env);
// B3VITA_MSAA=4 and B3VITA_REAR_TOUCH=1, which play_item set before vita_main.cpp's PLAY bridge took them from the
// settings: the plan items built on play_item add them back
void play_item_settings_env(std::vector<std::string>& env);
// B3VITA_PLAN_COUNT (vita/CMakeLists.txt): the plan's launches this eboot runs (0: unbounded); a launch index at or
// past it runs play_item instead
int plan_count();
// The test card's profile-1.sav embedded at build time (B3VITA_CARD; none: size 0)
const unsigned char* card_data();
std::size_t card_size();
}  // namespace b3vita

#endif
