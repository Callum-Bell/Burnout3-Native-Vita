// Native mode (B3VITA_NATIVE in vita/CMakeLists.txt, NATIVE_MODE=1 in the Makefile): force-included into every unit of a
// native build, never into the exact build (whose objects stay byte-identical).
// Two link-time guards against mixing the two modes' objects (every generated function is extern "C", so an inline
// namespace could not catch it):
//  1. one .note.b3mode record per object, "native <stage mask> <the unit's path>" (an unallocated ELF note, name "B3M"): the
//     post-link check (tools/native/b3mode_check.py) fails a native link holding an exact or stale-stage object.
//  2. a reference to b3_mode_native from a non-allocated section (.b3mode.ref): only src/native/native_mode.cpp defines it,
//     and only native builds compile it, so a native object in an exact link fails with an undefined reference.
// C and C++ (top-level asm only).
#ifndef B3HOST_B3MODE_H
#define B3HOST_B3MODE_H
#if !defined(B3_NATIVE_MODE) || !B3_NATIVE_MODE
#error "b3host/b3mode.h is force-included by native-mode builds only (B3_NATIVE_MODE=1)"
#endif
#ifndef B3NM_MASK
#error "native mode: B3NM_MASK (the stage mask) must be defined by the build"
#endif
#define B3NM_STR_(x) #x
#define B3NM_STR(x) B3NM_STR_(x)
// The note: namesz 4 ("B3M\0"), descsz, type 1, the name, the description (NUL-terminated, padded to 4).
__asm__(".pushsection .note.b3mode,\"\"\n"
        ".balign 4\n"
        ".long 4\n"
        ".long 2f-1f\n"
        ".long 1\n"
        ".asciz \"B3M\"\n"
        "1: .asciz \"native " B3NM_STR(B3NM_MASK) " " __BASE_FILE__ "\"\n"
        "2: .balign 4\n"
        ".popsection\n"
        ".pushsection .b3mode.ref,\"\"\n"
        ".long b3_mode_native\n"
        ".popsection\n");
#endif
