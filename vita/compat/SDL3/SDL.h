// A minimal SDL3 stand-in for the Vita build of the renderer (src/b3replay). The Vita has no SDL: one fixed 960x544 screen,
// no window system, the pad read elsewhere (vita/src/vita_render.cpp b3r_pad_*), the GPU a GXM backend of its own. What
// b3replay calls of SDL (window / event / gamepad / dialog plumbing) compiles and is inert: SDL_Init succeeds, the window is
// one static 960x544 dummy, no events, keys, gamepads, dialogs or audio device. Time is the kernel's process clock. Names and
// values are SDL 3.4's where the code compares or stores them. Out-of-line functions: vita/compat/sdl3_vita.cpp.
#ifndef B3_VITA_SDL3_SDL_H
#define B3_VITA_SDL3_SDL_H

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#define SDL_H_ 1
#define SDLCALL
#define SDL_DECLSPEC

typedef std::int8_t Sint8;
typedef std::uint8_t Uint8;
typedef std::int16_t Sint16;
typedef std::uint16_t Uint16;
typedef std::int32_t Sint32;
typedef std::uint32_t Uint32;
typedef std::int64_t Sint64;
typedef std::uint64_t Uint64;

// ---- version ----
#define SDL_MAJOR_VERSION 3
#define SDL_MINOR_VERSION 4
#define SDL_MICRO_VERSION 2
#define SDL_VERSIONNUM(major, minor, patch) ((major) * 1000000 + (minor) * 1000 + (patch))
#define SDL_VERSIONNUM_MAJOR(version) ((version) / 1000000)
#define SDL_VERSIONNUM_MINOR(version) (((version) / 1000) % 1000)
#define SDL_VERSIONNUM_MICRO(version) ((version) % 1000)
#define SDL_VERSION SDL_VERSIONNUM(SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_MICRO_VERSION)
#define SDL_VERSION_ATLEAST(X, Y, Z) (SDL_VERSION >= SDL_VERSIONNUM(X, Y, Z))

// ---- opaque handles ----
typedef struct SDL_Window SDL_Window;
typedef struct SDL_Gamepad SDL_Gamepad;
typedef struct SDL_GPUDevice SDL_GPUDevice;
typedef struct SDL_AudioStream SDL_AudioStream;

typedef Uint32 SDL_WindowID;
typedef Uint32 SDL_JoystickID;
typedef Uint32 SDL_KeyboardID;
typedef Uint32 SDL_MouseID;
typedef Uint32 SDL_DisplayID;
typedef Uint32 SDL_PropertiesID;
typedef Uint32 SDL_AudioDeviceID;
typedef Uint32 SDL_InitFlags;
typedef Uint64 SDL_WindowFlags;
typedef Uint32 SDL_MouseButtonFlags;
typedef Uint32 SDL_GPUShaderFormat;
typedef Uint32 SDL_SurfaceFlags;

// ---- init ----
#define SDL_INIT_AUDIO 0x00000010u
#define SDL_INIT_VIDEO 0x00000020u
#define SDL_INIT_JOYSTICK 0x00000200u
#define SDL_INIT_HAPTIC 0x00001000u
#define SDL_INIT_GAMEPAD 0x00002000u
#define SDL_INIT_EVENTS 0x00004000u
#define SDL_INIT_SENSOR 0x00008000u
#define SDL_INIT_CAMERA 0x00010000u

// ---- window flags ----
#define SDL_WINDOW_FULLSCREEN SDL_UINT64_C(0x0000000000000001)
#define SDL_WINDOW_OPENGL SDL_UINT64_C(0x0000000000000002)
#define SDL_WINDOW_OCCLUDED SDL_UINT64_C(0x0000000000000004)
#define SDL_WINDOW_HIDDEN SDL_UINT64_C(0x0000000000000008)
#define SDL_WINDOW_BORDERLESS SDL_UINT64_C(0x0000000000000010)
#define SDL_WINDOW_RESIZABLE SDL_UINT64_C(0x0000000000000020)
#define SDL_WINDOW_MINIMIZED SDL_UINT64_C(0x0000000000000040)
#define SDL_WINDOW_MAXIMIZED SDL_UINT64_C(0x0000000000000080)
#define SDL_WINDOW_MOUSE_GRABBED SDL_UINT64_C(0x0000000000000100)
#define SDL_WINDOW_INPUT_FOCUS SDL_UINT64_C(0x0000000000000200)
#define SDL_WINDOW_MOUSE_FOCUS SDL_UINT64_C(0x0000000000000400)
#define SDL_WINDOW_HIGH_PIXEL_DENSITY SDL_UINT64_C(0x0000000000002000)
#define SDL_WINDOW_VULKAN SDL_UINT64_C(0x0000000010000000)
#define SDL_WINDOW_METAL SDL_UINT64_C(0x0000000020000000)
#define SDL_UINT64_C(c) c##ULL

// ---- scancodes (USB HID usage page 7, SDL_scancode.h) ----
typedef enum SDL_Scancode {
    SDL_SCANCODE_UNKNOWN = 0,
    SDL_SCANCODE_A = 4, SDL_SCANCODE_B = 5, SDL_SCANCODE_C = 6, SDL_SCANCODE_D = 7, SDL_SCANCODE_E = 8, SDL_SCANCODE_F = 9,
    SDL_SCANCODE_G = 10, SDL_SCANCODE_H = 11, SDL_SCANCODE_I = 12, SDL_SCANCODE_J = 13, SDL_SCANCODE_K = 14,
    SDL_SCANCODE_L = 15, SDL_SCANCODE_M = 16, SDL_SCANCODE_N = 17, SDL_SCANCODE_O = 18, SDL_SCANCODE_P = 19,
    SDL_SCANCODE_Q = 20, SDL_SCANCODE_R = 21, SDL_SCANCODE_S = 22, SDL_SCANCODE_T = 23, SDL_SCANCODE_U = 24,
    SDL_SCANCODE_V = 25, SDL_SCANCODE_W = 26, SDL_SCANCODE_X = 27, SDL_SCANCODE_Y = 28, SDL_SCANCODE_Z = 29,
    SDL_SCANCODE_1 = 30, SDL_SCANCODE_2 = 31, SDL_SCANCODE_3 = 32, SDL_SCANCODE_4 = 33, SDL_SCANCODE_5 = 34,
    SDL_SCANCODE_6 = 35, SDL_SCANCODE_7 = 36, SDL_SCANCODE_8 = 37, SDL_SCANCODE_9 = 38, SDL_SCANCODE_0 = 39,
    SDL_SCANCODE_RETURN = 40, SDL_SCANCODE_ESCAPE = 41, SDL_SCANCODE_BACKSPACE = 42, SDL_SCANCODE_TAB = 43,
    SDL_SCANCODE_SPACE = 44, SDL_SCANCODE_MINUS = 45, SDL_SCANCODE_EQUALS = 46, SDL_SCANCODE_LEFTBRACKET = 47,
    SDL_SCANCODE_RIGHTBRACKET = 48, SDL_SCANCODE_BACKSLASH = 49, SDL_SCANCODE_NONUSHASH = 50,
    SDL_SCANCODE_SEMICOLON = 51, SDL_SCANCODE_APOSTROPHE = 52, SDL_SCANCODE_GRAVE = 53, SDL_SCANCODE_COMMA = 54,
    SDL_SCANCODE_PERIOD = 55, SDL_SCANCODE_SLASH = 56, SDL_SCANCODE_CAPSLOCK = 57,
    SDL_SCANCODE_F1 = 58, SDL_SCANCODE_F2 = 59, SDL_SCANCODE_F3 = 60, SDL_SCANCODE_F4 = 61, SDL_SCANCODE_F5 = 62,
    SDL_SCANCODE_F6 = 63, SDL_SCANCODE_F7 = 64, SDL_SCANCODE_F8 = 65, SDL_SCANCODE_F9 = 66, SDL_SCANCODE_F10 = 67,
    SDL_SCANCODE_F11 = 68, SDL_SCANCODE_F12 = 69,
    SDL_SCANCODE_PRINTSCREEN = 70, SDL_SCANCODE_SCROLLLOCK = 71, SDL_SCANCODE_PAUSE = 72, SDL_SCANCODE_INSERT = 73,
    SDL_SCANCODE_HOME = 74, SDL_SCANCODE_PAGEUP = 75, SDL_SCANCODE_DELETE = 76, SDL_SCANCODE_END = 77,
    SDL_SCANCODE_PAGEDOWN = 78, SDL_SCANCODE_RIGHT = 79, SDL_SCANCODE_LEFT = 80, SDL_SCANCODE_DOWN = 81,
    SDL_SCANCODE_UP = 82, SDL_SCANCODE_NUMLOCKCLEAR = 83,
    SDL_SCANCODE_KP_DIVIDE = 84, SDL_SCANCODE_KP_MULTIPLY = 85, SDL_SCANCODE_KP_MINUS = 86, SDL_SCANCODE_KP_PLUS = 87,
    SDL_SCANCODE_KP_ENTER = 88, SDL_SCANCODE_KP_1 = 89, SDL_SCANCODE_KP_2 = 90, SDL_SCANCODE_KP_3 = 91,
    SDL_SCANCODE_KP_4 = 92, SDL_SCANCODE_KP_5 = 93, SDL_SCANCODE_KP_6 = 94, SDL_SCANCODE_KP_7 = 95,
    SDL_SCANCODE_KP_8 = 96, SDL_SCANCODE_KP_9 = 97, SDL_SCANCODE_KP_0 = 98, SDL_SCANCODE_KP_PERIOD = 99,
    SDL_SCANCODE_NONUSBACKSLASH = 100, SDL_SCANCODE_APPLICATION = 101, SDL_SCANCODE_POWER = 102,
    SDL_SCANCODE_KP_EQUALS = 103,
    SDL_SCANCODE_F13 = 104, SDL_SCANCODE_F14 = 105, SDL_SCANCODE_F15 = 106, SDL_SCANCODE_F16 = 107,
    SDL_SCANCODE_F17 = 108, SDL_SCANCODE_F18 = 109, SDL_SCANCODE_F19 = 110, SDL_SCANCODE_F20 = 111,
    SDL_SCANCODE_F21 = 112, SDL_SCANCODE_F22 = 113, SDL_SCANCODE_F23 = 114, SDL_SCANCODE_F24 = 115,
    SDL_SCANCODE_LCTRL = 224, SDL_SCANCODE_LSHIFT = 225, SDL_SCANCODE_LALT = 226, SDL_SCANCODE_LGUI = 227,
    SDL_SCANCODE_RCTRL = 228, SDL_SCANCODE_RSHIFT = 229, SDL_SCANCODE_RALT = 230, SDL_SCANCODE_RGUI = 231,
    SDL_SCANCODE_COUNT = 512
} SDL_Scancode;

// ---- keycodes (SDL_keycode.h) ----
typedef Uint32 SDL_Keycode;
#define SDLK_SCANCODE_MASK (1u << 30)
#define SDL_SCANCODE_TO_KEYCODE(X) (SDL_Keycode(X) | SDLK_SCANCODE_MASK)
#define SDLK_UNKNOWN 0x00000000u
#define SDLK_RETURN 0x0000000du
#define SDLK_ESCAPE 0x0000001bu
#define SDLK_BACKSPACE 0x00000008u
#define SDLK_TAB 0x00000009u
#define SDLK_SPACE 0x00000020u
#define SDLK_COMMA 0x0000002cu
#define SDLK_MINUS 0x0000002du
#define SDLK_PERIOD 0x0000002eu
#define SDLK_SLASH 0x0000002fu
#define SDLK_0 0x00000030u
#define SDLK_1 0x00000031u
#define SDLK_2 0x00000032u
#define SDLK_3 0x00000033u
#define SDLK_4 0x00000034u
#define SDLK_5 0x00000035u
#define SDLK_6 0x00000036u
#define SDLK_7 0x00000037u
#define SDLK_8 0x00000038u
#define SDLK_9 0x00000039u
#define SDLK_SEMICOLON 0x0000003bu
#define SDLK_EQUALS 0x0000003du
#define SDLK_LEFTBRACKET 0x0000005bu
#define SDLK_BACKSLASH 0x0000005cu
#define SDLK_RIGHTBRACKET 0x0000005du
#define SDLK_GRAVE 0x00000060u
#define SDLK_A 0x00000061u
#define SDLK_B 0x00000062u
#define SDLK_C 0x00000063u
#define SDLK_D 0x00000064u
#define SDLK_E 0x00000065u
#define SDLK_F 0x00000066u
#define SDLK_G 0x00000067u
#define SDLK_H 0x00000068u
#define SDLK_I 0x00000069u
#define SDLK_J 0x0000006au
#define SDLK_K 0x0000006bu
#define SDLK_L 0x0000006cu
#define SDLK_M 0x0000006du
#define SDLK_N 0x0000006eu
#define SDLK_O 0x0000006fu
#define SDLK_P 0x00000070u
#define SDLK_Q 0x00000071u
#define SDLK_R 0x00000072u
#define SDLK_S 0x00000073u
#define SDLK_T 0x00000074u
#define SDLK_U 0x00000075u
#define SDLK_V 0x00000076u
#define SDLK_W 0x00000077u
#define SDLK_X 0x00000078u
#define SDLK_Y 0x00000079u
#define SDLK_Z 0x0000007au
#define SDLK_DELETE 0x0000007fu
#define SDLK_CAPSLOCK 0x40000039u
#define SDLK_F1 0x4000003au
#define SDLK_F2 0x4000003bu
#define SDLK_F3 0x4000003cu
#define SDLK_F4 0x4000003du
#define SDLK_F5 0x4000003eu
#define SDLK_F6 0x4000003fu
#define SDLK_F7 0x40000040u
#define SDLK_F8 0x40000041u
#define SDLK_F9 0x40000042u
#define SDLK_F10 0x40000043u
#define SDLK_F11 0x40000044u
#define SDLK_F12 0x40000045u
#define SDLK_PRINTSCREEN 0x40000046u
#define SDLK_SCROLLLOCK 0x40000047u
#define SDLK_PAUSE 0x40000048u
#define SDLK_INSERT 0x40000049u
#define SDLK_HOME 0x4000004au
#define SDLK_PAGEUP 0x4000004bu
#define SDLK_END 0x4000004du
#define SDLK_PAGEDOWN 0x4000004eu
#define SDLK_RIGHT 0x4000004fu
#define SDLK_LEFT 0x40000050u
#define SDLK_DOWN 0x40000051u
#define SDLK_UP 0x40000052u
#define SDLK_NUMLOCKCLEAR 0x40000053u
#define SDLK_KP_DIVIDE 0x40000054u
#define SDLK_KP_MULTIPLY 0x40000055u
#define SDLK_KP_MINUS 0x40000056u
#define SDLK_KP_PLUS 0x40000057u
#define SDLK_KP_ENTER 0x40000058u
#define SDLK_KP_PERIOD 0x40000063u
#define SDLK_LCTRL 0x400000e0u
#define SDLK_LSHIFT 0x400000e1u
#define SDLK_LALT 0x400000e2u
#define SDLK_LGUI 0x400000e3u
#define SDLK_RCTRL 0x400000e4u
#define SDLK_RSHIFT 0x400000e5u
#define SDLK_RALT 0x400000e6u
#define SDLK_RGUI 0x400000e7u

// ---- key modifiers ----
typedef Uint16 SDL_Keymod;
#define SDL_KMOD_NONE 0x0000u
#define SDL_KMOD_LSHIFT 0x0001u
#define SDL_KMOD_RSHIFT 0x0002u
#define SDL_KMOD_LEVEL5 0x0004u
#define SDL_KMOD_LCTRL 0x0040u
#define SDL_KMOD_RCTRL 0x0080u
#define SDL_KMOD_LALT 0x0100u
#define SDL_KMOD_RALT 0x0200u
#define SDL_KMOD_LGUI 0x0400u
#define SDL_KMOD_RGUI 0x0800u
#define SDL_KMOD_NUM 0x1000u
#define SDL_KMOD_CAPS 0x2000u
#define SDL_KMOD_MODE 0x4000u
#define SDL_KMOD_SCROLL 0x8000u
#define SDL_KMOD_CTRL (SDL_KMOD_LCTRL | SDL_KMOD_RCTRL)
#define SDL_KMOD_SHIFT (SDL_KMOD_LSHIFT | SDL_KMOD_RSHIFT)
#define SDL_KMOD_ALT (SDL_KMOD_LALT | SDL_KMOD_RALT)
#define SDL_KMOD_GUI (SDL_KMOD_LGUI | SDL_KMOD_RGUI)

// ---- mouse ----
#define SDL_BUTTON_LEFT 1
#define SDL_BUTTON_MIDDLE 2
#define SDL_BUTTON_RIGHT 3
#define SDL_BUTTON_X1 4
#define SDL_BUTTON_X2 5
typedef enum SDL_MouseWheelDirection { SDL_MOUSEWHEEL_NORMAL, SDL_MOUSEWHEEL_FLIPPED } SDL_MouseWheelDirection;

// ---- gamepads and sensors ----
typedef enum SDL_GamepadType {
    SDL_GAMEPAD_TYPE_UNKNOWN = 0, SDL_GAMEPAD_TYPE_STANDARD, SDL_GAMEPAD_TYPE_XBOX360, SDL_GAMEPAD_TYPE_XBOXONE,
    SDL_GAMEPAD_TYPE_PS3, SDL_GAMEPAD_TYPE_PS4, SDL_GAMEPAD_TYPE_PS5, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR, SDL_GAMEPAD_TYPE_GAMECUBE, SDL_GAMEPAD_TYPE_COUNT
} SDL_GamepadType;
typedef enum SDL_GamepadButton {
    SDL_GAMEPAD_BUTTON_INVALID = -1, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST,
    SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_GUIDE, SDL_GAMEPAD_BUTTON_START,
    SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
    SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN,
    SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_MISC1,
    SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2,
    SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, SDL_GAMEPAD_BUTTON_TOUCHPAD, SDL_GAMEPAD_BUTTON_MISC2, SDL_GAMEPAD_BUTTON_MISC3,
    SDL_GAMEPAD_BUTTON_MISC4, SDL_GAMEPAD_BUTTON_MISC5, SDL_GAMEPAD_BUTTON_MISC6, SDL_GAMEPAD_BUTTON_COUNT
} SDL_GamepadButton;
typedef enum SDL_GamepadButtonLabel {
    SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN, SDL_GAMEPAD_BUTTON_LABEL_A, SDL_GAMEPAD_BUTTON_LABEL_B,
    SDL_GAMEPAD_BUTTON_LABEL_X, SDL_GAMEPAD_BUTTON_LABEL_Y, SDL_GAMEPAD_BUTTON_LABEL_CROSS,
    SDL_GAMEPAD_BUTTON_LABEL_CIRCLE, SDL_GAMEPAD_BUTTON_LABEL_SQUARE, SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE
} SDL_GamepadButtonLabel;
typedef enum SDL_GamepadAxis {
    SDL_GAMEPAD_AXIS_INVALID = -1, SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX,
    SDL_GAMEPAD_AXIS_RIGHTY, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_GAMEPAD_AXIS_COUNT
} SDL_GamepadAxis;
typedef enum SDL_SensorType {
    SDL_SENSOR_INVALID = -1, SDL_SENSOR_UNKNOWN, SDL_SENSOR_ACCEL, SDL_SENSOR_GYRO, SDL_SENSOR_ACCEL_L,
    SDL_SENSOR_GYRO_L, SDL_SENSOR_ACCEL_R, SDL_SENSOR_GYRO_R
} SDL_SensorType;

// ---- events (SDL_events.h) ----
typedef enum SDL_EventType {
    SDL_EVENT_FIRST = 0,
    SDL_EVENT_QUIT = 0x100,
    SDL_EVENT_WINDOW_SHOWN = 0x202, SDL_EVENT_WINDOW_HIDDEN, SDL_EVENT_WINDOW_EXPOSED, SDL_EVENT_WINDOW_MOVED,
    SDL_EVENT_WINDOW_RESIZED, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, SDL_EVENT_WINDOW_METAL_VIEW_RESIZED,
    SDL_EVENT_WINDOW_MINIMIZED, SDL_EVENT_WINDOW_MAXIMIZED, SDL_EVENT_WINDOW_RESTORED, SDL_EVENT_WINDOW_MOUSE_ENTER,
    SDL_EVENT_WINDOW_MOUSE_LEAVE, SDL_EVENT_WINDOW_FOCUS_GAINED, SDL_EVENT_WINDOW_FOCUS_LOST,
    SDL_EVENT_WINDOW_CLOSE_REQUESTED, SDL_EVENT_WINDOW_HIT_TEST, SDL_EVENT_WINDOW_ICCPROF_CHANGED,
    SDL_EVENT_WINDOW_DISPLAY_CHANGED,   // (1.4.0 merge)
    SDL_EVENT_DISPLAY_ORIENTATION = 0x151, SDL_EVENT_DISPLAY_ADDED, SDL_EVENT_DISPLAY_REMOVED, SDL_EVENT_DISPLAY_MOVED,
    SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED, SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED, SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED,
    SDL_EVENT_KEY_DOWN = 0x300, SDL_EVENT_KEY_UP, SDL_EVENT_TEXT_EDITING, SDL_EVENT_TEXT_INPUT,
    SDL_EVENT_MOUSE_MOTION = 0x400, SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_EVENT_MOUSE_BUTTON_UP, SDL_EVENT_MOUSE_WHEEL,
    SDL_EVENT_GAMEPAD_AXIS_MOTION = 0x650, SDL_EVENT_GAMEPAD_BUTTON_DOWN, SDL_EVENT_GAMEPAD_BUTTON_UP,
    SDL_EVENT_GAMEPAD_ADDED, SDL_EVENT_GAMEPAD_REMOVED, SDL_EVENT_GAMEPAD_REMAPPED, SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN,
    SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION, SDL_EVENT_GAMEPAD_TOUCHPAD_UP, SDL_EVENT_GAMEPAD_SENSOR_UPDATE,
    SDL_EVENT_AUDIO_DEVICE_ADDED = 0x1100, SDL_EVENT_AUDIO_DEVICE_REMOVED, SDL_EVENT_AUDIO_DEVICE_FORMAT_CHANGED,   // (1.4.0 merge)
    SDL_EVENT_USER = 0x8000,
    SDL_EVENT_LAST = 0xFFFF,
    SDL_EVENT_ENUM_PADDING = 0x7FFFFFFF
} SDL_EventType;

typedef struct SDL_CommonEvent { Uint32 type; Uint32 reserved; Uint64 timestamp; } SDL_CommonEvent;
typedef struct SDL_QuitEvent { SDL_EventType type; Uint32 reserved; Uint64 timestamp; } SDL_QuitEvent;
typedef struct SDL_WindowEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_WindowID windowID; Sint32 data1; Sint32 data2;
} SDL_WindowEvent;
typedef struct SDL_KeyboardEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_WindowID windowID; SDL_KeyboardID which;
    SDL_Scancode scancode; SDL_Keycode key; SDL_Keymod mod; Uint16 raw; bool down; bool repeat;
} SDL_KeyboardEvent;
typedef struct SDL_TextInputEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_WindowID windowID; const char* text;
} SDL_TextInputEvent;
typedef struct SDL_TextEditingEvent {   // (1.4.0 merge: nativepad's IME check)
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_WindowID windowID; const char* text; Sint32 start; Sint32 length;
} SDL_TextEditingEvent;
typedef struct SDL_AudioDeviceEvent {   // (1.4.0 merge: nativeaudio's device changes; none on the Vita)
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_AudioDeviceID which; bool recording; Uint8 padding1;
    Uint8 padding2; Uint8 padding3;
} SDL_AudioDeviceEvent;
typedef struct SDL_MouseMotionEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_WindowID windowID; SDL_MouseID which;
    SDL_MouseButtonFlags state; float x; float y; float xrel; float yrel;
} SDL_MouseMotionEvent;
typedef struct SDL_MouseButtonEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_WindowID windowID; SDL_MouseID which; Uint8 button;
    bool down; Uint8 clicks; Uint8 padding; float x; float y;
} SDL_MouseButtonEvent;
typedef struct SDL_MouseWheelEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_WindowID windowID; SDL_MouseID which; float x; float y;
    SDL_MouseWheelDirection direction; float mouse_x; float mouse_y; Sint32 integer_x; Sint32 integer_y;
} SDL_MouseWheelEvent;
typedef struct SDL_GamepadDeviceEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_JoystickID which;
} SDL_GamepadDeviceEvent;
typedef struct SDL_GamepadAxisEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_JoystickID which; Uint8 axis; Uint8 padding1;
    Uint8 padding2; Uint8 padding3; Sint16 value; Uint16 padding4;
} SDL_GamepadAxisEvent;
typedef struct SDL_GamepadButtonEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_JoystickID which; Uint8 button; bool down;
    Uint8 padding1; Uint8 padding2;
} SDL_GamepadButtonEvent;
typedef struct SDL_GamepadSensorEvent {
    SDL_EventType type; Uint32 reserved; Uint64 timestamp; SDL_JoystickID which; Sint32 sensor; float data[3];
    Uint64 sensor_timestamp;
} SDL_GamepadSensorEvent;

typedef union SDL_Event {
    Uint32 type;
    SDL_CommonEvent common;
    SDL_WindowEvent window;
    SDL_KeyboardEvent key;
    SDL_TextInputEvent text;
    SDL_TextEditingEvent edit;
    SDL_AudioDeviceEvent adevice;
    SDL_MouseMotionEvent motion;
    SDL_MouseButtonEvent button;
    SDL_MouseWheelEvent wheel;
    SDL_GamepadDeviceEvent gdevice;
    SDL_GamepadAxisEvent gaxis;
    SDL_GamepadButtonEvent gbutton;
    SDL_GamepadSensorEvent gsensor;
    SDL_QuitEvent quit;
    Uint8 padding[128];
} SDL_Event;

// ---- hints, properties ----
typedef enum SDL_HintPriority { SDL_HINT_DEFAULT, SDL_HINT_NORMAL, SDL_HINT_OVERRIDE } SDL_HintPriority;
#define SDL_HINT_VIDEO_DRIVER "SDL_VIDEO_DRIVER"
#define SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN "SDL_WINDOW_ACTIVATE_WHEN_SHOWN"
#define SDL_HINT_ENABLE_SCREEN_KEYBOARD "SDL_ENABLE_SCREEN_KEYBOARD"                       // (1.4.0 merge)
#define SDL_HINT_JOYSTICK_RAWINPUT "SDL_JOYSTICK_RAWINPUT"                                 // (1.4.0 merge)
#define SDL_HINT_JOYSTICK_RAWINPUT_CORRELATE_XINPUT "SDL_JOYSTICK_RAWINPUT_CORRELATE_XINPUT"
#define SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN "SDL.joystick.cap.trigger_rumble"
#define SDL_PROP_GPU_DEVICE_NAME_STRING "SDL.gpu.device.name"
#define SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING "SDL.gpu.device.driver_name"
#define SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING "SDL.gpu.device.driver_version"
#define SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING "SDL.gpu.device.driver_info"

// ---- misc enums ----
typedef enum SDL_PowerState {
    SDL_POWERSTATE_ERROR = -1, SDL_POWERSTATE_UNKNOWN, SDL_POWERSTATE_ON_BATTERY, SDL_POWERSTATE_NO_BATTERY,
    SDL_POWERSTATE_CHARGING, SDL_POWERSTATE_CHARGED
} SDL_PowerState;
typedef enum SDL_ThreadPriority {
    SDL_THREAD_PRIORITY_LOW, SDL_THREAD_PRIORITY_NORMAL, SDL_THREAD_PRIORITY_HIGH, SDL_THREAD_PRIORITY_TIME_CRITICAL
} SDL_ThreadPriority;
typedef enum SDL_Folder {
    SDL_FOLDER_HOME, SDL_FOLDER_DESKTOP, SDL_FOLDER_DOCUMENTS, SDL_FOLDER_DOWNLOADS, SDL_FOLDER_MUSIC,
    SDL_FOLDER_PICTURES, SDL_FOLDER_PUBLICSHARE, SDL_FOLDER_SAVEDGAMES, SDL_FOLDER_SCREENSHOTS, SDL_FOLDER_TEMPLATES,
    SDL_FOLDER_VIDEOS, SDL_FOLDER_COUNT
} SDL_Folder;

// ---- surfaces (the app icon) ----
typedef enum SDL_PixelFormat {
    SDL_PIXELFORMAT_UNKNOWN = 0,
    SDL_PIXELFORMAT_ABGR8888 = 0x16762004u,
    SDL_PIXELFORMAT_RGBA32 = SDL_PIXELFORMAT_ABGR8888   // little-endian
} SDL_PixelFormat;
typedef struct SDL_Surface {
    SDL_SurfaceFlags flags; SDL_PixelFormat format; int w; int h; int pitch; void* pixels; int refcount; void* reserved;
} SDL_Surface;

// ---- dialogs ----
typedef struct SDL_DialogFileFilter { const char* name; const char* pattern; } SDL_DialogFileFilter;
typedef void(SDLCALL* SDL_DialogFileCallback)(void* userdata, const char* const* filelist, int filter);

// ---- displays (sysinfo) ----
typedef struct SDL_DisplayMode {
    SDL_DisplayID displayID; SDL_PixelFormat format; int w; int h; float pixel_density; float refresh_rate;
    int refresh_rate_numerator; int refresh_rate_denominator; void* internal;
} SDL_DisplayMode;

// ---- audio (src/native/audio_device.cpp: no device here, the game runs silent through it) ----
typedef enum SDL_AudioFormat {
    SDL_AUDIO_UNKNOWN = 0, SDL_AUDIO_U8 = 0x0008u, SDL_AUDIO_S8 = 0x8008u, SDL_AUDIO_S16LE = 0x8010u,
    SDL_AUDIO_S16BE = 0x9010u, SDL_AUDIO_S32LE = 0x8020u, SDL_AUDIO_F32LE = 0x8120u, SDL_AUDIO_S16 = SDL_AUDIO_S16LE
} SDL_AudioFormat;
typedef struct SDL_AudioSpec { SDL_AudioFormat format; int channels; int freq; } SDL_AudioSpec;
typedef void(SDLCALL* SDL_AudioStreamCallback)(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                               int total_amount);
#define SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK ((SDL_AudioDeviceID)0xFFFFFFFFu)
#define SDL_AUDIO_DEVICE_DEFAULT_RECORDING ((SDL_AudioDeviceID)0xFFFFFFFEu)

// ---- GPU (sysinfo only; the device itself is the Vita's GXM backend) ----
#define SDL_GPU_SHADERFORMAT_INVALID 0u
#define SDL_GPU_SHADERFORMAT_PRIVATE (1u << 0)
#define SDL_GPU_SHADERFORMAT_SPIRV (1u << 1)
#define SDL_GPU_SHADERFORMAT_DXBC (1u << 2)
#define SDL_GPU_SHADERFORMAT_DXIL (1u << 3)
#define SDL_GPU_SHADERFORMAT_MSL (1u << 4)
#define SDL_GPU_SHADERFORMAT_METALLIB (1u << 5)

extern "C" {

// ---- out of line (sdl3_vita.cpp) ----
SDL_Window* SDL_CreateWindow(const char* title, int w, int h, SDL_WindowFlags flags);
SDL_Window* SDL_GetWindowFromID(SDL_WindowID id);
bool SDL_GetWindowSize(SDL_Window* window, int* w, int* h);
const bool* SDL_GetKeyboardState(int* numkeys);
char* SDL_GetPrefPath(const char* org, const char* app);
const char* SDL_GetUserFolder(SDL_Folder folder);
Uint64 SDL_GetTicks(void);
Uint64 SDL_GetTicksNS(void);
Uint64 SDL_GetPerformanceCounter(void);
Uint64 SDL_GetPerformanceFrequency(void);
void SDL_Delay(Uint32 ms);
void SDL_DelayNS(Uint64 ns);
void SDL_DelayPrecise(Uint64 ns);
SDL_PowerState SDL_GetPowerInfo(int* seconds, int* percent);
int SDL_GetNumLogicalCPUCores(void);

// ---- inert: memory, errors ----
inline void* SDL_malloc(std::size_t n) { return std::malloc(n); }
inline void SDL_free(void* p) { std::free(p); }
inline const char* SDL_GetError(void) { return ""; }
inline bool SDL_ClearError(void) { return true; }

// ---- init ----
inline bool SDL_Init(SDL_InitFlags) { return true; }
inline bool SDL_InitSubSystem(SDL_InitFlags) { return true; }
inline void SDL_QuitSubSystem(SDL_InitFlags) {}
inline SDL_InitFlags SDL_WasInit(SDL_InitFlags flags) { return flags; }
inline void SDL_Quit(void) {}
inline bool SDL_SetAppMetadata(const char*, const char*, const char*) { return true; }
inline bool SDL_RegisterApp(const char*, Uint32, void*) { return true; }
inline void SDL_UnregisterApp(void) {}
inline bool SDL_SetHint(const char*, const char*) { return true; }
inline bool SDL_ResetHint(const char*) { return true; }   // (1.4.0 merge)
inline bool SDL_SetHintWithPriority(const char*, const char*, SDL_HintPriority) { return true; }
inline const char* SDL_GetHint(const char*) { return nullptr; }
inline bool SDL_SetCurrentThreadPriority(SDL_ThreadPriority) { return true; }
inline const char* SDL_GetPlatform(void) { return "PS Vita"; }
inline int SDL_GetVersion(void) { return SDL_VERSION; }
inline int SDL_GetSystemRAM(void) { return 512; }
inline const char* SDL_GetCurrentVideoDriver(void) { return "vita"; }
inline const char* SDL_GetCurrentAudioDriver(void) { return nullptr; }

// ---- window (one fixed 960x544 screen) ----
inline void SDL_DestroyWindow(SDL_Window*) {}
inline SDL_WindowID SDL_GetWindowID(SDL_Window*) { return 1; }
inline SDL_WindowFlags SDL_GetWindowFlags(SDL_Window*) { return SDL_WINDOW_FULLSCREEN | SDL_WINDOW_INPUT_FOCUS; }
inline bool SDL_GetWindowSizeInPixels(SDL_Window* w, int* pw, int* ph) { return SDL_GetWindowSize(w, pw, ph); }
inline bool SDL_SetWindowFullscreen(SDL_Window*, bool) { return true; }
inline bool SDL_SetWindowTitle(SDL_Window*, const char*) { return true; }
inline bool SDL_SetWindowIcon(SDL_Window*, SDL_Surface*) { return true; }
inline bool SDL_SetWindowRelativeMouseMode(SDL_Window*, bool) { return true; }
inline bool SDL_ShowWindow(SDL_Window*) { return true; }
inline bool SDL_HideWindow(SDL_Window*) { return true; }
inline bool SDL_RaiseWindow(SDL_Window*) { return true; }
inline bool SDL_ShowCursor(void) { return true; }
inline bool SDL_HideCursor(void) { return true; }
inline bool SDL_StartTextInput(SDL_Window*) { return true; }
inline bool SDL_StopTextInput(SDL_Window*) { return true; }
inline bool SDL_TextInputActive(SDL_Window*) { return false; }

// ---- events and keyboard ----
inline bool SDL_PollEvent(SDL_Event*) { return false; }
inline bool SDL_WaitEventTimeout(SDL_Event*, Sint32) { return false; }
inline void SDL_PumpEvents(void) {}
inline void SDL_ResetKeyboard(void) {}
inline SDL_Keymod SDL_GetModState(void) { return SDL_KMOD_NONE; }
inline SDL_Keycode SDL_GetKeyFromName(const char*) { return SDLK_UNKNOWN; }
inline SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode, SDL_Keymod, bool) { return SDLK_UNKNOWN; }

// ---- gamepads: none ----
inline SDL_JoystickID* SDL_GetGamepads(int* count) { if (count) *count = 0; return nullptr; }
inline bool SDL_HasGamepad(void) { return false; }
inline SDL_Gamepad* SDL_OpenGamepad(SDL_JoystickID) { return nullptr; }
inline void SDL_CloseGamepad(SDL_Gamepad*) {}
inline SDL_Gamepad* SDL_GetGamepadFromID(SDL_JoystickID) { return nullptr; }
inline SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad*) { return 0; }
inline const char* SDL_GetGamepadName(SDL_Gamepad*) { return nullptr; }
inline SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad*) { return SDL_GAMEPAD_TYPE_UNKNOWN; }
inline SDL_GamepadType SDL_GetGamepadTypeForID(SDL_JoystickID) { return SDL_GAMEPAD_TYPE_UNKNOWN; }
inline SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad*) { return 0; }
inline bool SDL_GetGamepadButton(SDL_Gamepad*, SDL_GamepadButton) { return false; }
inline Sint16 SDL_GetGamepadAxis(SDL_Gamepad*, SDL_GamepadAxis) { return 0; }
inline SDL_GamepadButtonLabel SDL_GetGamepadButtonLabel(SDL_Gamepad*, SDL_GamepadButton) {
    return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
}
inline SDL_GamepadButtonLabel SDL_GetGamepadButtonLabelForType(SDL_GamepadType, SDL_GamepadButton) {
    return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
}
inline bool SDL_GamepadHasSensor(SDL_Gamepad*, SDL_SensorType) { return false; }
inline bool SDL_SetGamepadSensorEnabled(SDL_Gamepad*, SDL_SensorType, bool) { return false; }
inline bool SDL_RumbleGamepad(SDL_Gamepad*, Uint16, Uint16, Uint32) { return false; }
inline bool SDL_RumbleGamepadTriggers(SDL_Gamepad*, Uint16, Uint16, Uint32) { return false; }
inline bool SDL_SendGamepadEffect(SDL_Gamepad*, const void*, int) { return false; }

// ---- properties ----
inline bool SDL_GetBooleanProperty(SDL_PropertiesID, const char*, bool default_value) { return default_value; }
inline const char* SDL_GetStringProperty(SDL_PropertiesID, const char*, const char* default_value) {
    return default_value;
}
inline Sint64 SDL_GetNumberProperty(SDL_PropertiesID, const char*, Sint64 default_value) { return default_value; }

// ---- dialogs, URLs, clipboard: nothing (the callbacks are never called) ----
inline void SDL_ShowOpenFileDialog(SDL_DialogFileCallback, void*, SDL_Window*, const SDL_DialogFileFilter*, int,
                                   const char*, bool) {}
inline void SDL_ShowSaveFileDialog(SDL_DialogFileCallback, void*, SDL_Window*, const SDL_DialogFileFilter*, int,
                                   const char*) {}
inline void SDL_ShowOpenFolderDialog(SDL_DialogFileCallback, void*, SDL_Window*, const char*, bool) {}
inline bool SDL_OpenURL(const char*) { return false; }
inline bool SDL_SetClipboardText(const char*) { return false; }

// ---- surfaces: the icon is never shown; a null surface (the callers check) ----
inline SDL_Surface* SDL_CreateSurfaceFrom(int, int, SDL_PixelFormat, void*, int) { return nullptr; }
inline void SDL_DestroySurface(SDL_Surface*) {}

// ---- displays: none listed ----
inline SDL_DisplayID* SDL_GetDisplays(int* count) { if (count) *count = 0; return nullptr; }
inline SDL_DisplayID SDL_GetPrimaryDisplay(void) { return 0; }
inline SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window*) { return 0; }   // (1.4.0 merge)
inline const char* SDL_GetDisplayName(SDL_DisplayID) { return nullptr; }
inline const SDL_DisplayMode* SDL_GetCurrentDisplayMode(SDL_DisplayID) { return nullptr; }
inline float SDL_GetDisplayContentScale(SDL_DisplayID) { return 1.0f; }

// ---- audio (vita/src/vita_audio.cpp, a sceAudioOut port behind B3VITA_AUDIO_OUT=1; unset: no device, silent) ----
SDL_AudioStream* SDL_OpenAudioDeviceStream(SDL_AudioDeviceID, const SDL_AudioSpec*, SDL_AudioStreamCallback, void*);
bool SDL_ResumeAudioStreamDevice(SDL_AudioStream*);
void SDL_DestroyAudioStream(SDL_AudioStream*);
bool SDL_PutAudioStreamData(SDL_AudioStream*, const void*, int);
int SDL_GetAudioStreamData(SDL_AudioStream*, void*, int);
int SDL_GetAudioStreamQueued(SDL_AudioStream*);
// (1.4.0 merge: audio_device.cpp's block size, device follow-up and rate control; vita_audio.cpp: the port's id and
// block, no device list / names (nothing to follow), the frequency ratio applied by the port's resampler)
SDL_AudioDeviceID SDL_GetAudioStreamDevice(SDL_AudioStream*);
bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID, SDL_AudioSpec*, int* frames);
inline const char* SDL_GetAudioDeviceName(SDL_AudioDeviceID) { return nullptr; }
inline SDL_AudioDeviceID* SDL_GetAudioPlaybackDevices(int* count) { if (count) *count = 0; return nullptr; }
bool SDL_SetAudioStreamFrequencyRatio(SDL_AudioStream*, float);

// ---- GPU (sysinfo's description only: no SDL GPU device on the Vita) ----
inline SDL_GPUDevice* SDL_CreateGPUDevice(SDL_GPUShaderFormat, bool, const char*) { return nullptr; }
inline void SDL_DestroyGPUDevice(SDL_GPUDevice*) {}
inline const char* SDL_GetGPUDeviceDriver(SDL_GPUDevice*) { return "gxm"; }
inline SDL_PropertiesID SDL_GetGPUDeviceProperties(SDL_GPUDevice*) { return 0; }
inline int SDL_GetNumGPUDrivers(void) { return 0; }
inline const char* SDL_GetGPUDriver(int) { return nullptr; }

}  // extern "C"

#endif
