/*
 * The built library loaded as Soloist loads it, with every name it needs
 * looked up at once, and asked for each name of ABI.txt.
 *
 *   shim_names_test LIBRARY ABI.txt
 */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    char line[200];
    int asked = 0, missing = 0;
    void *library;
    FILE *names;

    if (argc != 3 || !(names = fopen(argv[2], "r")))
        return 2;
    library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library)
    {
        fprintf(stderr, "FAIL the library is not loaded: %s\n", dlerror());
        return 1;
    }
    while (fgets(line, sizeof(line), names))
    {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "pa_", 3) != 0)
            continue;
        asked++;
        if (!dlsym(library, line))
        {
            missing++;
            fprintf(stderr, "FAIL the library has no %s\n", line);
        }
    }
    fclose(names);
    dlclose(library);
    printf("names: %d asked for, %d missing\n", asked, missing);
    return asked == 48 && missing == 0 ? 0 : 1;
}
