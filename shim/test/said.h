/*
 * What the library writes, for the tests that read it. The library writes
 * its lines to the standard error with APULSE_DIAG set, and reads that
 * variable once, at its first line.
 */
#ifndef SHIM_TEST_SAID_H
#define SHIM_TEST_SAID_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* What the library writes goes to a file from here to said_end(). */
static FILE *said_file;
static int said_stderr = -1;

static void
said_begin(void)
{
    fflush(stderr);
    said_file = tmpfile();
    said_stderr = dup(STDERR_FILENO);
    if (!said_file || said_stderr < 0 || dup2(fileno(said_file), STDERR_FILENO) < 0)
    {
        printf("no file for what the library writes\n");
        exit(2);
    }
}

/* Gives what was written, and writes it on to where it would have gone. */
static const char *
said_end(void)
{
    static char text[16384];
    size_t n;

    fflush(stderr);
    dup2(said_stderr, STDERR_FILENO);
    close(said_stderr);
    rewind(said_file);
    n = fread(text, 1, sizeof(text) - 1, said_file);
    text[n] = '\0';
    fclose(said_file);
    fputs(text, stderr);
    return text;
}

/* The lines of the text that hold the piece. */
static int
lines_with(const char *text, const char *piece)
{
    int n = 0;

    while ((text = strstr(text, piece)) != NULL)
    {
        const char *end = strchr(text, '\n');

        n++;
        if (!end)
            break;
        text = end + 1;
    }
    return n;
}

#endif
