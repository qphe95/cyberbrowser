/* drv_gpu.c - Eva's driver for cb_gpu.exe (gpu_main.c): its main, with any
 * command line.  One thread.  Vulkan, the only backend, is lib_gpu.c's model
 * (none, or one that fails, at any call). */
#define main gpu_main
#include "gpu_main.c"
#undef main
#include "drv.h"

int main(void) {
    static char *argv[FC_MAX_ARGS];
    static const char *const fixed[] = { "--chan", NULL, NULL, NULL };
    int argc = fc_command_line(argv, fixed, 4, 1, 32);
    return gpu_main(argc, argv);
}
