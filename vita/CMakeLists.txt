# vita1: the PS Vita build of native_play. VitaSDK's toolchain; Ninja.
#   cmake -S vita -B <build> -G Ninja -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake [-DB3VITA_CARD=<profile-1.sav>]
#   cmake --build <build> -j 8
# The game code (gen/native, ~5,000 units) is the same as the PC's (Makefile: NGENFLAGS, -DB3_PS2_FLOAT=1); the platform
# layer (src/native, src/b3host, src/audio, ...) is the Makefile's NATIVE_SRC + HOST_SRC; native_play.cpp is its main.
cmake_minimum_required(VERSION 3.20)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain")
endif()
project(b3native_vita C CXX ASM)
include("${VITASDK}/share/vita.cmake" REQUIRED)

get_filename_component(B3 "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(B3VITA_TITLEID "BTRN00001" CACHE STRING "the app's title ID")
set(B3VITA_PLAN "race" CACHE STRING "vita/src/vita_plan.cpp: the run plan the eboot holds")
set(B3VITA_CARD "" CACHE FILEPATH "a profile-1.sav embedded as the test card (never committed)")
set(B3VITA_BEAT "" CACHE STRING "host:port of the PC's heartbeat listener (empty: none)")
set(B3VITA_HEAP_MB 224 CACHE STRING "newlib's heap, MiB (224: the route loads; 256 left too little for thread stacks)")
set(B3VITA_PS2_FLOAT 1 CACHE STRING "1: the bit-exact PS2 float model (the default); 0: host floats")
set(B3VITA_OPT "-O2" CACHE STRING "optimisation of every unit")
# Source release (docs/BUILDING.md; vita/CMakePresets.json "vita-release" turns it on): B3VITA_REPRO=ON makes the eboot
# independent of where the tree and the build folder are. Every unit of b3gen, b3native, b3chd and b3zlib gets
# -ffile-prefix-map (= -fmacro-prefix-map + the debug / profile maps) for VITASDK -> /vitasdk/, the source root ->
# /b3/, the build folder -> /b3build/ and the zlib folder -> /zlib/ (given in that order: GCC tries the last one first,
# so a build or zlib folder inside the source root maps as itself), so __FILE__ / __BASE_FILE__ (assert strings, the
# native-mode .note.b3mode records) hold no machine path; and the version stamp comes from B3VITA_VERSION /
# B3VITA_BUILD_DATE (below), not from git or today's date. OFF (the default): no flag and no file changes, the
# development build exactly as before. ON changes the eboot's bytes (shorter path strings), so the official release
# eboot is built with the preset too.
option(B3VITA_REPRO "reproducible eboot: path-free __FILE__ (prefix maps) and a fixed version stamp" OFF)
# the version stamp without git (tools/release/version_info.sh's file, written here): B3VITA_VERSION non-empty writes
# <build>/version_info.cpp with version() = B3VITA_VERSION and build_date() = B3VITA_BUILD_DATE (empty: SOURCE_DATE_EPOCH's
# UTC day when set, else today's UTC day; B3VITA_REPRO needs one of the two). Empty (the default): the file stays
# whatever vita/build.sh / version_info.sh wrote, as before.
set(B3VITA_VERSION "" CACHE STRING "the version stamp (e.g. 1.0.0+<commit>); empty: <build>/version_info.cpp as written by version_info.sh")
set(B3VITA_BUILD_DATE "" CACHE STRING "the stamp's build date YYYY-MM-DD (empty: SOURCE_DATE_EPOCH's day, else today; B3VITA_REPRO needs a fixed one)")

set(ARCH_FLAGS -mcpu=cortex-a9 -mfpu=neon -mthumb -mfloat-abi=hard)
# the Makefile's REQFLAGS (gnu++20 on the Vita: newlib hides POSIX functions such as setenv / pread under strict C++20)
set(REQ_FLAGS -std=gnu++20 -Wall -Wextra -Werror=return-type -ffp-contract=off -fno-fast-math)
# GENFLAGS with gen/native's include (NGENFLAGS), GCC's
set(GEN_FLAGS -ftrivial-auto-var-init=zero -fno-strict-aliasing -fno-aggressive-loop-optimizations -flifetime-dse=1
    -fstrict-flex-arrays=0 -fno-access-control -fpermissive -w)
# ---- native mode (B3VITA_NATIVE): the opt-in, non-exact eboot (the default build stays bit-exact) ----
# Off (the default): the exact build, every flag and object as before this option existed. On: the native eboot, built
# in its own folder (a folder is configured in one mode for good: the cached B3VITA_MODE), every unit compiled with
# B3_NATIVE_MODE=1, the stage mask B3NM_MASK and b3host/b3mode.h force-included (the two link guards: a .note.b3mode
# record per object, checked after the link by tools/native/b3mode_check.py, and a reference to b3_mode_native, which
# only the native unit src/native/native_mode.cpp defines), and one -DB3NM_<STAGE>=1 per stage in B3NM_STAGES, so a
# stage that fails can be bisected without dropping the others. The stages and their bits (the mask, fixed; the
# eboot's version string ends ".native-<mask>"):
#   RENDER (N2, bit 0), FLOATS (N3, 1), VU0A (N4a, 2), VU0B (N4b, 3), MEM (N5, 4), CALLS (N6, 5), AUDIO (N7, 6),
#   LTO (N7, 7), LEVERS (N8, 8), NOCANARY (9)
# N1 (no stage): B3_NATIVE_MODE=1, B3_VU_NEON_ARITH=0, the generated units with -frounding-math -fno-math-errno (both
# value-preserving under the round-to-nearest the game code runs with), and the guards, nothing else: hash-equal to the
# exact eboot (Tier E, the N1 gate). The two plan defines that change the game's state are stages of their own, so N1
# stays checkable against the exact build: FLOATS sets B3_PS2_FLOAT=0 (host floats: not hash-equal by design) and
# NOCANARY sets B3_BOUNCE_CANARY=0 (no 64-byte canaries in the guest frames: another stack layout, so other guest RAM).
option(B3VITA_NATIVE "the native-mode eboot (opt-in, not exact); a build folder holds one mode" OFF)
set(B3NM_STAGES "" CACHE STRING "native mode: the stages on (a ;-list of RENDER FLOATS VU0A VU0B MEM CALLS AUDIO LTO LEVERS NOCANARY)")
set(B3NM_KNOWN RENDER FLOATS VU0A VU0B MEM CALLS AUDIO LTO LEVERS NOCANARY)
if(B3VITA_NATIVE)
    set(B3VITA_MODE_NOW native)
else()
    set(B3VITA_MODE_NOW exact)
endif()
if(DEFINED CACHE{B3VITA_MODE} AND NOT B3VITA_MODE STREQUAL B3VITA_MODE_NOW)
    message(FATAL_ERROR "this build folder (${CMAKE_BINARY_DIR}) was configured in ${B3VITA_MODE} mode; "
        "B3VITA_NATIVE=${B3VITA_NATIVE} asks for ${B3VITA_MODE_NOW}: the modes' objects must never mix, use another folder")
endif()
set(B3VITA_MODE ${B3VITA_MODE_NOW} CACHE INTERNAL "the mode this build folder was configured in (exact / native)")
set(B3_CANARY_DEF 1)
set(B3_FLOAT_DEF ${B3VITA_PS2_FLOAT})
set(NM_DEFS)
set(B3NM_MASK 0)
if(B3VITA_NATIVE)
    if(NOT B3VITA_PS2_FLOAT STREQUAL "1")
        message(FATAL_ERROR "native mode: leave B3VITA_PS2_FLOAT at 1; host floats are the stage FLOATS (B3NM_STAGES)")
    endif()
    foreach(s ${B3NM_STAGES})
        list(FIND B3NM_KNOWN "${s}" bit)
        if(bit LESS 0)
            message(FATAL_ERROR "B3NM_STAGES: unknown stage '${s}' (known: ${B3NM_KNOWN})")
        endif()
        math(EXPR B3NM_MASK "${B3NM_MASK} | (1 << ${bit})")
        list(APPEND NM_DEFS B3NM_${s}=1)
    endforeach()
    math(EXPR B3NM_MASK "${B3NM_MASK}" OUTPUT_FORMAT HEXADECIMAL)
    if("FLOATS" IN_LIST B3NM_STAGES)
        set(B3_FLOAT_DEF 0)
    endif()
    if("NOCANARY" IN_LIST B3NM_STAGES)
        set(B3_CANARY_DEF 0)
    endif()
    list(APPEND NM_DEFS B3_NATIVE_MODE=1 B3NM_MASK=${B3NM_MASK} B3_VU_NEON_ARITH=0)
    set(NM_INCLUDE "SHELL:-include \"${B3}/include/b3host/b3mode.h\"")   # SHELL: CMake would drop a second -include as a duplicate
    message(STATUS "vita: NATIVE mode, stages '${B3NM_STAGES}' (mask ${B3NM_MASK}): B3_PS2_FLOAT=${B3_FLOAT_DEF} B3_BOUNCE_CANARY=${B3_CANARY_DEF}")
endif()
set(COMMON_DEFS B3_BOUNCE_CANARY=${B3_CANARY_DEF} B3_BOUNCE_STATS=0 B3_PS2_FLOAT=${B3_FLOAT_DEF} B3_HW_DEV=0 B3_NATIVE_FALLBACK=0 B3_VU0_INTERP=0 ${NM_DEFS})
set(COMMON_INC "${B3}/vita/compat" "${B3}/include" "${B3}/include/gtmath" "${B3}/gen/native/include")

# ---- the generated game code ----
set(GEN_UNITS_DIR "${B3}/gen/native/units")
file(GLOB GEN_UNITS "${GEN_UNITS_DIR}/*.cpp")
# native mode N5 + N6: the native eboot compiles gen/native_nm (decomp2host --mode native: direct calls and
# arena locals, switched on by the stages CALLS / MEM) when it exists, with its include tree
if(B3VITA_NATIVE AND EXISTS "${B3}/gen/native_nm/manifest.tsv")
    set(GEN_UNITS_DIR "${B3}/gen/native_nm/units")
    file(GLOB GEN_UNITS "${GEN_UNITS_DIR}/*.cpp")
    list(TRANSFORM COMMON_INC REPLACE "/gen/native/include$" "/gen/native_nm/include")
    message(STATUS "vita: native mode compiles gen/native_nm")
endif()
list(LENGTH GEN_UNITS GEN_COUNT)
message(STATUS "vita: ${GEN_COUNT} generated units, PS2 float ${B3VITA_PS2_FLOAT}, ${B3VITA_OPT}")
add_library(b3gen OBJECT ${GEN_UNITS})
target_include_directories(b3gen PRIVATE ${COMMON_INC})
target_compile_definitions(b3gen PRIVATE ${COMMON_DEFS})
target_compile_options(b3gen PRIVATE ${ARCH_FLAGS} ${REQ_FLAGS} ${B3VITA_OPT} ${GEN_FLAGS} -include "${B3}/vita/compat/b3_vita_pre.h")
if(B3VITA_NATIVE)   # the generated units: no float operation folded or moved across a rounding-mode change; sqrt inline
    target_compile_options(b3gen PRIVATE -frounding-math -fno-math-errno ${NM_INCLUDE})
endif()
# BUG-TITLES (2026-11-24): the game's enums are int-sized, as on the PS2 (and x86). VitaSDK's GCC (arm-vita-eabi)
# defaults to -fshort-enums: an enum takes the fewest bytes its enumerators need, so the decomp's enums with no known
# enumerators (`enum EGlobalStrings {};`, 29 of them) are one unsigned byte, and every static_cast<E>(int) / E
# parameter / E local truncates to 8 bits (uxtb): CB3HeadingComponent::Prepare(EGlobalStrings id, ...) asked
# GetString(id & 0xFF), so the page headings showed other strings (SELECT MODE -> "RECORDS", AUDIO -> "NO (USE 50Hz)").
# Only the generated units: the platform layer's own enums are fixed-type (enum class / ": type") and VitaSDK's
# libraries are built with short enums. B3VITA_SHORT_ENUMS=1: the old build (the comparison eboot).
set(B3VITA_SHORT_ENUMS 0 CACHE STRING "1: the game code with VitaSDK's short enums (the bug, for comparison); 0: int enums")
if(NOT B3VITA_SHORT_ENUMS STREQUAL "1")
    target_compile_options(b3gen PRIVATE -fno-short-enums)
endif()

# ---- the platform layer and native_play (the Makefile's NATIVE_SRC, HOST_SRC, NBOOT_OBJ) ----
set(NATIVE_SRC
    src/b3host/native_backend.cpp src/native/native_table.cpp src/native/hook_table.cpp src/native/input_keys.cpp
    src/native/input_report.cpp src/native/platform.cpp src/native/platform_crt.cpp src/native/platform_printf.cpp
    src/native/platform_iop.cpp src/native/platform_kernel.cpp src/native/platform_time.cpp src/native/platform_malloc.cpp
    src/native/platform_hw.cpp src/native/platform_sif.cpp src/native/platform_disc.cpp src/native/platform_gtfs.cpp
    src/native/platform_distortion.cpp src/native/platform_devices.cpp src/native/platform_dbc.cpp
    src/native/platform_charge.cpp src/native/platform_threads.cpp src/native/save_card.cpp src/native/save_formats.cpp
    src/native/save_store.cpp src/native/platform_rwa.cpp src/native/rwa_leaf.cpp src/native/custom_music.cpp src/native/music_decoders.cpp
    src/native/now_playing.cpp src/native/now_playing_mpris.cpp src/native/now_playing_win.cpp src/audio/rwa_iop.cpp
    src/audio/spu2_stub_mixer.cpp src/audio/spu2_mixer_impl.cpp src/audio/spu2_mixer_split.cpp src/native/platform_movie.cpp src/native/mpeg2_decoder.cpp
    src/native/platform_vu0.cpp src/native/vu0_unit.cpp src/b3asset/discfs.cpp src/b3mod/mods.cpp src/b3mod/codemod.cpp
    src/native/code_mods.cpp src/native/script_mods.cpp src/native/script_lua.cpp src/b3settings/settings.cpp
    src/b3settings/safemode.cpp gen/native/vu0/vu0_aot_gen.cpp
    src/native/sampler.cpp src/native/save_stats.cpp src/audio/b3route.cpp   # (1.4.0 merge: upstream's NATIVE_SRC additions)
    src/b3host/host.cpp src/b3host/null_backend.cpp src/b3host/hw.cpp src/b3host/vubind.cpp
    tools/native/gameview_native.cpp src/gameview/scene_capture.cpp src/gameview/hud_capture.cpp
    tools/native/native_play.cpp)
list(TRANSFORM NATIVE_SRC PREPEND "${B3}/")
# the build's version stamp (tools/release/version_info.sh's file, written by vita/build.sh)
set(VERSION_CPP "${CMAKE_BINARY_DIR}/version_info.cpp")
if(B3VITA_REPRO AND B3VITA_VERSION STREQUAL "")
    message(FATAL_ERROR "B3VITA_REPRO: set B3VITA_VERSION (the release's version string; the vita-release preset takes it "
        "from the environment variable B3VITA_VERSION) and B3VITA_BUILD_DATE (or SOURCE_DATE_EPOCH)")
endif()
if(NOT B3VITA_VERSION STREQUAL "")   # the stamp from the cache (no git): the same text tools/release/version_info.sh writes
    if(NOT B3VITA_VERSION MATCHES "^[A-Za-z0-9._+-]+$")
        message(FATAL_ERROR "B3VITA_VERSION '${B3VITA_VERSION}': letters, digits and . _ + - only")
    endif()
    set(B3VITA_STAMP_DATE "${B3VITA_BUILD_DATE}")
    if(B3VITA_STAMP_DATE STREQUAL "")
        if(B3VITA_REPRO AND NOT DEFINED ENV{SOURCE_DATE_EPOCH})
            message(FATAL_ERROR "B3VITA_REPRO: set B3VITA_BUILD_DATE (YYYY-MM-DD) or SOURCE_DATE_EPOCH: the stamp's date must be fixed")
        endif()
        string(TIMESTAMP B3VITA_STAMP_DATE "%Y-%m-%d" UTC)   # honours SOURCE_DATE_EPOCH
    endif()
    if(NOT B3VITA_STAMP_DATE MATCHES "^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]$")
        message(FATAL_ERROR "B3VITA_BUILD_DATE '${B3VITA_STAMP_DATE}': YYYY-MM-DD")
    endif()
    file(WRITE "${VERSION_CPP}.new"
        "// GENERATED by tools/release/version_info.sh (include/b3report/version.h); not committed\n"
        "#include \"b3report/version.h\"\n"
        "namespace b3port {\n"
        "const char* version() { return \"${B3VITA_VERSION}\"; }\n"
        "const char* build_date() { return \"${B3VITA_STAMP_DATE}\"; }\n"
        "}  // namespace b3port\n")
    file(COPY_FILE "${VERSION_CPP}.new" "${VERSION_CPP}" ONLY_IF_DIFFERENT)
    file(REMOVE "${VERSION_CPP}.new")
    message(STATUS "vita: version stamp ${B3VITA_VERSION} (${B3VITA_STAMP_DATE}) from the cache")
endif()
if(B3VITA_NATIVE)   # the native eboot's version names its mode and stage mask: "<version>.native-<mask>"
    if(NOT EXISTS "${VERSION_CPP}")
        message(FATAL_ERROR "native mode: no ${VERSION_CPP} (vita/build.sh writes it: tools/release/version_info.sh)")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${VERSION_CPP}")
    file(READ "${VERSION_CPP}" VERSION_TEXT)
    string(REGEX REPLACE "(version\\(\\) { return \"[^\"]*)\"" "\\1.native-${B3NM_MASK}\"" VERSION_TEXT "${VERSION_TEXT}")
    if(NOT VERSION_TEXT MATCHES "\\.native-${B3NM_MASK}\"")
        message(FATAL_ERROR "native mode: no version() string in ${VERSION_CPP}")
    endif()
    file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/version_info_nm.cpp" CONTENT "${VERSION_TEXT}" @ONLY)
    set(VERSION_CPP "${CMAKE_BINARY_DIR}/version_info_nm.cpp")
endif()
set(VITA_SRC vita/src/vita_main.cpp vita/src/vita_plan.cpp vita/src/vita_render.cpp vita/src/vita_dl.cpp
    vita/src/vita_memcpy.cpp vita/src/burnout_condvar_vita.cpp vita/src/vita_printf.cpp vita/src/vita_bench.cpp
    vita/src/vita_tls.cpp vita/src/vita_gxm.cpp vita/src/vita_audio.cpp vita/src/vita_avcprobe.cpp
    vita/src/vita_loadarena.cpp vita/src/vita_startup_check.cpp)
list(TRANSFORM VITA_SRC PREPEND "${B3}/")

# ---- the picture (B3VITA_RENDER=1): the in-process renderer (the Makefile's B3RENDER_SO_SRC) on GXM ----
# src/b3replay + src/b3view + src/b3asset as on the PC, built against vita/compat/SDL3 (an inert SDL3 stand-in) with
# vita/src/b3gfx_gxm.cpp as the GPU backend (shaders: vita/shaders/*.cg, embedded below), zlib from B3VITA_ZLIB_DIR.
# Off: the headless stand-in (vita/src/vita_render.cpp) alone, as the speed runs use.
set(B3VITA_RENDER 0 CACHE STRING "1: the renderer (a picture on the screen); 0: headless")
# (UPSTREAM-2) the default: zlib's sources in the build folder (<build>/ext/zlib-1.3.1), else under the work folder the
# environment variable B3VITA_WORK names (<work>/ext/zlib_src/zlib-1.3.1); VitaSDK has no zlib (neither sources nor
# libz.a). A build directory whose cache holds an empty value takes the default too
set(B3VITA_ZLIB_DEFAULT "${CMAKE_BINARY_DIR}/ext/zlib-1.3.1")
if(NOT EXISTS "${B3VITA_ZLIB_DEFAULT}/zlib.h" AND DEFINED ENV{B3VITA_WORK})
    file(TO_CMAKE_PATH "$ENV{B3VITA_WORK}" B3VITA_WORK_DIR)
    set(B3VITA_ZLIB_DEFAULT "${B3VITA_WORK_DIR}/ext/zlib_src/zlib-1.3.1")
endif()
if(NOT EXISTS "${B3VITA_ZLIB_DEFAULT}/zlib.h")
    set(B3VITA_ZLIB_DEFAULT "")
endif()
set(B3VITA_ZLIB_DIR "${B3VITA_ZLIB_DEFAULT}" CACHE PATH "zlib's source folder (zlib.h, *.c): libchdr and the renderer")
if(B3VITA_ZLIB_DIR STREQUAL "" AND B3VITA_ZLIB_DEFAULT)
    set(B3VITA_ZLIB_DIR "${B3VITA_ZLIB_DEFAULT}" CACHE PATH "zlib's source folder (zlib.h, *.c): libchdr and the renderer" FORCE)
endif()
set(RENDER_SRC)
# (1.4.0 merge) chd1: src/b3asset/discfs.cpp (NATIVE_SRC) reads CHD disc images through libchdr, one C unit
# (src/b3asset/chd_libchdr.c, as the Makefile's CHD_OBJ) whose zlib codec needs zlib: B3VITA_ZLIB_DIR in every build now
if(NOT EXISTS "${B3VITA_ZLIB_DIR}/zlib.h")
    message(FATAL_ERROR "B3VITA_ZLIB_DIR (zlib's sources) is needed: the renderer and libchdr (CHD images, discfs.cpp)")
endif()
file(GLOB ZLIB_C "${B3VITA_ZLIB_DIR}/*.c")
add_library(b3zlib STATIC ${ZLIB_C})
target_compile_options(b3zlib PRIVATE ${ARCH_FLAGS} -O2 -w)
target_compile_definitions(b3zlib PRIVATE HAVE_UNISTD_H=1)
add_library(b3chd STATIC "${B3}/src/b3asset/chd_libchdr.c")
target_compile_options(b3chd PRIVATE ${ARCH_FLAGS} -std=gnu11 -O2 -w)
target_include_directories(b3chd PRIVATE "${B3VITA_ZLIB_DIR}")
if(B3VITA_RENDER)
    file(GLOB B3ASSET_ALL "${B3}/src/b3asset/*.cpp")
    list(REMOVE_ITEM B3ASSET_ALL "${B3}/src/b3asset/discfs.cpp")   # in NATIVE_SRC
    set(RENDER_REL
        src/b3view/scene.cpp src/b3view/carscene.cpp src/b3view/crashscene.cpp src/b3view/sun.cpp
        src/b3replay/capture.cpp src/b3replay/hud.cpp src/b3replay/effects.cpp src/b3replay/coronas.cpp src/b3replay/sparks.cpp
        src/b3replay/globe.cpp src/b3replay/view.cpp src/b3replay/trafficfade.cpp src/b3replay/splitlayout.cpp src/b3replay/live.cpp
        src/b3replay/livefeed.cpp src/b3replay/nativepad.cpp src/b3replay/pcpage.cpp src/b3replay/nativeaudio.cpp
        src/native/input_bindings.cpp src/b3replay/fpspanel.cpp src/b3replay/skiphint.cpp src/b3replay/prompts.cpp
        src/b3replay/glyphdraw.cpp src/b3replay/menumouse.cpp src/b3replay/pcsettings.cpp src/b3settings/page.cpp
        src/b3settings/menu.cpp src/b3replay/notice.cpp src/b3replay/photomode.cpp src/b3replay/photohud.cpp src/b3replay/a11y.cpp
        src/b3replay/ghost.cpp src/b3replay/speedrun.cpp src/b3replay/speedrunpanel.cpp src/b3replay/tuneconsole.cpp
        src/b3replay/carlook.cpp src/b3replay/carlookpanel.cpp src/b3report/zip.cpp src/b3report/bug_report.cpp
        src/b3report/sysinfo.cpp src/b3replay/modoverlay.cpp src/b3replay/main.cpp src/b3replay/inproc.cpp
        src/b3replay/racetime.cpp src/b3replay/paintsel.cpp src/b3replay/hudmods.cpp src/b3replay/garagecam.cpp   # (1.4.0 merge)
        src/b3replay/orbitcam.cpp src/b3replay/trackrays.cpp src/b3replay/finishcam.cpp src/b3replay/replaycams.cpp
        vita/compat/sdl3_vita.cpp vita/src/b3gfx_gxm.cpp vita/src/vita_render_live.cpp)
    list(TRANSFORM RENDER_REL PREPEND "${B3}/")
    set(RENDER_SRC ${RENDER_REL} ${B3ASSET_ALL})
    set_source_files_properties("${B3}/src/b3replay/main.cpp" PROPERTIES COMPILE_DEFINITIONS "B3REPLAY_LIBRARY")
    # the shaders' sources as strings (b3gfx_gxm_shaders.h: kCg_<name>), compiled on the device at start
    file(GLOB CG_FILES CONFIGURE_DEPENDS "${B3}/vita/shaders/*.cg")   # (WP-R: a new shader file re-runs the configure)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CG_FILES})
    set(CG_HEADER "// generated by vita/CMakeLists.txt from vita/shaders/*.cg\n#pragma once\n")
    foreach(cg ${CG_FILES})
        get_filename_component(cg_name "${cg}" NAME_WE)
        file(READ "${cg}" cg_text)
        string(APPEND CG_HEADER "static const char kCg_${cg_name}[] = R\"B3CG(${cg_text})B3CG\";\n")
    endforeach()
    file(WRITE "${CMAKE_BINARY_DIR}/gen_inc/b3gfx_gxm_shaders.h.new" "${CG_HEADER}")
    file(COPY_FILE "${CMAKE_BINARY_DIR}/gen_inc/b3gfx_gxm_shaders.h.new" "${CMAKE_BINARY_DIR}/gen_inc/b3gfx_gxm_shaders.h" ONLY_IF_DIFFERENT)
    set_property(SOURCE "${B3}/vita/src/vita_render.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_RENDER=1")
endif()

add_executable(b3native ${NATIVE_SRC} ${VITA_SRC} ${VERSION_CPP} ${RENDER_SRC} $<TARGET_OBJECTS:b3gen>)
if(B3VITA_RENDER)
    target_include_directories(b3native PRIVATE "${B3}/src/b3gfx" "${CMAKE_BINARY_DIR}/gen_inc" "${B3VITA_ZLIB_DIR}")
endif()
target_link_libraries(b3native PRIVATE b3chd b3zlib)   # (1.4.0 merge) libchdr, then zlib (its codec and the renderer's)
target_include_directories(b3native PRIVATE ${COMMON_INC} "${B3}/src/native" "${B3}/gen/native/table" "${B3}/tests"
    "${B3}/tools/native" "${B3}/vita/src")
target_compile_definitions(b3native PRIVATE ${COMMON_DEFS} B3_VITA_HEAP_MB=${B3VITA_HEAP_MB}
    "B3VITA_PLAN=\"${B3VITA_PLAN}\"" "B3VITA_BEAT_DEFAULT=\"${B3VITA_BEAT}\"")
# PLAY-3 round 5 (src/b3replay/routecache.h, B3NATIVE_ROUTE_KEY=2): the route cache's key from the decoder's sources, not
# the build's version: the SHA-1 of the files whose output the cache file is (configure re-runs when one changes)
file(GLOB_RECURSE B3_ROUTE_CODE CONFIGURE_DEPENDS "${B3}/src/b3asset/*.cpp" "${B3}/src/b3asset/*.c" "${B3}/src/b3asset/*.h"
    "${B3}/include/b3asset/*.h")
list(APPEND B3_ROUTE_CODE "${B3}/src/b3view/scene.cpp" "${B3}/src/b3view/scene.h" "${B3}/src/b3replay/routecache.h")
list(SORT B3_ROUTE_CODE)
set(B3_ROUTE_CODE_ALL "")
foreach(f IN LISTS B3_ROUTE_CODE)
    file(SHA1 "${f}" B3_ROUTE_CODE_ONE)
    string(APPEND B3_ROUTE_CODE_ALL "${B3_ROUTE_CODE_ONE}")
endforeach()
string(SHA1 B3_ROUTE_CODE_HASH "${B3_ROUTE_CODE_ALL}")
string(SUBSTRING "${B3_ROUTE_CODE_HASH}" 0 16 B3_ROUTE_CODE_HASH)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${B3_ROUTE_CODE})
set_property(SOURCE "${B3}/src/b3replay/view.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3_ROUTE_CODE_HASH=\"${B3_ROUTE_CODE_HASH}\"")
message(STATUS "route cache code key (B3NATIVE_ROUTE_KEY=2): ${B3_ROUTE_CODE_HASH}")
# vita1: B3VITA_DUMP_AT=<VBlank>: the race items also write guest RAM at that VBlank (native_play B3VITA_RAM_DUMP), to
# compare two builds' states byte for byte (vita/tools/ram_diff.py); only vita_plan.cpp is rebuilt
set(B3VITA_DUMP_AT "" CACHE STRING "VBlank at which the race items dump guest RAM (empty: none)")
if(B3VITA_DUMP_AT)
    set_property(SOURCE "${B3}/vita/src/vita_plan.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_DUMP_AT=\"${B3VITA_DUMP_AT}\"")
endif()
# vita1: B3VITA_PLAN_START=<N>: the first launch of a new eboot runs plan item N (the session helper may not write
# ux0:data/burnout3/plan.txt); only vita_plan.cpp is rebuilt
set(B3VITA_PLAN_START "0" CACHE STRING "the plan item a new eboot's first launch runs")
set_property(SOURCE "${B3}/vita/src/vita_plan.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_PLAN_START=${B3VITA_PLAN_START}")
# AUD-2: B3VITA_PLAN_COUNT=<N> (0: unbounded): the eboot runs N plan launches (items START .. START+N-1); a launch at or
# past N -- a player's from the home screen -- runs PLAY (vita_plan.cpp play_item: free play with the shipped
# defaults), as does a launch past the plan's end; only vita_plan.cpp is rebuilt. The release eboot: START 9000, COUNT 1
# (no item there: every launch runs PLAY)
set(B3VITA_PLAN_COUNT "0" CACHE STRING "the plan launches a new eboot runs before PLAY (0: unbounded)")
set_property(SOURCE "${B3}/vita/src/vita_plan.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_PLAN_COUNT=${B3VITA_PLAN_COUNT}")
# B3VITA_DEV_PLANS: extra development plan items compiled into vita_plan.cpp's race plan (B3VITA_DEV_PLANS_INC), from a
# local file that is not part of the public source: an optional vita/local.cmake sets B3VITA_DEV_PLANS_FILE to it.
# Default: on when that file is set and exists, off otherwise. Off: the plan engine, the boot plan, PLAY and the race
# items PLAY is built on only (the release eboot runs PLAY alone either way)
include("${B3}/vita/local.cmake" OPTIONAL)
if(B3VITA_DEV_PLANS_FILE AND EXISTS "${B3VITA_DEV_PLANS_FILE}")
    set(B3VITA_DEV_PLANS_DEFAULT ON)
else()
    set(B3VITA_DEV_PLANS_DEFAULT OFF)
endif()
option(B3VITA_DEV_PLANS "extra development plan items (B3VITA_DEV_PLANS_FILE, set by vita/local.cmake)" ${B3VITA_DEV_PLANS_DEFAULT})
if(B3VITA_DEV_PLANS)
    if(NOT B3VITA_DEV_PLANS_FILE OR NOT EXISTS "${B3VITA_DEV_PLANS_FILE}")
        message(FATAL_ERROR "B3VITA_DEV_PLANS=ON: no development plan file (B3VITA_DEV_PLANS_FILE, not part of the public source); configure with -DB3VITA_DEV_PLANS=OFF")
    endif()
    set_property(SOURCE "${B3}/vita/src/vita_plan.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_DEV_PLANS=1"
                 "B3VITA_DEV_PLANS_INC=\"${B3VITA_DEV_PLANS_FILE}\"")
    set_property(SOURCE "${B3}/vita/src/vita_plan.cpp" APPEND PROPERTY OBJECT_DEPENDS "${B3VITA_DEV_PLANS_FILE}")
endif()
# PERF-TEST: B3VITA_PERF_BUILD=1 = the performance test eboot: PLAY turns on vita_main.cpp's kPerfBuild switches (each
# only when unset). 0 (the default) = the default / 1.0 build, unchanged; only vita_main.cpp is rebuilt.
set(B3VITA_PERF_BUILD "0" CACHE STRING "1: the perf test eboot (vita_main.cpp kPerfBuild on in PLAY); 0: the default build")
set_property(SOURCE "${B3}/vita/src/vita_main.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_PERF_BUILD=${B3VITA_PERF_BUILD}")
# PLAYLOG: B3VITA_PLAYLOG_BUILD=1 = the owner play-log eboot: PLAY sets B3VITA_PLAYLOG=1 when unset (b3live/playlog.h: the
# race frame-rate log). 0 (the default) = the default build, unchanged; only vita_main.cpp is rebuilt.
set(B3VITA_PLAYLOG_BUILD "0" CACHE STRING "1: the owner play-log eboot (B3VITA_PLAYLOG=1 in PLAY); 0: the default build")
set_property(SOURCE "${B3}/vita/src/vita_main.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_PLAYLOG_BUILD=${B3VITA_PLAYLOG_BUILD}")
if(B3VITA_CARD)
    set_property(SOURCE "${B3}/vita/src/vita_plan.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_CARD_FILE=\"${B3VITA_CARD}\"")
    set_property(SOURCE "${B3}/vita/src/vita_plan.cpp" APPEND PROPERTY OBJECT_DEPENDS "${B3VITA_CARD}")
endif()
# WP-C2 (RES-M): GEN_FLAGS are the generated game code's determinism flags (uninitialised locals
# zero, no strict aliasing, ...). The renderer (RENDER_SRC: it cannot change the game's state) and the SPU2 mixer are
# built without them, as the PC builds the same units (Makefile RENDER_FLAGS / the host objects: no GENFLAGS): no zero
# stores for every stack local per draw / vertex / audio block. Every other unit of b3native keeps GEN_FLAGS (given per
# source below, after the last target_sources: the same flags, later on the command line). B3VITA_RENDER_GENFLAGS=ON: the
# old build (GEN_FLAGS on every unit: the comparison eboot). B3VITA_RENDER_OPT: the lean units'
# optimisation (empty: B3VITA_OPT; e.g. -O3 for a size / speed trial on those units only).
option(B3VITA_RENDER_GENFLAGS "ON: the renderer and SPU2 mixer units with the game code's GEN_FLAGS, as before WP-C2" OFF)
set(B3VITA_RENDER_OPT "" CACHE STRING "WP-C2: the renderer / mixer units' optimisation flag (empty: B3VITA_OPT)")
set(LEAN_SRC)
if(NOT B3VITA_RENDER_GENFLAGS)
    set(LEAN_SRC ${RENDER_SRC} "${B3}/src/audio/spu2_mixer_impl.cpp" "${B3}/src/audio/spu2_mixer_split.cpp")
    set_property(SOURCE "${B3}/vita/src/vita_plan.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_RENDER_LEAN=1")
    message(STATUS "vita: WP-C2: the renderer and mixer units without GEN_FLAGS (${B3VITA_RENDER_OPT})")
endif()
target_compile_options(b3native PRIVATE ${ARCH_FLAGS} ${REQ_FLAGS} ${B3VITA_OPT} -include "${B3}/vita/compat/b3_vita_pre.h")
if(B3VITA_NATIVE)   # guard 2's definition (b3_mode_native) and every platform unit's note
    target_sources(b3native PRIVATE "${B3}/src/native/native_mode.cpp")
    target_sources(b3native PRIVATE "${B3}/src/native/native_render.cpp")   # N2 render-lite (B3NM_RENDER)
    target_sources(b3native PRIVATE "${B3}/src/native/native_render_tdlite.cpp")   # RACE-PACK P3: Draw lite (B3NATIVE_TRAFFICDRAW_LITE)
    file(GLOB B3NM_HOT_SRC CONFIGURE_DEPENDS "${B3}/src/native/native_hot/*.cpp")   # the hot functions made native (B3NATIVE_HOT)
    target_sources(b3native PRIVATE ${B3NM_HOT_SRC})
    target_compile_options(b3native PRIVATE ${NM_INCLUDE})
endif()
# native_play's main is called by vita_main.cpp
set_source_files_properties("${B3}/tools/native/native_play.cpp" PROPERTIES COMPILE_DEFINITIONS "main=b3_native_play_main")
# the float-environment units (Makefile VU0_FP_ENV)
set_source_files_properties("${B3}/gen/native/vu0/vu0_aot_gen.cpp" "${B3}/src/native/vu0_unit.cpp" "${B3}/vita/src/vita_bench.cpp"
    PROPERTIES COMPILE_OPTIONS "-frounding-math")
# CRASH-60 round 2: hull2.cpp runs generated statements (GtMathPs2 header ops) natively -- the generated units' float flags
set_source_files_properties("${B3}/src/native/native_hot/hull2.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# FE-60 WP-2: globe.cpp (B3NATIVE_GLOBE_FAST) copies the generated _Render 0x3B2EE0 -- the generated units' float flags
set_source_files_properties("${B3}/src/native/native_hot/globe.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# RACE-GT TriClip: triclip.cpp runs func_00272EA0's VU0 programs (b3fp::hw under Ps2FloatEnv, the EE's vmulq) natively
set_source_files_properties("${B3}/src/native/native_hot/triclip.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# P1 FX-SPAWN: fxspawn.cpp (B3NATIVE_FXSPAWN) copies the generated func_0025D430 / func_0025D930 and their spawn callees
set_source_files_properties("${B3}/src/native/native_hot/fxspawn.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# P2b SPLINE: spline.cpp (B3NATIVE_SPLINE) copies the generated func_001618C0 and runs its VU0 launch (b3fp::hw / Q-FAST)
set_source_files_properties("${B3}/src/native/native_hot/spline.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# CRASH-N: deform.cpp (B3NATIVE_NEAREST) copies the generated FindPointNearestTo / NearestPointOnHull / NearestPointOnTriangle
set_source_files_properties("${B3}/src/native/native_hot/deform.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# CRASH-P WP-3 / WP-4: deform2.cpp (B3NATIVE_DEFORM) and respond.cpp (B3NATIVE_RESPOND) copy generated units' namespaces
# verbatim (ImpactBody / CreateDeformedHull and their callees; CollideAndRespondPair / BodyBodyResponse / ...)
set_source_files_properties("${B3}/src/native/native_hot/deform2.cpp" "${B3}/src/native/native_hot/respond.cpp"
    PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# CRASH-P WORLDSPHERE: worldsphere.cpp (B3NATIVE_WORLDSPHERE) copies CacheWorldTriangles / func_00301B00 / func_003BE9B0 /
# func_001ABFC0 verbatim
set_source_files_properties("${B3}/src/native/native_hot/worldsphere.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# P2 ENVVIS: native_render.cpp (B3NATIVE_ENVVIS) copies DoUnitFrustumTesting 0x21D080 verbatim (camera 0 only)
set_source_files_properties("${B3}/src/native/native_render.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# RACER-TWITCH F2 / F3: aisub.cpp (B3NATIVE_AI_SUBSTEP) and crashsub.cpp (B3NATIVE_CRASH_SUBSTEP) copy the generated
# CB3RaceCarPhysics::Update / CB3VehiclePhysics::Update units' namespaces verbatim
set_source_files_properties("${B3}/src/native/native_hot/aisub.cpp" "${B3}/src/native/native_hot/crashsub.cpp"
    PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# CRASH-CPU cuts 1-3: rigvis.cpp (B3NATIVE_RIGVIS), camray.cpp (B3NATIVE_CAMRAY) and stripmemo.cpp (B3NATIVE_STRIPMEMO) copy
# generated units verbatim (func_00354FD0 / func_00353E10 / ForAllSpheresResult; KDTree::IntersectLine; RenderTriStripFlatTex)
set_source_files_properties("${B3}/src/native/native_hot/rigvis.cpp" "${B3}/src/native/native_hot/camray.cpp"
    "${B3}/src/native/native_hot/stripmemo.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# RACE-PACK P3: native_render_tdlite.cpp (B3NATIVE_TRAFFICDRAW_LITE) copies the generated CB3TrafficSystem::Draw
set_source_files_properties("${B3}/src/native/native_render_tdlite.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math;-fno-math-errno")
# CRASH-P SPHERE16: sphere16.cpp (B3NATIVE_SPHERE16) inlines the lazy VU0 kernels' statements (gen/native/vu0/
# vu0_sphere16_gen.h) -- the float flags of vu0_unit.cpp, which runs those kernels (the same bits)
set_source_files_properties("${B3}/src/native/native_hot/sphere16.cpp" PROPERTIES COMPILE_OPTIONS "-frounding-math")
# WP1: the effects' VU1 models with a hw path under Ps2FloatEnv (popcorn, corona, spark); WP-V2: the particle
# program as C++ (particleshade.cpp includes gen/native/vu1/particle_aot_gen.h)
set_source_files_properties("${B3}/src/b3asset/popcornshade.cpp" "${B3}/src/b3asset/coronashade.cpp" "${B3}/src/b3asset/sparkshade.cpp"
    "${B3}/src/b3asset/particleshade.cpp"
    PROPERTIES COMPILE_OPTIONS "-frounding-math")

target_link_libraries(b3native PRIVATE
    SceCtrl_stub SceTouch_stub SceNet_stub SceNetCtl_stub SceSysmodule_stub ScePower_stub SceRtc_stub SceAppMgr_stub SceAppUtil_stub
    SceKernelThreadMgr_stub SceKernelDmacMgr_stub SceLibKernel_stub SceIofilemgr_stub SceProcessmgr_stub SceSysmem_stub
    SceGxm_stub SceDisplay_stub SceShaccCg_stub_weak SceAudio_stub
    m stdc++)
# P7a HWAVC step 0: B3VITA_AVC_PROBE_BUILD=ON builds vita/src/vita_avcprobe.cpp's probe (the runtime switch
# B3VITA_AVC_PROBE=1|2, default 0) and links SceVideodec_stub. OFF (the default): no SceVideodec import,
# the probe unit returns "not built", the eboot as before.
option(B3VITA_AVC_PROBE_BUILD "ON: the H.264 hardware decoder probe (B3VITA_AVC_PROBE) built and SceVideodec linked" OFF)
if(B3VITA_AVC_PROBE_BUILD)
    set_property(SOURCE "${B3}/vita/src/vita_avcprobe.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_AVC_PROBE_BUILD=1")
    target_link_libraries(b3native PRIVATE SceVideodec_stub)
    message(STATUS "vita: B3VITA_AVC_PROBE_BUILD: the H.264 decoder probe built (SceVideodec_stub linked)")
endif()
# vita2: B3VITA_ORDER=<file>: GNU ld --section-ordering-file (vita/tools/hot_order.py from the sampler's profiles:
# the hot runtime objects and units first, so the hot code shares fewer pages and needs fewer far-call veneers; a
# relink, no recompile). Code order only: the same instructions.
set(B3VITA_ORDER "" CACHE FILEPATH "GNU ld --section-ordering-file (hot units first; vita/tools/hot_order.py)")
if(B3VITA_ORDER)
    target_link_options(b3native PRIVATE "-Wl,--section-ordering-file=${B3VITA_ORDER}")
    set_property(TARGET b3native APPEND PROPERTY LINK_DEPENDS "${B3VITA_ORDER}")
endif()
# vita2: profile-guided optimisation (GCC PGO; vita/PGO.md). B3VITA_PGO=gen: every unit instrumented (arc
# counters; at the run's end vita/src/vita_pgo.cpp writes them all as ux0:data/burnout3/pgo.stream); on the PC
# vita/tools/pgo_merge.py turns the stream into .gcda files; B3VITA_PGO=use: every unit optimised with them (inlining,
# branch layout, unrolling, register allocation by the measured counts). Exact by construction: the float flags above
# stay (-ffp-contract=off -fno-fast-math; NEON float arithmetic is never vectorised without -funsafe-math-optimizations;
# int <-> float conversions may be, exact under the round-to-nearest mode the game code runs with),
# and the profile changes only which code GCC emits for the same arithmetic.
set(B3VITA_PGO "off" CACHE STRING "off | gen (the instrumented eboot) | use (the build optimised with the profile)")
set_property(CACHE B3VITA_PGO PROPERTY STRINGS off gen use)
set(B3VITA_PGO_DIR "" CACHE PATH "use: the folder holding the profile (pgo_profile.txt and the .gcda files laid out as in a build folder: pgo_merge.py --out); empty: this build folder (the gen build's, merged in place)")
set(B3VITA_PGO_UNITS "" CACHE FILEPATH "gen / use: only these generated units instrumented / optimised with the profile (one unit base name per line: vita/tools/pgo_units.py); empty: gen every unit, use the profile's own list (pgo_units.txt) if it has one")
# both: the value / indirect-call / time profilers off (VitaSDK's libgcov has no runtime for them; the link fails)
set(PGO_COMMON -fno-profile-values -fno-profile-reorder-functions)
# B3VITA_PGO_UNITS: an eboot with every generated unit instrumented does not load on the Vita (text 41 -> 88 MB,
# RW 4 -> 46 MB of counters and gcov_info records: ~90 MB more than the plain image, which leaves 88 MB of user memory
# beside the 224 MB heap). The gen build instruments only the listed (hot) generated units plus the runtime units
# (b3native's own sources); the use build optimises the same units with the profile and builds the rest plain (they
# have no .gcda anyway; -fprofile-use on them would only differ by its implied flags). The list goes with the profile
# (pgo_units.txt beside pgo_mode.txt; pgo_merge.py --out copies it), so the use build picks the same units.
function(b3_pgo_gen_units list_file flags)   # sets PGO_UNIT_N in the caller
    file(STRINGS "${list_file}" lines)
    set(srcs "")
    foreach(u ${lines})
        string(STRIP "${u}" u)
        if(u AND EXISTS "${GEN_UNITS_DIR}/${u}.cpp")
            list(APPEND srcs "${GEN_UNITS_DIR}/${u}.cpp")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES srcs)
    list(LENGTH srcs n)
    if(n EQUAL 0)
        message(FATAL_ERROR "B3VITA_PGO_UNITS: ${list_file} names none of the units in ${GEN_UNITS_DIR}")
    endif()
    set_property(SOURCE ${srcs} APPEND PROPERTY COMPILE_OPTIONS ${flags})
    set(PGO_UNIT_N ${n} PARENT_SCOPE)
endfunction()
if(B3VITA_PGO STREQUAL "gen")
    # plain 64-bit increments (-fprofile-update=single): the game thread's counts exact, other threads' may race (a
    # blurred profile, never a wrong result; the use build's -fprofile-correction smooths the inconsistent counts);
    # the counters' pointers in section gcov_info for the freestanding dump
    set(PGO_FLAGS -fprofile-generate ${PGO_COMMON} -fprofile-update=single -fprofile-info-section=gcov_info)
    # native mode: the profile's mode beside it (pgo_merge.py --out copies it); a use build reads it (one profile
    # folder per mode: an exact profile never feeds a native build, nor the other way)
    # (written at configure: reconfiguring a gen folder with other stages relabels a profile merged in place before;
    # merge the new gen eboot's run before switching the folder to use)
    if(B3VITA_NATIVE)
        file(WRITE "${CMAKE_BINARY_DIR}/pgo_mode.txt" "native ${B3NM_MASK}\n")
    endif()
    if(B3VITA_PGO_UNITS)
        get_filename_component(PGO_UNITS_FILE "${B3VITA_PGO_UNITS}" ABSOLUTE)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PGO_UNITS_FILE}")
        b3_pgo_gen_units("${PGO_UNITS_FILE}" "${PGO_FLAGS}")
        file(COPY_FILE "${PGO_UNITS_FILE}" "${CMAKE_BINARY_DIR}/pgo_units.txt" ONLY_IF_DIFFERENT)
        message(STATUS "vita: PGO gen: ${PGO_UNIT_N} of ${GEN_COUNT} generated units instrumented (${B3VITA_PGO_UNITS}), the runtime units all")
    else()
        file(REMOVE "${CMAKE_BINARY_DIR}/pgo_units.txt")
        target_compile_options(b3gen PRIVATE ${PGO_FLAGS})
    endif()
    target_compile_options(b3native PRIVATE ${PGO_FLAGS})
    target_sources(b3native PRIVATE "${B3}/vita/src/vita_pgo.cpp")
    set_property(SOURCE "${B3}/vita/src/vita_main.cpp" APPEND PROPERTY COMPILE_DEFINITIONS "B3VITA_PGO_GEN=1")
    target_link_options(b3native PRIVATE -fprofile-generate)   # libgcov
    message(STATUS "vita: PGO gen (the instrumented eboot: slower; its run writes ux0:data/burnout3/pgo.stream)")
elseif(B3VITA_PGO STREQUAL "use")
    if(B3VITA_PGO_DIR)
        get_filename_component(PGO_SRC "${B3VITA_PGO_DIR}" ABSOLUTE)
    else()
        set(PGO_SRC "${CMAKE_BINARY_DIR}")
    endif()
    if(NOT EXISTS "${PGO_SRC}/pgo_profile.txt")
        message(FATAL_ERROR "B3VITA_PGO=use: no profile in ${PGO_SRC} (pgo_profile.txt: vita/tools/pgo_merge.py writes it)")
    endif()
    # a new profile (pgo_merge.py rewrites pgo_profile.txt) reconfigures, and its identity on every unit's command line
    # rebuilds them all (ninja does not see the .gcda files)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PGO_SRC}/pgo_profile.txt")
    file(STRINGS "${PGO_SRC}/pgo_profile.txt" PGO_ID LIMIT_COUNT 1)
    # the profile's mode (pgo_mode.txt, written by a native gen build's configure): a native build takes only a
    # native profile of its own stage mask; an exact build takes no native one (exact profiles carry no stamp)
    set(PGO_MODE "exact")
    if(EXISTS "${PGO_SRC}/pgo_mode.txt")
        file(STRINGS "${PGO_SRC}/pgo_mode.txt" PGO_MODE LIMIT_COUNT 1)
    endif()
    if(B3VITA_NATIVE)
        set(PGO_MODE_WANT "native ${B3NM_MASK}")
    else()
        set(PGO_MODE_WANT "exact")
    endif()
    if(NOT PGO_MODE STREQUAL PGO_MODE_WANT)
        message(FATAL_ERROR "B3VITA_PGO=use: the profile in ${PGO_SRC} is of mode '${PGO_MODE}', this build is '${PGO_MODE_WANT}' "
            "(one profile folder per mode and stage set: profile this build's own gen eboot)")
    endif()
    if(NOT PGO_SRC STREQUAL CMAKE_BINARY_DIR)   # a profile kept apart: beside this build's objects (the same layout)
        file(GLOB_RECURSE PGO_GCDA RELATIVE "${PGO_SRC}" "${PGO_SRC}/*.gcda")
        foreach(g ${PGO_GCDA})
            get_filename_component(gd "${CMAKE_BINARY_DIR}/${g}" DIRECTORY)
            file(MAKE_DIRECTORY "${gd}")
            file(COPY_FILE "${PGO_SRC}/${g}" "${CMAKE_BINARY_DIR}/${g}" ONLY_IF_DIFFERENT)
        endforeach()
    endif()
    # the generated units' .gcda files where GCC looks (beside each object: CMakeFiles/b3gen.dir/<the source's path>):
    # none means a profile from another source folder (the objects' paths differ), which GCC would silently ignore
    string(REGEX REPLACE "^([A-Za-z]):" "\\1_" PGO_UNITS_REL "${GEN_UNITS_DIR}")   # the compiled units' (gen/native_nm in native mode)
    string(REGEX REPLACE "^/" "" PGO_UNITS_REL "${PGO_UNITS_REL}")
    file(GLOB PGO_HAVE "${CMAKE_BINARY_DIR}/CMakeFiles/b3gen.dir/${PGO_UNITS_REL}/*.gcda")
    list(LENGTH PGO_HAVE PGO_HAVE_N)
    if(PGO_HAVE_N EQUAL 0)
        message(FATAL_ERROR "B3VITA_PGO=use: profile ${PGO_ID} has no .gcda for this source folder's units "
            "(${CMAKE_BINARY_DIR}/CMakeFiles/b3gen.dir/${PGO_UNITS_REL}): it was made by a build of another folder")
    endif()
    # -fprofile-partial-training: a function the run never entered is optimised as without a profile (not as cold);
    # the warnings off: a unit with no profile (added since) or a changed one (its profile ignored) builds as usual
    # -fprofile-correction: counts made inconsistent by the threads' races smoothed (without it GCC stops with "corrupted
    # profile info: profile data is not flow-consistent"); it changes only the counts, not the code's semantics
    set(PGO_FLAGS -fprofile-use -fprofile-partial-training -fprofile-correction ${PGO_COMMON} -Wno-missing-profile -Wno-coverage-mismatch)
    # the gen build's unit list (pgo_units.txt beside the profile); B3VITA_PGO_UNITS overrides it (it must be the same)
    set(PGO_UNITS_FILE "")
    if(B3VITA_PGO_UNITS)
        get_filename_component(PGO_UNITS_FILE "${B3VITA_PGO_UNITS}" ABSOLUTE)
        if(EXISTS "${PGO_SRC}/pgo_units.txt")
            file(READ "${PGO_SRC}/pgo_units.txt" pu_a)
            file(READ "${PGO_UNITS_FILE}" pu_b)
            if(NOT pu_a STREQUAL pu_b)
                message(WARNING "B3VITA_PGO_UNITS: ${PGO_UNITS_FILE} differs from the profile's list ${PGO_SRC}/pgo_units.txt (units outside the gen build's list have no profile)")
            endif()
        endif()
    elseif(EXISTS "${PGO_SRC}/pgo_units.txt")
        set(PGO_UNITS_FILE "${PGO_SRC}/pgo_units.txt")
    endif()
    if(PGO_UNITS_FILE)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PGO_UNITS_FILE}")
        b3_pgo_gen_units("${PGO_UNITS_FILE}" "${PGO_FLAGS}")
        message(STATUS "vita: PGO use: ${PGO_UNIT_N} of ${GEN_COUNT} generated units with the profile (${PGO_UNITS_FILE}), the rest plain")
    else()
        target_compile_options(b3gen PRIVATE ${PGO_FLAGS})
    endif()
    target_compile_options(b3native PRIVATE ${PGO_FLAGS})
    target_compile_definitions(b3gen PRIVATE "B3VITA_PGO_PROFILE=${PGO_ID}")
    target_compile_definitions(b3native PRIVATE "B3VITA_PGO_PROFILE=${PGO_ID}")
    message(STATUS "vita: PGO use, profile ${PGO_ID} from ${PGO_SRC}: ${PGO_HAVE_N} of ${GEN_COUNT} generated units profiled")
elseif(NOT B3VITA_PGO STREQUAL "off")
    message(FATAL_ERROR "B3VITA_PGO must be off, gen or use (not '${B3VITA_PGO}')")
endif()
target_link_options(b3native PRIVATE "-Wl,--whole-archive" "-lpthread" "-Wl,--no-whole-archive"
    "-Wl,--wrap=pthread_create" "-Wl,--wrap=__emutls_get_address"
    "-Wl,--wrap=printf" "-Wl,--wrap=fprintf" "-Wl,--wrap=sprintf" "-Wl,--wrap=snprintf" "-Wl,--wrap=vprintf"
    "-Wl,--wrap=vfprintf" "-Wl,--wrap=vsprintf" "-Wl,--wrap=vsnprintf" "-Wl,--wrap=puts" "-Wl,--wrap=putchar"
    "-Wl,--wrap=fflush" "-Wl,--wrap=fputs" "-Wl,--wrap=fputc" "-Wl,--wrap=fwrite"
    "-Wl,--wrap=memcpy" "-Wl,--wrap=memmove" "-Wl,--wrap=memset"
    "-Wl,--wrap=pthread_cond_init" "-Wl,--wrap=pthread_cond_destroy" "-Wl,--wrap=pthread_cond_wait"
    "-Wl,--wrap=pthread_cond_timedwait" "-Wl,--wrap=pthread_cond_signal" "-Wl,--wrap=pthread_cond_broadcast")
# vita-elf-create appends its SCE module data (sceModuleInfo, import / export tables: ~2.7 KB) right after the
# text segment's end; the data segment starts at the next 64 KB boundary, so when the text segment happens to end
# within ~2.7 KB of one, it fails ("Cannot allocate N bytes for SCE data at end of segment 0; segment 1 overlaps")
# and its error path frees a non-heap pointer, which shows on Windows as heap corruption (0xC0000374). The
# vitasdk linker script moves the data segment by __sce_headroom before the 64 KB align: 16 KB keeps a gap always
# (costs at most 64 KB of address space, no file bytes).
target_link_options(b3native PRIVATE "-Wl,--defsym=__sce_headroom=0x4000")
# BUG-TITLES: with the generated units' int enums (B3VITA_SHORT_ENUMS 0) the objects' ARM attributes differ
# (Tag_ABI_enum_size) and ld warns once per object; no unfixed enum crosses between the two kinds of object
if(NOT B3VITA_SHORT_ENUMS STREQUAL "1")
    target_link_options(b3native PRIVATE "-Wl,--no-enum-size-warning")
endif()

# native mode, guard 1 (include/b3host/b3mode.h): after the link, every unit of b3native and b3gen must have its
# .note.b3mode record with this build's mask (an exact object, or one of another stage set, fails the build)
# B3VITA_REPRO: the prefix maps (see B3VITA_REPRO above), in GCC's order (the last map given is tried first): VITASDK,
# the source root, the build folder, the zlib folder. b3_repro_map() applies the same first match to a path (the
# records the units write hold the mapped __BASE_FILE__, so b3mode_check.py gets the sources mapped the same way).
set(B3_REPRO_FROM)
set(B3_REPRO_TO)
if(B3VITA_REPRO)
    foreach(pair "${VITASDK}|/vitasdk/" "${B3}|/b3/" "${CMAKE_BINARY_DIR}|/b3build/" "${B3VITA_ZLIB_DIR}|/zlib/")
        string(REPLACE "|" ";" pair "${pair}")
        list(GET pair 0 from)
        list(GET pair 1 to)
        if(from STREQUAL "")
            continue()
        endif()
        file(TO_CMAKE_PATH "${from}" from)
        string(REGEX REPLACE "/+$" "" from "${from}")
        list(PREPEND B3_REPRO_FROM "${from}/")   # tried first: the last one given
        list(PREPEND B3_REPRO_TO "${to}")
        foreach(t b3gen b3native b3chd b3zlib)
            target_compile_options(${t} PRIVATE "-ffile-prefix-map=${from}/=${to}")
        endforeach()
    endforeach()
    message(STATUS "vita: B3VITA_REPRO: prefix maps ${B3_REPRO_FROM} -> ${B3_REPRO_TO}")
endif()
function(b3_repro_map path out)
    set(p "${path}")
    list(LENGTH B3_REPRO_FROM n)
    if(n GREATER 0)
        math(EXPR last "${n} - 1")
        foreach(i RANGE ${last})
            list(GET B3_REPRO_FROM ${i} from)
            list(GET B3_REPRO_TO ${i} to)
            string(LENGTH "${from}" fl)
            string(SUBSTRING "${p}" 0 ${fl} head)
            set(head_l "${head}")
            set(from_l "${from}")
            if(CMAKE_HOST_WIN32)   # GCC compares file names case-blind on a Windows host
                string(TOLOWER "${head}" head_l)
                string(TOLOWER "${from}" from_l)
            endif()
            if(head_l STREQUAL from_l)
                string(SUBSTRING "${p}" ${fl} -1 tail)
                set(p "${to}${tail}")
                break()
            endif()
        endforeach()
    endif()
    set(${out} "${p}" PARENT_SCOPE)
endfunction()

if(B3VITA_NATIVE)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    if(B3VITA_REPRO)   # the link's sources as the units' records name them (mapped), written at configure
        get_target_property(B3MODE_NATIVE_SRC b3native SOURCES)
        set(B3MODE_TEXT "")
        foreach(s ${B3MODE_NATIVE_SRC})
            if(NOT s MATCHES "^[$]<" AND s MATCHES "[.](c|cc|cpp)$")
                b3_repro_map("${s}" m)
                string(APPEND B3MODE_TEXT "${m}\n")
            endif()
        endforeach()
        foreach(s ${GEN_UNITS})
            b3_repro_map("${s}" m)
            string(APPEND B3MODE_TEXT "${m}\n")
        endforeach()
        file(WRITE "${CMAKE_BINARY_DIR}/b3mode_sources_repro.txt.new" "${B3MODE_TEXT}")
        file(COPY_FILE "${CMAKE_BINARY_DIR}/b3mode_sources_repro.txt.new" "${CMAKE_BINARY_DIR}/b3mode_sources_repro.txt" ONLY_IF_DIFFERENT)
        file(REMOVE "${CMAKE_BINARY_DIR}/b3mode_sources_repro.txt.new")
        add_custom_command(TARGET b3native POST_BUILD
            COMMAND ${Python3_EXECUTABLE} -I "${B3}/tools/native/b3mode_check.py" --elf "$<TARGET_FILE:b3native>"
                    --mask ${B3NM_MASK} --sources "${CMAKE_BINARY_DIR}/b3mode_sources_repro.txt" --root "${B3}"
            VERBATIM)
    else()
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/b3mode_sources.txt" CONTENT
        "$<JOIN:$<FILTER:$<TARGET_PROPERTY:b3native,SOURCES>,INCLUDE,[.](c|cc|cpp)$>,\n>\n$<JOIN:$<TARGET_PROPERTY:b3gen,SOURCES>,\n>\n")
    add_custom_command(TARGET b3native POST_BUILD
        COMMAND ${Python3_EXECUTABLE} -I "${B3}/tools/native/b3mode_check.py" --elf "$<TARGET_FILE:b3native>"
                --mask ${B3NM_MASK} --sources "${CMAKE_BINARY_DIR}/b3mode_sources.txt" --root "${B3}"
        VERBATIM)
    endif()
endif()

# NEON alignment hints cleared after the link (vita/tools/clear_neon_align.py: GCC's `:128` hints fault on the 8-aligned
# stack temporaries of 16-aligned types: a crash on the device). Runs as part of the link step, so the SELF below gets the result.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_command(TARGET b3native POST_BUILD
    COMMAND ${Python3_EXECUTABLE} -I "${B3}/vita/tools/clear_neon_align.py" "$<TARGET_FILE:b3native>"
            --objdump "${CMAKE_OBJDUMP}"
    VERBATIM)
# WP-C2: GEN_FLAGS given per source to every unit of b3native but the lean ones (here, after every target_sources and
# every set_source_files_properties(... COMPILE_OPTIONS), which would replace an appended value); the lean units' own
# optimisation (B3VITA_RENDER_OPT) last on their command line
get_target_property(B3NATIVE_ALL_SRC b3native SOURCES)
set(GENF_SRC)
foreach(s ${B3NATIVE_ALL_SRC})
    if(NOT s MATCHES "^[$]<" AND NOT s IN_LIST LEAN_SRC)
        list(APPEND GENF_SRC "${s}")
    endif()
endforeach()
set_property(SOURCE ${GENF_SRC} APPEND PROPERTY COMPILE_OPTIONS ${GEN_FLAGS})
if(LEAN_SRC AND B3VITA_RENDER_OPT)
    set_property(SOURCE ${LEAN_SRC} APPEND PROPERTY COMPILE_OPTIONS ${B3VITA_RENDER_OPT})
endif()
vita_create_self(eboot.bin b3native UNSAFE)
# LIVEAREA (the bubble pictures): B3VITA_SCE_SYS=<dir> with icon0.png (128 x 128) and livearea/contents/ bg.png
# (840 x 500), startup.png (280 x 158), template.xml, all 8-bit palette PNGs; kept outside the repo (the publisher's art).
# Unset or missing: the VPK as before (no bubble pictures).
set(B3VITA_SCE_SYS "" CACHE PATH "the VPK's sce_sys pictures (outside the repo)")
set(B3VITA_VPK_FILES "")
if(B3VITA_SCE_SYS AND EXISTS "${B3VITA_SCE_SYS}/icon0.png")
    foreach(f icon0.png livearea/contents/bg.png livearea/contents/startup.png livearea/contents/template.xml)
        if(EXISTS "${B3VITA_SCE_SYS}/${f}")
            list(APPEND B3VITA_VPK_FILES FILE "${B3VITA_SCE_SYS}/${f}" "sce_sys/${f}")
        endif()
    endforeach()
    message(STATUS "LIVEAREA: the bubble pictures from ${B3VITA_SCE_SYS}")
endif()
vita_create_vpk(b3native.vpk ${B3VITA_TITLEID} eboot.bin VERSION 01.00 NAME "Burnout 3 Native" ${B3VITA_VPK_FILES})
