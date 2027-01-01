/*
 * The names of this process's threads, as the system lists them.
 */
#ifndef SHIM_TEST_THREAD_NAMES_H
#define SHIM_TEST_THREAD_NAMES_H

#include <glob.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Whether a thread of this name is there, or comes within a second: a thread
 * gives itself its name, and may not have run yet. */
static int
thread_is_there(const char *wanted)
{
    const struct timespec step = { 0, 10 * 1000000 };
    int tries, found = 0;

    for (tries = 0; !found && tries < 100; tries++) {
        glob_t threads;
        size_t i;

        if (tries > 0)
            nanosleep(&step, NULL);
        if (glob("/proc/self/task/*/comm", 0, NULL, &threads) != 0)
            continue;
        for (i = 0; i < threads.gl_pathc; i++) {
            char name[32] = "";
            FILE *f = fopen(threads.gl_pathv[i], "r");

            if (!f)
                continue;
            if (fgets(name, sizeof(name), f))
                name[strcspn(name, "\n")] = 0;
            fclose(f);
            found |= strcmp(name, wanted) == 0;
        }
        globfree(&threads);
    }
    return found;
}

#endif
