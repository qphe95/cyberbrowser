/* cb_main.c - cyberbrowser.exe: the whole browser, one executable.
 *
 *   cyberbrowser.exe [url ...]                the browser: the coordinator
 *   cyberbrowser.exe --type=<role> ...        one of the processes it starts
 *
 * The coordinator starts this same executable again for each of the others
 * (SANDBOX_DESIGN.md section 2), each in its own sandbox: --type=ui, tab,
 * net, store, loop, gpu or webgpu, the role's own arguments after it.  One
 * image instead of one per process: the engine (the tab's and the network
 * process's) and the C runtime are in it once.
 *
 * It is a windowed program (no console comes with it when it is opened);
 * started from a console, the coordinator writes to that console. */
#include <windows.h>
#include <stdio.h>
#include <string.h>

int cb_coord_main(int argc, char **argv);
int cb_ui_main(int argc, char **argv);
int cb_tab_main(int argc, char **argv);
int cb_net_main(int argc, char **argv);
int cb_store_main(int argc, char **argv);
int cb_loop_main(int argc, char **argv);
int cb_gpu_main(int argc, char **argv);
int cb_webgpu_main(int argc, char **argv);

static const struct {
    const char *name;
    int (*fn)(int, char **);
} k_roles[] = {
    { "ui", cb_ui_main },       { "tab", cb_tab_main },   { "net", cb_net_main },   { "store", cb_store_main },
    { "loop", cb_loop_main },   { "gpu", cb_gpu_main },   { "webgpu", cb_webgpu_main },
};

/* (no standard error of its own -- opened from a console, not redirected: the console it was started from) */
static void use_parent_console(void) {
    HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE && GetFileType(e) != FILE_TYPE_UNKNOWN) return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    freopen("CONOUT$", "w", stdout);
    freopen("CONOUT$", "w", stderr);
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strncmp(argv[1], "--type=", 7)) {
        const char *role = argv[1] + 7;
        for (size_t i = 0; i < sizeof(k_roles) / sizeof(k_roles[0]); i++)
            if (!strcmp(role, k_roles[i].name)) {
                argv[1] = argv[0];   /* (its arguments as its own program had them) */
                return k_roles[i].fn(argc - 1, argv + 1);
            }
        fprintf(stderr, "cyberbrowser: no process type %s\n", role);
        return 2;
    }
    use_parent_console();
    return cb_coord_main(argc, argv);
}
