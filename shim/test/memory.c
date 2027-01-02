/*
 * Memory that is not to be had. The library's sources are linked here with
 * their allocations led through this file, and a client plays a piece of
 * audio on ALSA's null device as Soloist plays one, again and again: each
 * time another one of the library's allocations fails, and then that one and
 * all that follow it. Each time has a process of its own.
 *
 * The client is a careful one: it looks at what it is given, and makes a
 * call again that came to nothing. The library may refuse it. It may not
 * crash or keep it waiting, and after one allocation that failed the audio
 * is played all the same.
 */
#include "../src/shim.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PIECE 32768
#define NEVER 1000000
/* What a client ends with: TAKEN, and 1 and 2 for the two pieces it heard. */
#define TAKEN 4
#define HEARD (TAKEN + 3)
#define NO_REASON 8 /* refused, and the context says that all is well */

static int fails_at = NEVER;
static int fails_on;
static int asked_for;

/* Whether the allocation that is made now fails. */
static int
fails(void)
{
    const int count = __atomic_fetch_add(&asked_for, 1, __ATOMIC_RELAXED);

    return count == fails_at || (fails_on && count > fails_at);
}

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *at, size_t size);
char *__real_strdup(const char *text);
int __real_snd_pcm_hw_params_malloc(snd_pcm_hw_params_t **at);
int __real_snd_pcm_sw_params_malloc(snd_pcm_sw_params_t **at);

void *__wrap_malloc(size_t size)
{
    return fails() ? NULL : __real_malloc(size);
}

void *__wrap_calloc(size_t count, size_t size)
{
    return fails() ? NULL : __real_calloc(count, size);
}

void *__wrap_realloc(void *at, size_t size)
{
    return fails() ? NULL : __real_realloc(at, size);
}

char *__wrap_strdup(const char *text)
{
    return fails() ? NULL : __real_strdup(text);
}

int __wrap_snd_pcm_hw_params_malloc(snd_pcm_hw_params_t **at)
{
    return fails() ? -ENOMEM : __real_snd_pcm_hw_params_malloc(at);
}

int __wrap_snd_pcm_sw_params_malloc(snd_pcm_sw_params_t **at)
{
    return fails() ? -ENOMEM : __real_snd_pcm_sw_params_malloc(at);
}

static void
sleep_ms(long ms)
{
    const struct timespec step = {ms / 1000, (ms % 1000) * 1000000};

    nanosleep(&step, NULL);
}

static unsigned underflows;

static void
underflow(pa_stream *stream, void *userdata)
{
    (void)stream;
    (void)userdata;
    underflows++;
}

static void
nothing(pa_stream *stream, void *userdata)
{
    (void)stream;
    (void)userdata;
}

static void
sink_input(pa_context *context, const pa_sink_input_info *info, int end, void *userdata)
{
    (void)context;
    (void)info;
    (void)end;
    (void)userdata;
}

static unsigned without_reason;

/* Plays or pauses, and does it again when the call came to nothing. */
static void
cork(pa_context *context, pa_stream *stream, int b)
{
    pa_operation *operation = NULL;
    int k;

    for (k = 0; !operation && k < 3; k++)
    {
        operation = pa_stream_cork(stream, b, NULL, NULL);
        without_reason += !operation && pa_context_errno(context) == PA_OK;
    }
    pa_operation_unref(operation);
}

/* Waits until what was written is played, and told to be, for so long. */
static int
played(pa_threaded_mainloop *loop, pa_stream *stream, int ms)
{
    const pa_timing_info *timing;
    int all = 0;

    for (; !all && ms > 0; ms -= 5)
    {
        pa_threaded_mainloop_unlock(loop);
        sleep_ms(5);
        pa_threaded_mainloop_lock(loop);
        timing = pa_stream_get_timing_info(stream);
        all = timing && timing->write_index > 0 && timing->read_index == timing->write_index && underflows > 0;
    }
    return all;
}

static int
session(pa_threaded_mainloop *loop, pa_context *context)
{
    static const pa_sample_spec spec = {PA_SAMPLE_FLOAT32LE, 44100, 2};
    static const float samples[PIECE / sizeof(float)];
    const int patience = fails_on ? 100 : 3000;
    pa_proplist *properties = pa_proplist_new();
    pa_stream *stream = NULL;
    pa_cvolume volume;
    int k, good = 0;

    pa_proplist_sets(properties, "media.role", "music");
    pa_proplist_sets(properties, "application.name", "memory");
    if (pa_context_connect(context, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0)
        return 0;
    pa_operation_unref(pa_context_subscribe(context, PA_SUBSCRIPTION_MASK_SINK_INPUT, NULL, NULL));
    for (k = 0; !stream && k < 3; k++)
        stream = pa_stream_new_with_proplist(context, "memory", &spec, NULL, properties);
    pa_proplist_free(properties);
    if (!stream)
        return pa_context_errno(context) == PA_OK ? NO_REASON : 0;
    pa_stream_set_underflow_callback(stream, underflow, NULL);
    pa_stream_set_started_callback(stream, nothing, NULL);
    if (pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL) == 0)
    {
        for (k = 0; k < 3; k++)
            pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE);
        cork(context, stream, 0);
        good = TAKEN + played(loop, stream, patience);
        pa_operation_unref(pa_stream_update_timing_info(stream, NULL, NULL));
        pa_cvolume_set(&volume, 2, PA_VOLUME_NORM / 2);
        pa_operation_unref(pa_context_set_sink_input_volume(context, pa_stream_get_index(stream), &volume, NULL, NULL));
        pa_operation_unref(pa_context_get_sink_input_info(context, pa_stream_get_index(stream), sink_input, NULL));
        cork(context, stream, 1);
        pa_operation_unref(pa_stream_flush(stream, NULL, NULL));
        pa_threaded_mainloop_unlock(loop);
        sleep_ms(30);
        pa_threaded_mainloop_lock(loop);
        underflows = 0;
        /* More than there is room for, so the library's buffer grows. */
        for (k = 0; k < 30; k++)
            pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE);
        cork(context, stream, 0);
        good += 2 * played(loop, stream, patience);
        if (without_reason)
            good = NO_REASON;
    }
    pa_context_disconnect(context);
    pa_stream_unref(stream);
    return good;
}

/* One client from its start to its end: HEARD when it heard both pieces, and 0
 * when the library refused it. */
static int
client(void)
{
    pa_threaded_mainloop *loop = pa_threaded_mainloop_new();
    pa_context *context;
    int good = 0;

    if (!loop)
        return 0;
    if (pa_threaded_mainloop_start(loop) == 0)
    {
        pa_threaded_mainloop_lock(loop);
        context = pa_context_new(pa_threaded_mainloop_get_api(loop), "memory");
        if (context)
        {
            good = session(loop, context);
            pa_context_unref(context);
        }
        pa_threaded_mainloop_unlock(loop);
        pa_threaded_mainloop_stop(loop);
    }
    pa_threaded_mainloop_free(loop);
    return good;
}

/* Waits until no other thread runs in this process. The library has one from
 * the moment it is loaded, for two seconds. A copy of the process has no
 * such thread, but it has every lock that thread held at that moment, and
 * nobody to let go of it: one of the address sanitizer's, for one. An
 * emulator can have a thread of its own, so the wait has an end. */
static void
alone(void)
{
    DIR *threads;
    int ms, count = 2;

    for (ms = 0; count > 1 && ms < 5000; ms += 10)
    {
        sleep_ms(10);
        threads = opendir("/proc/self/task");
        for (count = threads ? -2 : 1; threads && readdir(threads);)
            count++;
        if (threads)
            closedir(threads);
    }
}

/* The client's answer in a process of its own, or 100 and the signal that
 * ended it. 200 is for a client that was never short of memory. */
static int
client_apart(int at, int and_on)
{
    int status = 0;
    pid_t pid = fork();

    if (pid == 0)
    {
        alarm(30);
        fails_at = at;
        fails_on = and_on;
        status = client();
        exit(asked_for <= at ? 200 + status : status);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid)
        return 99;
    return WIFSIGNALED(status) ? 100 + WTERMSIG(status) : WEXITSTATUS(status);
}

int
main(void)
{
    unsigned failures = 0, refused = 0;
    int at, and_on, answer, last = 0;

    setenv("APULSE_PLAYBACK_DEVICE", "null", 1);
    unsetenv("APULSE_YIELD_PATH");
    alone();
    answer = client_apart(NEVER, 0);
    if (answer != 200 + HEARD)
    {
        fprintf(stderr, "FAIL with all the memory there is: the client ended with %d, not with %d\n", answer,
                200 + HEARD);
        return 1;
    }
    for (and_on = 0; and_on < 2; and_on++)
    {
        for (at = 0; at < 1000; at++)
        {
            answer = client_apart(at, and_on);
            if (answer >= 200)
                break;
            /* 0: the library has refused the client, and said so. */
            refused += answer == 0;
            if (answer > HEARD || (!and_on && answer != 0 && answer != HEARD))
            {
                failures++;
                fprintf(stderr, "FAIL allocation %d%s: the client ended with %d\n", at,
                        and_on ? " and all that follow" : "", answer);
            }
        }
        last = at;
        if (answer != 200 + HEARD)
        {
            failures++;
            fprintf(stderr, "FAIL after the last allocation: the client ended with %d\n", answer);
        }
    }
    printf("memory: %d allocations, each failed alone and with all that follow; %u clients refused, %u failures\n",
           last, refused, failures);
    return failures ? 1 : 0;
}
