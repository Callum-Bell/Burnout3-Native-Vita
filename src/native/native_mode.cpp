// Native mode only (B3VITA_NATIVE / make NATIVE_MODE=1; never compiled into the exact build): the symbol every native
// object references (include/b3host/b3mode.h, guard 2)
#if !defined(B3_NATIVE_MODE) || !B3_NATIVE_MODE
#error "src/native/native_mode.cpp belongs to native-mode builds only"
#endif
extern "C" {
extern const int b3_mode_native;
__attribute__((used)) const int b3_mode_native = B3NM_MASK;   // used: its references are top-level asm (LTO sees none)
}
