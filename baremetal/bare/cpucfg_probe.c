/* Minimal CPUCFG.2 readback: which feature bits does the running CPU
 * advertise? Distinguishes "emulator advertises LBT" from "probe not run". */
#include <stdint.h>

#define UART0_THR ((volatile unsigned char *)0x1fe001e0)
static void putc_(int c) { *UART0_THR = (unsigned char)c; }
static void puts_(const char *s) { while (*s) putc_(*s++); }
static void puthex(uint64_t v)
{
    char b[17];
    for (int i = 15; i >= 0; i--) b[15 - i] = "0123456789abcdef"[(v >> (i * 4)) & 0xf];
    b[16] = 0;
    puts_(b);
}

void kmain(void);
__asm__(".text\n.globl _start\n_start:\n"
        "  pcalau12i $sp, %pc_hi20(kstack)\n  addi.d $sp, $sp, %pc_lo12(kstack)\n"
        "  lu12i.w $t0, 16\n  add.d $sp, $sp, $t0\n  bl kmain\n1: b 1b\n");
static char kstack[16384] __attribute__((aligned(16), used));

static inline uint64_t cpucfg(uint32_t r)
{
    uint64_t v;
    __asm__ volatile("cpucfg %0, %1" : "=r"(v) : "r"(r));
    return v;
}

void kmain(void)
{
    for (uint32_t i = 0; i <= 0x10; i++) {
        puts_("cfg["); puthex(i); puts_("]="); puthex(cpucfg(i)); puts_("\n");
    }
    puts_("cpucfg-probe: done\n");
}
