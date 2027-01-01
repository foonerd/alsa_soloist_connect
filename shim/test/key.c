/*
 * What others can read of the API key once the library has been called: the
 * command line (`ps`) and the environment of the process, as the system
 * shows them in /proc.
 *
 *   shim_key_test
 *
 * The program starts itself once for each way of writing the key, calls the
 * library and hands back its own /proc files.
 *
 * The library learns from /proc/self/stat where the command line is. An
 * emulator that runs the program of another processor may leave that out, as
 * QEMU does; nothing can be tested there, and the exit status is 77.
 */
#include <pulse/pulseaudio.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define KEY "0123456789abcdef0123456789abcdef01234"
#define SHORT_KEY "0123456"
#define DECOY "nice-try-logsubmit"

static unsigned checks;
static unsigned failures;

static void
check(const char *name, int ok)
{
    checks++;
    if (ok)
        return;
    failures++;
    fprintf(stderr, "FAIL %s\n", name);
}

/* The file, with a bar where an argument ends; the zeros that fill up what
 * was overwritten are left out. */
static void
print_proc(const char *path)
{
    FILE *f = fopen(path, "r");
    int c;
    int last = 0;

    if (!f)
        exit(3);
    while ((c = fgetc(f)) != EOF) {
        if (c)
            putchar(c);
        else if (last)
            putchar('|');
        last = c;
    }
    putchar('\n');
    fclose(f);
}

/* Whether the system says where the command line is: fields 48 and 49. */
static int
says_where(void)
{
    FILE *f = fopen("/proc/self/stat", "r");
    char line[4096] = "";
    unsigned long start = 0;
    unsigned long end = 0;
    char *p;
    int field;

    if (!f)
        return 0;
    if (!fgets(line, sizeof(line), f))
        line[0] = 0;
    fclose(f);
    p = strrchr(line, ')');
    /* The space before field 3 is the one after the name in brackets. */
    for (field = 3; p && field <= 48; field++)
        p = strchr(p + 1, ' ');
    if (!p || sscanf(p, "%lu %lu", &start, &end) != 2)
        return 0;
    return start != 0 && end > start;
}

static int
shown(void)
{
    pa_threaded_mainloop *loop = pa_threaded_mainloop_new();
    const char *other = getenv("SOME_OTHER_KEY");

    print_proc("/proc/self/cmdline");
    print_proc("/proc/self/environ");
    printf("%s %s\n", getenv("API_KEY") ? "set" : "unset", other ? other : "gone");
    pa_threaded_mainloop_free(loop);
    return 0;
}

/* Runs this program with the arguments and returns what it printed. */
static void
run(char *const argv[], char *const envp[], char *out, size_t size)
{
    int fd[2];
    pid_t pid;
    size_t n = 0;
    ssize_t got;
    int status = 0;

    out[0] = 0;
    if (pipe(fd) != 0 || (pid = fork()) < 0) {
        fprintf(stderr, "no process for the test\n");
        exit(2);
    }
    if (pid == 0) {
        dup2(fd[1], STDOUT_FILENO);
        close(fd[0]);
        close(fd[1]);
        execve("/proc/self/exe", argv, envp);
        _exit(127);
    }
    close(fd[1]);
    while (n + 1 < size && (got = read(fd[0], out + n, size - 1 - n)) > 0)
        n += (size_t)got;
    out[n] = 0;
    close(fd[0]);
    waitpid(pid, &status, 0);
    check("the program ends as it should", WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int
main(int argc, char **argv)
{
    /* The arguments, and the command line that is shown after. */
    static const struct {
        const char *name;
        const char *args[6];
        const char *shown;
    } lines[] = {
        { "--api-key KEY", { "--api-key", KEY, "--ws", "1" }, "--api-key|" DECOY "|--ws|1|" },
        { "-k KEY", { "-k", KEY, "--ws", "1" }, "-k|" DECOY "|--ws|1|" },
        { "--api-key=KEY", { "--api-key=" KEY, "--ws", "1" }, "--api-key=" DECOY "|--ws|1|" },
        { "-kKEY", { "-k" KEY, "--ws", "1" }, "-k" DECOY "|--ws|1|" },
        { "a shortened option", { "--api", KEY, "--ws", "1" }, "--api|" DECOY "|--ws|1|" },
        { "a shortened option with =", { "--ap=" KEY, "--ws", "1" }, "--ap=" DECOY "|--ws|1|" },
        { "after another letter", { "-vk", KEY, "--ws", "1" }, "-vk|" DECOY "|--ws|1|" },
        { "joined, after other letters", { "-evk" KEY, "--ws", "1" }, "-evk" DECOY "|--ws|1|" },
        { "written twice", { "-k", KEY, "--api-key=" KEY, "-v" }, "-k|" DECOY "|--api-key=" DECOY "|-v|" },
        { "a key shorter than what replaces it", { "--api-key", SHORT_KEY, "-v" }, "--api-key|nice-tr|-v|" },
        { "the last argument, without a key", { "-v", "--api-key" }, "-v|--api-key|" },
        { "no key", { "-n", "Kitchen", "--ws", "1" }, "-n|Kitchen|--ws|1|" },
        { "the value of another option", { "-nkitchen", "--audio-device", "plughw:k", "-zk" }, "-nkitchen|--audio-device|plughw:k|-zk|" },
        { "a name like the option, before it", { "-n", "-k", "--api-key", KEY, "-v" }, "-n|-k|--api-key|" DECOY "|-v|" },
        { "the option twice, the key after it", { "--api-key", "-k", KEY, "-v" }, "--api-key|-k|" DECOY "|-v|" },
        { "a key that begins like the option", { "--api-key", "-k" KEY, "-v" }, "--api-key|-k" DECOY "|-v|" },
        { "a word of its own", { "api-key", "k", "-", "--" }, "api-key|k|-|--|" },
    };
    static char *const plain[] = { "SOME_OTHER_KEY=stays", NULL };
    static char *const with_key[] = { "A=1", "API_KEY=" KEY, "SOME_OTHER_KEY=stays", NULL };
    char *args[8];
    char out[4096];
    char want[512];
    size_t i, k;

    if (argc > 0 && strcmp(argv[0], "shown") == 0)
        return shown();
    if (!says_where()) {
        printf("key: skipped, this system does not say where the command line is\n");
        return 77;
    }

    for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        args[0] = "shown";
        for (k = 0; k < 6 && lines[i].args[k]; k++)
            args[k + 1] = (char *)lines[i].args[k];
        args[k + 1] = NULL;
        run(args, plain, out, sizeof(out));
        snprintf(want, sizeof(want), "shown|%s\n", lines[i].shown);
        check(lines[i].name, strncmp(out, want, strlen(want)) == 0);
    }

    args[0] = "shown";
    args[1] = "-v";
    args[2] = NULL;
    run(args, with_key, out, sizeof(out));
    check("the environment does not show the key", strstr(out, KEY) == NULL);
    check("the environment shows what is there instead", strstr(out, "A=1|API_KEY=" DECOY "|SOME_OTHER_KEY=stays|\n") != NULL);
    check("the program finds no key, and its other variables", strstr(out, "\nunset stays\n") != NULL);

    printf("key: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
