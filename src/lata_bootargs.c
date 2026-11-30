/* The Apple arm64 boot_args builder. See loongemu/lata-bootargs.h. */
#include <string.h>

#include "loongemu/lata-bootargs.h"

void lata_bootargs_init(LataBootArgs *args, uint64_t virt_base,
                        uint64_t phys_base, uint64_t mem_size,
                        uint64_t top_of_kernel_data, uint64_t device_tree,
                        uint32_t device_tree_length)
{
    if (args == NULL) {
        return;
    }
    /* Zero first: every reserved field is expected to be zero, and the video
     * block starts in text mode (display == 0). */
    memset(args, 0, sizeof(*args));
    args->revision = LATA_BOOTARGS_REVISION;
    args->version = LATA_BOOTARGS_VERSION;
    args->virt_base = virt_base;
    args->phys_base = phys_base;
    args->mem_size = mem_size;
    args->top_of_kernel_data = top_of_kernel_data;
    args->device_tree = device_tree;
    args->device_tree_length = device_tree_length;
    args->mem_size_actual = (uint32_t)mem_size;
}

int lata_bootargs_set_command_line(LataBootArgs *args, const char *line)
{
    size_t len;

    if (args == NULL) {
        return 0;
    }
    if (line == NULL) {
        args->command_line[0] = '\0';
        return 1;
    }
    len = strlen(line);
    if (len > LATA_BOOTARGS_COMMAND_LINE - 1u) {
        len = LATA_BOOTARGS_COMMAND_LINE - 1u;
    }
    memcpy(args->command_line, line, len);
    args->command_line[len] = '\0';
    return strlen(line) <= LATA_BOOTARGS_COMMAND_LINE - 1u;
}

void lata_bootargs_set_revision(LataBootArgs *args, uint16_t revision,
                                uint16_t version)
{
    if (args == NULL) {
        return;
    }
    args->revision = revision;
    args->version = version;
}

void lata_bootargs_set_video(LataBootArgs *args, uint64_t phys_addr,
                             uint32_t width, uint32_t height,
                             uint32_t row_bytes, uint32_t depth)
{
    if (args == NULL) {
        return;
    }
    args->video.base_addr = phys_addr;
    args->video.display = phys_addr != 0 ? 1u : 0u;
    args->video.width = width;
    args->video.height = height;
    args->video.row_bytes = row_bytes;
    args->video.depth = depth;
}
