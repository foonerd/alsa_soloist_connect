/*
 * A client that loads the library and lets go of it again, as it may: the
 * library has a thread of its own from the moment it is loaded, and that
 * thread still has its work to do.
 *
 *   shim_unload_test LIBRARY
 *
 * The program is not linked with the library: one that is has it for good.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
    void *library;

    if (argc != 2) {
        fprintf(stderr, "usage: %s LIBRARY\n", argv[0]);
        return 2;
    }
    library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return 2;
    }
    if (!dlsym(library, "pa_threaded_mainloop_new")) {
        fprintf(stderr, "%s\n", dlerror());
        return 2;
    }
    if (dlclose(library) != 0) {
        fprintf(stderr, "%s\n", dlerror());
        return 2;
    }
    /* The thread overwrites the API key two seconds after the load. */
    sleep(3);
    printf("unload: the process is there three seconds later\n");
    return 0;
}
