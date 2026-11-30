/* Host-side dump of the LATA machine's generated DTB. */
#include "loongemu/lata-machine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    static uint8_t ram[64u << 20];
    LataMachine m;

    (void)argc; (void)argv;
    if (!lata_machine_init(&m, ram, sizeof(ram), 2, NULL, 0)) {
        fprintf(stderr, "machine init failed\n");
        return 1;
    }
    if (!lata_machine_build_dtb(&m)) {
        fprintf(stderr, "build_dtb failed\n");
        return 1;
    }
    FILE *f = fopen("build/lata_virt.dtb", "wb");
    fwrite(ram + LATA_MACHINE_DTB_RESERVE, 1, m.dtb_size, f);
    fclose(f);
    printf("wrote build/lata_virt.dtb size=%llu addr=%llx\n",
           (unsigned long long)m.dtb_size, (unsigned long long)m.dtb_addr);
    return 0;
}
