/*
 * The enlarging network's weights (src/nn/realesr-animevideov3.b1w), put into the library as they are.
 * Built from the repository's root, or with B1U_ROOT set to it; B1U_NO_PACKS leaves them out, and
 * b1u_enlarger_open then needs the pack's path.
 */
#include <stdint.h>

#ifndef B1U_NO_PACKS
#ifndef B1U_ROOT
#define B1U_ROOT "."
#endif
#ifdef __APPLE__
#define SECTION ".const_data\n"
#define SYM(x) "_" x
#else
#define SECTION ".section .rodata\n"
#define SYM(x) x
#endif
__asm__(SECTION
        ".globl " SYM("b1u_enlarge_pack") "\n"
        ".globl " SYM("b1u_enlarge_pack_end") "\n"
        ".balign 64\n" SYM("b1u_enlarge_pack") ":\n"
        ".incbin \"" B1U_ROOT "/src/nn/realesr-animevideov3.b1w\"\n" SYM("b1u_enlarge_pack_end") ":\n"
        ".byte 0\n"
        ".text\n");
const int b1u_enlarge_packed = 1;
#else
const uint8_t b1u_enlarge_pack[1] = {0}, b1u_enlarge_pack_end[1] = {0};
const int b1u_enlarge_packed = 0;
#endif
