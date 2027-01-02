/*
 * The library's one wait, for a close that is on its way, is made through
 * the test: a test can let a close it holds go from inside that wait, so
 * that the order of the two does not hang on how fast the machine is.
 */
#include <time.h>

static int wait_step(const struct timespec *step, struct timespec *left);

#define nanosleep wait_step
#include "../src/stream.c"
#undef nanosleep

#include "said.h"
#include "timer_note.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <sched.h>
#include <stddef.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static snd_pcm_sframes_t pcm_delay;
static snd_pcm_sframes_t pcm_avail = 1024;
static snd_pcm_state_t pcm_state = SND_PCM_STATE_RUNNING;
static int delay_error;
/* The device has run dry and is not marked so yet. A device can read as
 * running until it is asked, as dmix does: the question says Broken pipe,
 * and the device is in XRUN from that call on, not before it. */
static int delay_finds_dry;
static unsigned delay_calls;
static unsigned avail_calls;
static unsigned prepare_calls;
static unsigned drop_calls;
static unsigned underflows;
static unsigned checks;
static unsigned failures;
static unsigned char pcm_token;
static unsigned writei_frames;
static unsigned writei_sound;
static size_t writei_frame_size;

/* So many of the calls that come next are interrupted. */
static int avail_interrupted;
static int writei_interrupted;
static int delay_interrupted;
static int prepare_interrupted;

int __wrap_snd_pcm_delay(snd_pcm_t *pcm, snd_pcm_sframes_t *delay)
{
    (void)pcm;
    if (delay_interrupted) {
        delay_interrupted--;
        return -EINTR;
    }
    delay_calls++;
    if (delay_finds_dry) {
        delay_finds_dry = 0;
        pcm_state = SND_PCM_STATE_XRUN;
        delay_error = -EPIPE;
    }
    *delay = pcm_delay;
    return delay_error;
}

snd_pcm_sframes_t
__wrap_snd_pcm_avail(snd_pcm_t *pcm)
{
    (void)pcm;
    __sync_fetch_and_add(&avail_calls, 1);
    if (avail_interrupted) {
        avail_interrupted--;
        return -EINTR;
    }
    return pcm_avail;
}

/* The device of these tests has no descriptor of its own to ask. */
int __wrap_snd_pcm_poll_descriptors_count(snd_pcm_t *pcm)
{
    (void)pcm;
    return 0;
}

/* The next answer of the device on its descriptors, where it is an error. */
static int poll_answer;

/*
 * A playback PCM may hand out a descriptor that polls for input: the
 * descriptor of dmix is a timer, and a tick on it is reported to the caller
 * as room to write.
 */
int __wrap_snd_pcm_poll_descriptors_revents(snd_pcm_t *pcm, struct pollfd *pfds,
                                            unsigned int nfds,
                                            unsigned short *revents)
{
    int answer = poll_answer;

    (void)pcm;
    (void)nfds;
    poll_answer = 0;
    if (answer)
        return answer;
    *revents = (unsigned short)pfds[0].revents;
    if (*revents & POLLIN)
        *revents = (unsigned short)((*revents & ~POLLIN) | POLLOUT);
    return 0;
}

snd_pcm_state_t
__wrap_snd_pcm_state(snd_pcm_t *pcm)
{
    (void)pcm;
    return pcm_state;
}

/* The room a device that ran dry has again once it is prepared; below zero
 * a prepare leaves what the device says of its room as the test set it. */
static snd_pcm_sframes_t avail_after_prepare = -1;
/* A prepare fails with the error the test sets. */
static int prepare_error;

int __wrap_snd_pcm_prepare(snd_pcm_t *pcm)
{
    (void)pcm;
    if (prepare_interrupted) {
        prepare_interrupted--;
        return -EINTR;
    }
    prepare_calls++;
    if (prepare_error)
        return prepare_error;
    pcm_state = SND_PCM_STATE_PREPARED;
    pcm_delay = 0;
    delay_error = 0;
    if (avail_after_prepare >= 0)
        pcm_avail = avail_after_prepare;
    return 0;
}

snd_pcm_sframes_t
__wrap_snd_pcm_writei(snd_pcm_t *pcm, const void *buffer,
                      snd_pcm_uframes_t frames)
{
    const unsigned char *bytes = buffer;
    size_t k;

    (void)pcm;
    if (writei_interrupted) {
        writei_interrupted--;
        return -EINTR;
    }
    /* What the device is given: how much, and whether any of it is sound. */
    __sync_fetch_and_add(&writei_frames, (unsigned)frames);
    for (k = 0; k < (size_t)frames * writei_frame_size; k++)
        if (bytes[k])
        {
            __sync_fetch_and_add(&writei_sound, 1);
            break;
        }
    return (snd_pcm_sframes_t)frames;
}

int __wrap_snd_pcm_nonblock(snd_pcm_t *pcm, int nonblock)
{
    (void)pcm;
    (void)nonblock;
    return 0;
}

/*
 * The lookup before an open: no configuration is read for the stand-in
 * device, and it is found, as the open that follows finds it. What is given
 * back is the library's to delete.
 */
static unsigned config_updates;
static unsigned config_held;
static unsigned config_let_go;
static unsigned searches;
static unsigned searches_on_held;
static int search_error;
static snd_config_t *held_tree;

int __wrap_snd_config_update(void)
{
    config_updates++;
    return 0;
}

/*
 * The two calls by which alsa-lib 1.1.2 and later hand the configuration
 * out held. The library asks for them weakly. Built with SHIM_TEST_OLD_ALSA
 * this program has no stand-in for them, and the request stays empty, as it
 * does with an older alsa-lib.
 */
#ifndef SHIM_TEST_OLD_ALSA
static int held_error;

int __wrap_snd_config_update_ref(snd_config_t **top)
{
    if (held_error)
        return held_error;
    if (!held_tree && snd_config_top(&held_tree) < 0)
        return -ENOMEM;
    config_held++;
    *top = held_tree;
    return 0;
}

void __wrap_snd_config_unref(snd_config_t *top)
{
    if (top == held_tree)
        config_let_go++;
}
#endif

int __wrap_snd_config_search_definition(snd_config_t *config, const char *base,
                                        const char *name, snd_config_t **result)
{
    (void)base;
    (void)name;
    searches++;
    if (held_tree && config == held_tree && config_held == config_let_go + 1)
        searches_on_held++;
    if (search_error)
        return search_error;
    return snd_config_top(result);
}

int __wrap_snd_pcm_drop(snd_pcm_t *pcm)
{
    (void)pcm;
    __sync_fetch_and_add(&drop_calls, 1);
    return 0;
}

static unsigned close_calls;
/* A close does not return for as long as the test holds it. */
static int close_held;
/* The library's next wait for a close lets the held close go, and sees it
 * back before it returns. */
static int close_let_go_in_wait;

int __wrap_snd_pcm_close(snd_pcm_t *pcm)
{
    (void)pcm;
    while (__sync_fetch_and_add(&close_held, 0))
        sched_yield();
    __sync_fetch_and_add(&close_calls, 1);
    return 0;
}

/* Each wait is cut short at once, as a signal cuts a sleep short. */
static int wait_cut_short;

static int
wait_step(const struct timespec *step, struct timespec *left)
{
    if (wait_cut_short)
    {
        errno = EINTR;
        return -1;
    }
    if (!close_let_go_in_wait)
        return nanosleep(step, left);
    close_let_go_in_wait = 0;
    __sync_fetch_and_sub(&close_held, 1);
    while (__sync_fetch_and_add(&pcm_closes_in_flight, 0))
        sched_yield();
    return 0;
}

/* No device is opened here: each try is counted and fails as the test says. */
static unsigned open_calls;
static int open_error = -ENOENT;

int __wrap_snd_pcm_open(snd_pcm_t **pcm, const char *name, snd_pcm_stream_t stream,
                        int mode)
{
    (void)name;
    (void)stream;
    (void)mode;
    open_calls++;
    *pcm = NULL;
    return open_error;
}

static void
check(const char *name, int64_t actual, int64_t expected)
{
    checks++;
    if (actual == expected)
        return;
    if (failures++ < 12)
        fprintf(stderr, "FAIL %s: got %" PRId64 ", expected %" PRId64 "\n",
                name, actual, expected);
}

static pa_stream *
new_stream(pa_context *context, pa_sample_format_t format, unsigned rate,
           unsigned channels)
{
    pa_sample_spec spec = {format, rate, (uint8_t)channels};
    pa_stream *stream = pa_stream_new(context, "timing", &spec, NULL);

    stream->state = PA_STREAM_READY;
    stream->pcm = (snd_pcm_t *)&pcm_token;
    stream->paused = 0;
    stream_clock_start(stream);
    pcm_delay = 0;
    delay_error = 0;
    delay_finds_dry = 0;
    pcm_avail = 1024;
    pcm_state = SND_PCM_STATE_RUNNING;
    return stream;
}

/*
 * The stand-in device is given the one descriptor fd, polled for input as
 * the descriptor of dmix is, and the stream waits on it as on a device it
 * has opened.
 */
static void
device_descriptor(pa_context *context, pa_stream *stream, int fd)
{
    const struct pollfd asks = {fd, POLLIN, 0};

    stream->ioe = shim_io_new_pcm(context->api, stream->pcm, &asks, 1,
                                  PA_IO_EVENT_INPUT, io_cb, stream);
    stream->ioe_events = PA_IO_EVENT_INPUT;
    stream->out_enabled = 1;
}

/* The stand-in device has no clock. Here it has had the time to play all it
 * was given, as a card has that ran empty. */
static void
device_has_played(pa_stream *stream)
{
    stream->given = 1;
    stream->given_at = 0;
}

static void
free_stream(pa_stream *stream)
{
    stream->pcm = NULL;
    pa_stream_unref(stream);
    while (__sync_fetch_and_add(&pcm_closes_in_flight, 0))
        sched_yield();
}

static void
completion_cases(pa_context *context)
{
    static const pa_sample_format_t formats[] = {
        PA_SAMPLE_S16LE, PA_SAMPLE_S16BE, PA_SAMPLE_FLOAT32LE,
        PA_SAMPLE_FLOAT32BE, PA_SAMPLE_S32LE, PA_SAMPLE_S24_32LE};
    static const unsigned rates[] = {8000, 22050, 44100, 48000, 88200, 96000, 192000};
    static const unsigned channels[] = {1, 2, 6};
    size_t format_index, rate_index, channel_index;
    unsigned frame;

    for (format_index = 0; format_index < sizeof(formats) / sizeof(formats[0]); format_index++)
        for (rate_index = 0; rate_index < sizeof(rates) / sizeof(rates[0]); rate_index++)
            for (channel_index = 0; channel_index < sizeof(channels) / sizeof(channels[0]); channel_index++)
            {
                pa_stream *stream = new_stream(context, formats[format_index],
                                               rates[rate_index], channels[channel_index]);
                size_t frame_size = shim_frame_size(&stream->ss);

                for (frame = 1; frame <= 1000; frame++)
                {
                    stream->timing.write_index = (int64_t)frame * (int64_t)frame_size;
                    shim_stream_update_timing(stream);
                    check("fully played frame", stream->timing.read_index,
                          stream->timing.write_index);
                }
                free_stream(stream);
            }
}

static void
underflow(pa_stream *stream, void *userdata)
{
    (void)stream;
    (void)userdata;
    underflows++;
}

static void
run_operation(pa_stream *stream, void (*run)(pa_operation *), uint32_t value)
{
    pa_operation *operation = shim_op_new(stream->c, run);

    operation->s = stream;
    operation->idx = value;
    run(operation);
}

/*
 * The client asks about a device that does not say what it holds. One that
 * has run dry holds nothing. One that is gone, or suspended, holds what it
 * held when it last said and has not played it: the position it last told
 * stands, for the question and for a pause or a hand-over that comes after
 * it. Of any other device that does not say nothing is known, and it is
 * taken to hold nothing, as before: it may be one that plays and cannot
 * say, and its position would stand for as long as it played.
 */
static void
silent_device_asked(pa_context *context)
{
    static const struct {
        const char *name;
        snd_pcm_state_t state;
        int error;
    } gone[] = {
        {"gone", SND_PCM_STATE_DISCONNECTED, -ENODEV},
        {"gone, with the error of a hardware card", SND_PCM_STATE_DISCONNECTED, -EBADFD},
        {"suspended", SND_PCM_STATE_SUSPENDED, -ESTRPIPE},
    };
    const int64_t second = 48000 * 8;
    pa_stream *stream;
    char what[128];
    unsigned k;

    for (k = 0; k < sizeof(gone) / sizeof(gone[0]); k++) {
        /* Asked, and asked again once a device says what it holds. */
        stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
        stream->timing.write_index = second;
        pcm_delay = 24000;
        shim_stream_update_timing(stream);
        pcm_state = gone[k].state;
        delay_error = gone[k].error;
        shim_stream_update_timing(stream);
        snprintf(what, sizeof(what), "asked, %s: the position it last told stands", gone[k].name);
        check(what, stream->timing.read_index, second / 2);
        pcm_state = SND_PCM_STATE_RUNNING;
        delay_error = 0;
        pcm_delay = 0;
        shim_stream_update_timing(stream);
        snprintf(what, sizeof(what), "asked, %s: the count goes on when the device says again", gone[k].name);
        check(what, stream->timing.read_index, second);
        free_stream(stream);

        /* Paused after that question. */
        stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
        stream->timing.write_index = second;
        pcm_delay = 24000;
        shim_stream_update_timing(stream);
        pcm_state = gone[k].state;
        delay_error = gone[k].error;
        shim_stream_update_timing(stream);
        run_operation(stream, cork_run, 1);
        shim_stream_update_timing(stream);
        snprintf(what, sizeof(what), "asked, %s, then paused: the pause holds the position it last told", gone[k].name);
        check(what, stream->timing.read_index, second / 2);
        free_stream(stream);

        /* Handed over after that question. */
        stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
        stream->timing.write_index = second;
        pcm_delay = 24000;
        shim_stream_update_timing(stream);
        pcm_state = gone[k].state;
        delay_error = gone[k].error;
        shim_stream_update_timing(stream);
        setenv("APULSE_YIELD_PATH", "/dev/null", 1);
        shim_stream_maybe_yield(stream);
        snprintf(what, sizeof(what), "asked, %s, then handed over: the position it last told is held", gone[k].name);
        check(what, stream->timing.read_index, second / 2);
        setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
        free_stream(stream);
    }

    /* The device ran dry and the client's question is the one that finds
     * it: it holds nothing. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    delay_finds_dry = 1;
    shim_stream_update_timing(stream);
    check("asked, found dry by the question: all the device was given is played", stream->timing.read_index, second);
    free_stream(stream);

    /* A device that runs and does not say. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    delay_error = -EIO;
    shim_stream_update_timing(stream);
    check("asked, a running device that does not say: it is taken to hold nothing", stream->timing.read_index, second);
    free_stream(stream);
}

static void
lifecycle_cases(pa_context *context)
{
    pa_stream *stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    const int64_t second = 48000 * 8;
    float samples[16] = {0};
    unsigned calls;

    stream->timing.write_index = second;
    pcm_delay = 480;
    check("ring write", ring_write(stream->rb, samples, sizeof(samples)), sizeof(samples));
    shim_stream_update_timing(stream);
    check("ring and ALSA queued", stream->timing.read_index, second - 480 * 8 - sizeof(samples));
    pcm_delay = 960;
    shim_stream_update_timing(stream);
    check("delay growth is monotonic", stream->timing.read_index, second - 480 * 8 - sizeof(samples));
    ring_drop(stream->rb, sizeof(samples));
    pcm_delay = 0;
    shim_stream_update_timing(stream);
    check("drained", stream->timing.read_index, second);
    pa_stream_set_underflow_callback(stream, underflow, NULL);
    shim_stream_update_timing(stream);
    check("no new underflow callback", underflows, 0);

    run_operation(stream, cork_run, 1);
    calls = delay_calls;
    stream->timing.write_index += second;
    shim_stream_update_timing(stream);
    check("cork freezes position", stream->timing.read_index, second);
    check("cork does not sample delay", delay_calls, calls);
    run_operation(stream, cork_run, 0);
    shim_stream_update_timing(stream);
    check("uncork resumes", stream->timing.read_index, 2 * second);

    check("ring write before flush", ring_write(stream->rb, samples, sizeof(samples)), sizeof(samples));
    calls = prepare_calls;
    run_operation(stream, flush_run, 0);
    check("flush clears ring", ring_readable(stream->rb), 0);
    check("flush clears write index", stream->timing.write_index, 0);
    check("flush clears read index", stream->timing.read_index, 0);
    check("healthy flush does not prepare", prepare_calls, calls);
    check("healthy flush does not drop", drop_calls, 0);
    stream->timing.write_index = second;
    shim_stream_update_timing(stream);
    check("flush clock remains frozen", stream->timing.read_index, 0);
    stream_clock_start(stream);
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    check("new epoch subtracts remaining ALSA delay", stream->timing.read_index, second / 2);

    calls = prepare_calls;
    check("xrun prepares", stream_prepare(stream), 0);
    check("one prepare", prepare_calls, calls + 1);
    pcm_delay = 0;
    shim_stream_update_timing(stream);
    check("xrun holds position", stream->timing.read_index, second / 2);
    stream_clock_start(stream);
    shim_stream_update_timing(stream);
    check("recovery advances", stream->timing.read_index, second);

    pcm_delay = -1;
    shim_stream_update_timing(stream);
    check("negative delay does not exceed writes", stream->timing.read_index, second);
    delay_error = -EIO;
    shim_stream_update_timing(stream);
    check("delay error preserves existing policy", stream->timing.read_index, second);
    delay_error = 0;
    pcm_delay = 0;

    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    check("yield releases PCM", stream->pcm != NULL, 0);
    check("yield holds write position", stream->timing.write_index, second);
    check("yield holds read position", stream->timing.read_index, second);
    check("yield clock is stopped", stream->clock_running, 0);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    stream->pcm = (snd_pcm_t *)&pcm_token;
    stream_clock_start(stream);
    shim_stream_update_timing(stream);
    check("reclaim keeps held position", stream->timing.read_index, second);
    free_stream(stream);

    /* The position held at a hand-over is where playback stopped, and not
     * where the client last asked: the device played on after the client's
     * last question, and it is read once more before it goes. Here the
     * library's own look finds the file. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    check("hand-over: the client is told half a second", stream->timing.read_index, second / 2);
    pcm_delay = 12000;
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_maybe_yield(stream);
    check("hand-over: the device is given up", stream->pcm != NULL, 0);
    check("hand-over: the read position is where playback stopped", stream->timing.read_index, second * 3 / 4);
    check("hand-over: the write position is brought back to it", stream->timing.write_index, second * 3 / 4);
    shim_stream_update_timing(stream);
    check("hand-over: the client is told where playback stopped", stream->timing.read_index, second * 3 / 4);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    free_stream(stream);

    /* The client's own question finds the file. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    pcm_delay = 12000;
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    check("hand-over at a question: the device is given up", stream->pcm != NULL, 0);
    check("hand-over at a question: the client is told where playback stopped", stream->timing.read_index, second * 3 / 4);
    check("hand-over at a question: the write position is brought back to it", stream->timing.write_index, second * 3 / 4);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    free_stream(stream);

    /* The client never asked while the stream played. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_maybe_yield(stream);
    check("hand-over, never asked: the position is where playback stopped", stream->timing.read_index, second / 2);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    free_stream(stream);

    /* The device ran dry and has not been prepared yet: it holds nothing,
     * and all it was given is played. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    pcm_state = SND_PCM_STATE_XRUN;
    delay_error = -EPIPE;
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_maybe_yield(stream);
    check("hand-over, run dry: all the device was given is played", stream->timing.read_index, second);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    free_stream(stream);

    /* The device ran dry and nothing has asked it since: it still reads as
     * running, and the question of the hand-over is the one that finds it
     * dry. It holds nothing, and all it was given is played. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    delay_finds_dry = 1;
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_maybe_yield(stream);
    check("hand-over, found dry by its question: the device said so when it was asked", pcm_state, SND_PCM_STATE_XRUN);
    check("hand-over, found dry by its question: all the device was given is played", stream->timing.read_index, second);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    free_stream(stream);

    /* A device that does not say what it holds, and has not run dry, is not
     * read: a device that died and is not found dead yet would have all it
     * was given counted as played. The position it last told stands. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    pcm_state = SND_PCM_STATE_DISCONNECTED;
    delay_error = -ENODEV;
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_maybe_yield(stream);
    check("hand-over, a device that does not say: the device is given up", stream->pcm != NULL, 0);
    check("hand-over, a device that does not say: the position it last told stands", stream->timing.read_index, second / 2);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    free_stream(stream);

    /* A paused stream is held where the pause left it. What its device
     * holds by then is the silence it was fed, and it is not asked. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    run_operation(stream, cork_run, 1);
    pcm_delay = 12000;
    calls = delay_calls;
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_maybe_yield(stream);
    check("hand-over, paused: the device is given up", stream->pcm != NULL, 0);
    check("hand-over, paused: the position is where the pause left it", stream->timing.read_index, second / 2);
    check("hand-over, paused: the device is not asked", delay_calls, calls);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    free_stream(stream);

    /* The position a paused stream is told is where the stream stood when
     * it was paused, and not where the client last asked: the device played
     * on after the client's last question, and it is read once more before
     * the clock stops. While the stream is paused the device is fed silence
     * and is not asked, and the position stands. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    check("pause: the client is told half a second", stream->timing.read_index, second / 2);
    pcm_delay = 12000;
    calls = delay_calls;
    run_operation(stream, cork_run, 1);
    check("pause: the device is asked, once", delay_calls - calls, 1);
    calls = delay_calls;
    shim_stream_update_timing(stream);
    check("pause: the client is told where the stream stood at the pause", stream->timing.read_index, second * 3 / 4);
    pcm_delay = 6000;
    shim_stream_update_timing(stream);
    check("pause: the position stands while the stream is paused", stream->timing.read_index, second * 3 / 4);
    check("pause: the write position is as it was", stream->timing.write_index, second);
    check("pause: a paused stream's device is not asked", delay_calls, calls);
    /* Paused once more, as Soloist repeats its calls: nothing is read. */
    run_operation(stream, cork_run, 1);
    shim_stream_update_timing(stream);
    check("paused again: the device is not asked", delay_calls, calls);
    check("paused again: the position stands", stream->timing.read_index, second * 3 / 4);
    /* Told to play, the count goes on from what the device says. */
    pcm_delay = 0;
    run_operation(stream, cork_run, 0);
    shim_stream_update_timing(stream);
    check("pause, told to play: the count goes on", stream->timing.read_index, second);
    free_stream(stream);

    /* The client never asked while the stream played. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    run_operation(stream, cork_run, 1);
    shim_stream_update_timing(stream);
    check("pause, never asked: the position is where the stream stood at the pause", stream->timing.read_index, second / 2);
    free_stream(stream);

    /* The device ran dry before the pause and has not been prepared yet:
     * it holds nothing, and all it was given is played. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    pcm_state = SND_PCM_STATE_XRUN;
    delay_error = -EPIPE;
    run_operation(stream, cork_run, 1);
    shim_stream_update_timing(stream);
    check("pause, run dry: all the device was given is played", stream->timing.read_index, second);
    free_stream(stream);

    /* The device ran dry and nothing has asked it since: it still reads as
     * running, and the question of the pause is the one that finds it dry. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    delay_finds_dry = 1;
    run_operation(stream, cork_run, 1);
    check("pause, found dry by its question: the device said so when it was asked", pcm_state, SND_PCM_STATE_XRUN);
    shim_stream_update_timing(stream);
    check("pause, found dry by its question: all the device was given is played", stream->timing.read_index, second);
    free_stream(stream);

    /* A device that does not say what it holds, and has not run dry, is not
     * read at a pause either: the position it last told stands. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    pcm_state = SND_PCM_STATE_DISCONNECTED;
    delay_error = -ENODEV;
    run_operation(stream, cork_run, 1);
    shim_stream_update_timing(stream);
    check("pause, a device that does not say: the position it last told stands", stream->timing.read_index, second / 2);
    free_stream(stream);

    /* A stream without a device is paused: there is nothing to ask. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    stream->timing.write_index = second;
    pcm_delay = 24000;
    shim_stream_update_timing(stream);
    stream->pcm = NULL;
    calls = delay_calls;
    run_operation(stream, cork_run, 1);
    shim_stream_update_timing(stream);
    check("pause, no device: nothing is asked", delay_calls, calls);
    check("pause, no device: the position it last told stands", stream->timing.read_index, second / 2);
    stream->pcm = (snd_pcm_t *)&pcm_token;
    free_stream(stream);

    silent_device_asked(context);
}

static void
precision_cases(pa_context *context)
{
    static const unsigned rates[] = {44100, 48000, 96000};
    static const pa_sample_format_t formats[] = {PA_SAMPLE_FLOAT32LE, PA_SAMPLE_S16LE};
    size_t rate_index, format_index;

    for (rate_index = 0; rate_index < sizeof(rates) / sizeof(rates[0]); rate_index++)
        for (format_index = 0; format_index < sizeof(formats) / sizeof(formats[0]); format_index++)
        {
            pa_stream *stream = new_stream(context, formats[format_index], rates[rate_index], 2);
            size_t frame_size = shim_frame_size(&stream->ss);
            int64_t end = ((int64_t)rates[rate_index] * 251 + 1) * (int64_t)frame_size;
            int64_t held;
            char samples[64] = {0};
            unsigned calls;

            stream->timing.write_index = end;
            pcm_delay = 1;
            pcm_state = SND_PCM_STATE_PREPARED;
            shim_stream_update_timing(stream);
            check("PREPARED with positive delay is not drained", stream->timing.read_index, end - (int64_t)frame_size);
            pcm_delay = 0;
            shim_stream_update_timing(stream);
            check("nonintegral time reaches exact end", stream->timing.read_index, end);
            run_operation(stream, cork_run, 1);
            stream->timing.write_index += (int64_t)frame_size;
            shim_stream_update_timing(stream);
            check("cork retains exact final frame", stream->timing.read_index, end);
            run_operation(stream, cork_run, 0);
            shim_stream_update_timing(stream);
            check("uncork advances one frame", stream->timing.read_index, end + (int64_t)frame_size);

            run_operation(stream, flush_run, 0);
            check("precision flush resets clock", stream_played_bytes(stream), 0);
            stream->timing.write_index = end;
            check("precision ring write", ring_write(stream->rb, samples, sizeof(samples)), sizeof(samples));
            stream_clock_start(stream);
            pcm_delay = 7;
            shim_stream_update_timing(stream);
            held = end - 7 * (int64_t)frame_size - sizeof(samples);
            check("precision queued position", stream->timing.read_index, held);
            setenv("APULSE_YIELD_PATH", "/dev/null", 1);
            shim_stream_update_timing(stream);
            check("yield does not count discarded ring", stream->timing.read_index, held);
            check("yield rebases writes to exact played bytes", stream->timing.write_index, held);
            check("yield discards ring", ring_readable(stream->rb), 0);
            setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
            while (__sync_fetch_and_add(&pcm_closes_in_flight, 0))
                sched_yield();
            stream->pcm = (snd_pcm_t *)&pcm_token;
            pcm_delay = 0;
            run_operation(stream, cork_run, 0);
            pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE);
            shim_stream_update_timing(stream);
            check("reclaim does not play newly queued bytes", stream->timing.read_index, held);
            ring_drop(stream->rb, sizeof(samples));
            shim_stream_update_timing(stream);
            check("reclaim completes new writes exactly", stream->timing.read_index, held + sizeof(samples));

            run_operation(stream, flush_run, 0);
            stream->timing.write_index = ((INT64_C(1) << 32) / (int64_t)frame_size + 1) * (int64_t)frame_size;
            stream_clock_start(stream);
            shim_stream_update_timing(stream);
            check("position beyond 4 GiB", stream->timing.read_index, stream->timing.write_index);
            stream_clock_freeze(stream);
            stream_clock_hold(stream);
            check("held position beyond 4 GiB", stream->timing.read_index, stream->timing.write_index);
            check("hold retains 64-bit position", stream->timing.read_index > UINT32_MAX, 1);

            run_operation(stream, flush_run, 0);
            stream->timing.write_index = (int64_t)frame_size;
            stream_clock_start(stream);
            pcm_delay = 100;
            shim_stream_update_timing(stream);
            check("delay exceeding writes clamps to zero", stream->timing.read_index, 0);
            pcm_delay = 0;
            check("new epoch ring write", ring_write(stream->rb, samples, sizeof(samples)), sizeof(samples));
            calls = delay_calls;
            stream_clock_freeze(stream);
            shim_stream_update_timing(stream);
            check("frozen clock does not consume queued audio", stream->timing.read_index, 0);
            check("frozen clock does not query ALSA", delay_calls, calls);
            stream->alsa_fmt = client_format(stream->ss.format);
            stream->alsa_fs = shim_alsa_frame_size(stream->alsa_fmt, stream->ss.channels);
            stream->io_buf_bytes = sizeof(samples);
            stream->io_buf = calloc(1, sizeof(samples));
            stream->period = 8;
            pcm_avail = 8;
            pcm_state = SND_PCM_STATE_RUNNING;
            while (ring_readable(stream->rb))
                io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
            shim_stream_update_timing(stream);
            check("successful write restarts frozen clock", stream->clock_running, 1);
            check("new epoch stays bounded by writes", stream->timing.read_index, stream->timing.write_index);
            pa_stream_set_underflow_callback(stream, underflow, NULL);
            calls = underflows;
            pcm_avail = -EIO;
            check("dead prepare fails", stream_prepare(stream), -1);
            check("dead prepare preserves underflow callback", underflows, calls + 1);
            check("dead prepare marks unsafe handle", stream->drop_unsafe, 1);
            check("disconnect succeeds", pa_stream_disconnect(stream), 0);
            check("disconnect clears indices", stream->timing.read_index + stream->timing.write_index, 0);
            check("disconnect terminates", pa_stream_get_state(stream), PA_STREAM_TERMINATED);
            free_stream(stream);
        }
}

static void
drain_cases(pa_context *context)
{
    static const unsigned rates[] = {44100, 48000, 96000};
    static const pa_sample_format_t formats[] = {PA_SAMPLE_FLOAT32LE, PA_SAMPLE_S16LE};
    size_t rate_index, format_index;
    unsigned scenario;

    for (rate_index = 0; rate_index < sizeof(rates) / sizeof(rates[0]); rate_index++)
        for (format_index = 0; format_index < sizeof(formats) / sizeof(formats[0]); format_index++)
            for (scenario = 0; scenario < 7; scenario++)
            {
                pa_stream *stream = new_stream(context, formats[format_index], rates[rate_index], 2);
                size_t frame_size = shim_frame_size(&stream->ss);
                char samples[64] = {0};
                int64_t end = ((int64_t)rates[rate_index] + 1) * (int64_t)frame_size;
                int64_t expected;

                stream->timing.write_index = end;
                if (scenario == 1)
                    check("queued recovery setup", ring_write(stream->rb, samples, sizeof(samples)), sizeof(samples));
                pcm_delay = 1;
                shim_stream_update_timing(stream);
                expected = stream->timing.read_index;
                /* Paused while the device still holds a frame: the pause
                 * leaves the position there, and the device runs dry
                 * under the pause. */
                if (scenario == 6)
                    run_operation(stream, cork_run, 1);
                pcm_state = SND_PCM_STATE_XRUN;
                delay_error = -EPIPE;
                if (scenario == 0)
                    expected = end;
                else if (scenario == 1)
                    expected = end - sizeof(samples);
                else if (scenario == 2)
                {
                    /* The device ran dry and the stream is paused after
                     * that: the pause finds all the device was given
                     * played, as the recovery of a stream that plays
                     * does, whichever of the two comes first. */
                    run_operation(stream, cork_run, 1);
                    shim_stream_update_timing(stream);
                    check("a pause on a device that ran dry finds all of it played", stream->timing.read_index, end);
                    expected = end;
                }
                else if (scenario == 3)
                    pcm_state = SND_PCM_STATE_RUNNING;
                else if (scenario == 4)
                {
                    run_operation(stream, flush_run, 0);
                    stream->timing.write_index = end;
                    pcm_state = SND_PCM_STATE_XRUN;
                    expected = 0;
                }
                else if (scenario == 5)
                {
                    pcm_state = SND_PCM_STATE_XRUN;
                    delay_error = 0;
                    pcm_delay = 1;
                }

                check("recovery succeeds", stream_prepare(stream), 0);
                check("recovery produces PREPARED", pcm_state, SND_PCM_STATE_PREPARED);
                check("recovery freezes clock", stream->clock_running, 0);
                shim_stream_update_timing(stream);
                check(scenario == 0 ? "drained PREPARED reaches exact end" : scenario == 1 ? "recovery credits only submitted audio"
                                                                         : scenario == 2   ? "paused recovery does not advance"
                                                                         : scenario == 3   ? "non-XRUN recovery does not invent completion"
                                                                         : scenario == 4   ? "post-flush recovery does not credit new writes"
                                                                         : scenario == 5   ? "positive delay is not credited as drained"
                                                                                           : "recovery under a pause does not advance",
                      stream->timing.read_index, expected);
                check("recovery preserves ring", ring_readable(stream->rb), scenario == 1 ? sizeof(samples) : 0);
                shim_stream_update_timing(stream);
                check("repeated timing stays stable", stream->timing.read_index, expected);
                free_stream(stream);
            }
}

/*
 * Fire the armed underflow check as the mainloop would at its time: the
 * callback frees the event and decides.
 */
static void
fire_underflow_check(pa_stream *stream)
{
    pa_time_event *event = stream->underflow_ev;

    if (!event) {
        check("an underflow check is armed", 0, 1);
        return;
    }
    underflow_check(stream->c->api, event, &event->when, stream);
}

static void
dryspell_cases(pa_context *context)
{
    pa_stream *stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    const int64_t second = 48000 * 8;
    float samples[16] = {0};
    unsigned before;

    pa_stream_set_underflow_callback(stream, underflow, NULL);
    before = underflows;

    /* A dry ring on a running device waits for what the device still holds, plus the margin. */
    stream->timing.write_index = second;
    stream->configured_sink_usec = 80000;
    pcm_delay = 480;
    stream_arm_underflow(stream);
    check("dry ring arms a check", stream->underflow_ev != NULL, 1);
    check("the wait is the delay plus the margin", stream->dry_wait_ms, 10 + SHIM_UNDERFLOW_MARGIN_MS);
    check("the delay at the dry moment is remembered", stream->dry_last_delay, 480);
    check("arming sends nothing", underflows, before);
    stream_arm_underflow(stream);
    check("a second arm does not double the check", stream->underflow_ev != NULL, 1);

    /* The scheduled fire: still running, delay smaller than last time, so consuming: wait again. */
    stream->dry_since -= 30;
    pcm_delay = 240;
    fire_underflow_check(stream);
    check("running device consuming is not dry", underflows, before);
    check("the check waits again", stream->underflow_ev != NULL, 1);
    check("the wait is the remaining delay plus the margin", stream->dry_wait_ms, 5 + SHIM_UNDERFLOW_MARGIN_MS);
    check("the smaller delay is remembered", stream->dry_last_delay, 240);

    /* A delay that rose by a frame is a pointer estimate stepping back on a playing card: wait again. */
    stream->dry_since -= 25;
    pcm_delay = 241;
    fire_underflow_check(stream);
    check("running device with a risen delay is still playing", underflows, before);
    check("the risen figure is remembered", stream->dry_last_delay, 241);
    check("the check waits again after a rise", stream->underflow_ev != NULL, 1);

    /* The next scheduled fire: the delay is exactly where it was, so the figure is stuck: dry. */
    stream->dry_since -= 25;
    fire_underflow_check(stream);
    check("running device with an unmoved delay is dry", underflows, before + 1);
    check("underflow is marked sent", stream->underflow_sent, 1);
    check("no check remains armed", stream->underflow_ev != NULL, 0);
    stream_arm_underflow(stream);
    check("one per dry spell: no re-arm after sending", stream->underflow_ev != NULL, 0);

    /* The next write that queues data ends the dry spell. */
    check("write queues", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    check("write resets the sent mark", stream->underflow_sent, 0);
    check("write leaves no stale check", stream->underflow_ev != NULL, 0);
    ring_drop(stream->rb, sizeof(samples));
    stream->timing.write_index = second;

    /* The device stopped at the check: dry. */
    pcm_delay = 480;
    stream_arm_underflow(stream);
    pcm_state = SND_PCM_STATE_PREPARED;
    pcm_delay = 0;
    fire_underflow_check(stream);
    check("stopped device reports underflow", underflows, before + 2);
    shim_stream_update_timing(stream);
    check("drained position with the device stopped", stream->timing.read_index, second);
    stream->underflow_sent = 0;
    pcm_state = SND_PCM_STATE_RUNNING;

    /* Zero delay is the device saying it is empty: the margin alone, and dry at the check. */
    pcm_delay = 0;
    stream_arm_underflow(stream);
    check("zero delay waits the margin only", stream->dry_wait_ms, SHIM_UNDERFLOW_MARGIN_MS);
    fire_underflow_check(stream);
    check("running device reporting empty is dry", underflows, before + 3);
    stream->underflow_sent = 0;

    /* A failed query at the dry moment waits the whole buffer; failing again at the check is dry. */
    pcm_delay = 1;
    delay_error = -EPIPE;
    stream_arm_underflow(stream);
    check("failed query waits the buffer plus the margin", stream->dry_wait_ms, 80 + SHIM_UNDERFLOW_MARGIN_MS);
    check("a failed query remembers no delay", stream->dry_last_delay, -1);
    fire_underflow_check(stream);
    check("running device with a failing delay is dry", underflows, before + 4);
    delay_error = 0;
    stream->underflow_sent = 0;

    /* The cap: a delay that keeps shrinking cannot string the spell past twice the buffer. */
    stream->configured_sink_usec = 10000;
    pcm_delay = 480;
    stream_arm_underflow(stream);
    stream->dry_since -= 50;
    pcm_delay = 400;
    fire_underflow_check(stream);
    check("past the cap a consuming device is dry anyway", underflows, before + 5);
    stream->underflow_sent = 0;
    stream->configured_sink_usec = 80000;

    /* The dead-avail recovery is the one underflow of its spell: it takes the latch. */
    pcm_delay = 480;
    stream_arm_underflow(stream);
    check("a check is armed before the dead recovery", stream->underflow_ev != NULL, 1);
    pcm_avail = -EPIPE;
    check("dead avail after prepare fails the recovery", stream_prepare(stream), -1);
    check("dead avail reports underflow", underflows, before + 6);
    check("dead avail takes the latch", stream->underflow_sent, 1);
    check("dead avail cancels the armed check", stream->underflow_ev != NULL, 0);
    /* The client knows of this dry spell already. */
    check("dead once more in the same spell fails the recovery", stream_prepare(stream), -1);
    check("dead once more in the same spell is not told again", underflows, before + 6);
    pcm_avail = 1024;
    stream->drop_unsafe = 0;
    stream->underflow_sent = 0;
    stream_clock_start(stream);
    pcm_state = SND_PCM_STATE_RUNNING;
    pcm_delay = 0;

    /* Nothing while corked; cork cancels a pending check; flush resets the spell. */
    stream_arm_underflow(stream);
    run_operation(stream, cork_run, 1);
    check("cork cancels the pending check", stream->underflow_ev != NULL, 0);
    stream_arm_underflow(stream);
    check("no arm while corked", stream->underflow_ev != NULL, 0);
    run_operation(stream, cork_run, 0);
    stream_arm_underflow(stream);
    stream->underflow_sent = 1;
    run_operation(stream, flush_run, 0);
    check("flush cancels the check", stream->underflow_ev != NULL, 0);
    check("flush resets the sent mark", stream->underflow_sent, 0);
    stream_clock_start(stream);

    /* Data back in the ring at the check: not dry. */
    stream->timing.write_index = second;
    stream_arm_underflow(stream);
    check("ring write", ring_write(stream->rb, samples, sizeof(samples)), sizeof(samples));
    pcm_state = SND_PCM_STATE_PREPARED;
    fire_underflow_check(stream);
    check("data in the ring is not an underflow", underflows, before + 6);
    ring_drop(stream->rb, sizeof(samples));
    pcm_state = SND_PCM_STATE_RUNNING;

    /* Never without a PCM. */
    stream->pcm = NULL;
    stream_arm_underflow(stream);
    check("no PCM, no check", stream->underflow_ev != NULL, 0);
    stream->pcm = (snd_pcm_t *)&pcm_token;

    /* The poll path: an underrun the poll reports goes through the same recovery. */
    {
        unsigned prepares = prepare_calls;

        stream->timing.write_index = 2 * second;
        pcm_delay = 1;
        shim_stream_update_timing(stream);
        pcm_state = SND_PCM_STATE_XRUN;
        delay_error = -EPIPE;
        device_has_played(stream);
        shim_stream_poll_error(stream);
        check("poll error prepares once", prepare_calls, prepares + 1);
        check("poll error produces PREPARED", pcm_state, SND_PCM_STATE_PREPARED);
        check("poll error freezes the clock", stream->clock_running, 0);
        shim_stream_update_timing(stream);
        check("poll error on an empty ring reaches the exact end", stream->timing.read_index, 2 * second);
        delay_error = 0;
        pcm_delay = 0;
        stream_clock_start(stream);

        stream->timing.write_index = 3 * second;
        check("queued at the underrun", ring_write(stream->rb, samples, sizeof(samples)), sizeof(samples));
        pcm_delay = 1;
        shim_stream_update_timing(stream);
        pcm_state = SND_PCM_STATE_XRUN;
        delay_error = -EPIPE;
        device_has_played(stream);
        shim_stream_poll_error(stream);
        shim_stream_update_timing(stream);
        check("poll error credits only submitted audio", stream->timing.read_index, 3 * second - sizeof(samples));
        check("poll error preserves the ring", ring_readable(stream->rb), sizeof(samples));
        delay_error = 0;
        ring_drop(stream->rb, sizeof(samples));
    }

    /* A device that says it holds more than twice the buffer. The first look
     * comes at the cap, 40 ms here, whatever the figure. */
    {
        unsigned told = underflows;

        stream->underflow_sent = 0;
        stream->configured_sink_usec = 10000;
        pcm_state = SND_PCM_STATE_RUNNING;
        pcm_delay = 10 * 48000;
        stream_arm_underflow(stream);
        check("ten seconds are said: the first look is no later than the cap",
              stream->dry_wait_ms > 30 && stream->dry_wait_ms <= 40, 1);
        stream->dry_since -= 40;
        pcm_state = SND_PCM_STATE_PREPARED;
        fire_underflow_check(stream);
        check("ten seconds are said, and it has stopped: dry", underflows, told + 1);

        /* It runs, and the figure moves without going down. */
        stream->underflow_sent = 0;
        pcm_state = SND_PCM_STATE_RUNNING;
        stream_arm_underflow(stream);
        stream->dry_since -= 40;
        pcm_delay -= 48;
        fire_underflow_check(stream);
        check("ten seconds are said, and no fewer later: dry", underflows, told + 2);

        /* It does hold 200 ms: the figure goes down as the time goes by. */
        stream->underflow_sent = 0;
        pcm_delay = 9600;
        stream_arm_underflow(stream);
        stream->dry_since -= 40;
        pcm_delay = 7680;
        fire_underflow_check(stream);
        check("200 ms are held: not dry at the cap", underflows, told + 2);
        check("200 ms are held: the rest is waited out", stream->dry_wait_ms, 160 + SHIM_UNDERFLOW_MARGIN_MS);
        stream->dry_since -= 180;
        pcm_delay = 0;
        fire_underflow_check(stream);
        check("200 ms are held: dry when they are played", underflows, told + 3);
        stream->underflow_sent = 0;
        stream->configured_sink_usec = 80000;
    }

    /* Yield: unset means no yield, the PCM stays. */
    unsetenv("APULSE_YIELD_PATH");
    stream_clock_start(stream);
    shim_stream_update_timing(stream);
    check("no yield path, no yield", stream->pcm != NULL, 1);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);

    free_stream(stream);
}

/*
 * Output off means that no descriptor of the device is polled, whichever
 * event the device asked for. A descriptor left in the poll set stays ready
 * for as long as the ring is dry, and the loop turns on it without a pause.
 */
static void
idle_cases(pa_threaded_mainloop *mainloop, pa_context *context)
{
    static const int16_t samples[64];
    const struct timespec window = {0, 100 * 1000 * 1000};
    const struct timespec step = {0, 1000 * 1000};
    pa_stream *stream = new_stream(context, PA_SAMPLE_S16LE, 44100, 2);
    int tick[2];
    unsigned calls, turn;

    /* One tick that nothing takes: the descriptor stays readable. */
    check("pipe", pipe(tick), 0);
    check("tick", write(tick[1], "t", 1), 1);
    stream->alsa_fmt = client_format(stream->ss.format);
    stream->alsa_fs = shim_alsa_frame_size(stream->alsa_fmt, stream->ss.channels);
    stream->io_buf_bytes = sizeof(samples);
    stream->io_buf = calloc(1, sizeof(samples));
    stream->period = 8;
    pcm_avail = 8;
    device_descriptor(context, stream, tick[0]);

    shim_stream_set_output(stream, 0);
    check("output off polls nothing", stream->ioe->events, PA_IO_EVENT_NULL);
    shim_stream_set_output(stream, 1);
    check("output on polls what the device asked for", stream->ioe->events, PA_IO_EVENT_INPUT);
    shim_stream_set_output(stream, 0);

    /* The loop, the ring dry: it does not wake for the device. */
    calls = __sync_fetch_and_add(&avail_calls, 0);
    check("loop starts", pa_threaded_mainloop_start(mainloop), 0);
    nanosleep(&window, NULL);
    check("dry ring, no wake for the device", __sync_fetch_and_add(&avail_calls, 0), calls);

    /* A write turns output on; the loop writes the ring out and turns it off. */
    pa_threaded_mainloop_lock(mainloop);
    check("write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    check("a write turns output on", stream->ioe->events, PA_IO_EVENT_INPUT);
    pa_threaded_mainloop_unlock(mainloop);
    for (turn = 0; turn < 2000; turn++)
    {
        size_t left;

        pa_threaded_mainloop_lock(mainloop);
        left = ring_readable(stream->rb);
        pa_threaded_mainloop_unlock(mainloop);
        if (!left)
            break;
        nanosleep(&step, NULL);
    }
    pa_threaded_mainloop_lock(mainloop);
    check("the loop wrote the ring out", ring_readable(stream->rb), 0);
    check("dry again, output off again", stream->ioe->events, PA_IO_EVENT_NULL);
    pa_threaded_mainloop_unlock(mainloop);
    calls = __sync_fetch_and_add(&avail_calls, 0);
    nanosleep(&window, NULL);
    check("dry again, no wake for the device", __sync_fetch_and_add(&avail_calls, 0), calls);

    pa_threaded_mainloop_lock(mainloop);
    stream_detach_io(stream);
    pa_threaded_mainloop_unlock(mainloop);
    pa_threaded_mainloop_stop(mainloop);
    close(tick[0]);
    close(tick[1]);
    free_stream(stream);
}

/*
 * The hand-over file as the tests of a dead device need it: there for a
 * number of looks and gone after them. Below zero the file system answers.
 * Every look the tests answer is counted.
 */
static int file_looks = -1;
static unsigned file_looked;

int __real_access(const char *path, int mode);

int __wrap_access(const char *path, int mode)
{
    if (file_looks < 0)
        return __real_access(path, mode);
    file_looked++;
    if (file_looks == 0)
    {
        errno = ENOENT;
        return -1;
    }
    file_looks--;
    return 0;
}

/* A call the library defers is kept here and made when the test says so. */
static pa_defer_event_cb_t deferred_cb;
static void *deferred_userdata;
static unsigned char deferred_token;

static pa_defer_event *
keep_deferred(pa_mainloop_api *api, pa_defer_event_cb_t cb, void *userdata)
{
    (void)api;
    deferred_cb = cb;
    deferred_userdata = userdata;
    return (pa_defer_event *)&deferred_token;
}

static void
free_deferred(pa_defer_event *event)
{
    (void)event;
}

static void
closes_done(void)
{
    while (__sync_fetch_and_add(&pcm_closes_in_flight, 0))
        sched_yield();
}

/* The milliseconds the stream's timer was set ahead; -1 without a timer. */
static int
wait_set(pa_stream *stream)
{
    return timer_set_ms(stream->acquire_ev);
}

static const float dead_piece[4096];

/*
 * A stream that plays, with the buffer Soloist asks for. A piece is
 * written and half of it is played; then the device takes no more.
 */
static pa_stream *
playing_stream(pa_context *context, const char *name)
{
    pa_sample_spec spec = {PA_SAMPLE_FLOAT32LE, 44100, 2};
    pa_buffer_attr attr;
    pa_stream *stream = pa_stream_new(context, name, &spec, NULL);

    memset(&attr, 0xff, sizeof(attr));
    attr.tlength = 176400;
    attr.minreq = 7056;
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    check("dead device: connect", pa_stream_connect_playback(stream, NULL, &attr, PA_STREAM_START_CORKED, NULL, NULL), 0);
    stream->pcm = (snd_pcm_t *)&pcm_token;
    stream->alsa_fmt = client_format(stream->ss.format);
    stream->alsa_fs = shim_alsa_frame_size(stream->alsa_fmt, stream->ss.channels);
    stream->io_buf_bytes = sizeof(dead_piece);
    stream->io_buf = calloc(1, sizeof(dead_piece));
    stream->period = 1024;
    stream->paused = 0;
    stream->want_running = 1;
    pcm_state = SND_PCM_STATE_RUNNING;
    pcm_delay = 0;
    delay_error = 0;

    check("dead device: write", pa_stream_write(stream, dead_piece, sizeof(dead_piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    pcm_avail = 1024;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    pcm_avail = 0;
    return stream;
}

/* The playing stream, with its buffer filled by the client. */
static pa_stream *
dead_device_stream(pa_context *context, const char *name)
{
    pa_stream *stream = playing_stream(context, name);
    size_t room;

    while ((room = pa_stream_writable_size(stream)) > 0)
    {
        if (room > sizeof(dead_piece))
            room = sizeof(dead_piece);
        pa_stream_write(stream, dead_piece, room, NULL, 0, PA_SEEK_RELATIVE);
    }
    shim_stream_update_timing(stream);
    check("dead device: half a piece was played", stream->timing.read_index, (int64_t)sizeof(dead_piece) / 2);
    check("dead device: the buffer is full", ring_readable(stream->rb), stream->attr.tlength);
    return stream;
}

/*
 * The device dies: the I/O path finds it dead and defers the reopen. The
 * deferred call is kept, and run_reopen() makes it.
 */
static void
device_dies(pa_context *context, pa_stream *stream)
{
    pa_mainloop_api *api = context->api;
    pa_defer_event *(*defer_new)(pa_mainloop_api *, pa_defer_event_cb_t, void *) = api->defer_new;
    int refs = stream->ref;

    deferred_cb = NULL;
    api->defer_new = keep_deferred;
    pcm_avail = -EIO;
    io_cb(api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    api->defer_new = defer_new;
    pcm_avail = 0;
    check("dead device: the reopen is deferred", deferred_cb != NULL, 1);
    check("dead device: the deferred call holds the stream", stream->ref, refs + 1);
    check("dead device: the dead device is still the stream's", stream->pcm != NULL, 1);
}

static void
run_reopen(pa_context *context, pa_stream *stream)
{
    pa_mainloop_api *api = context->api;
    void (*defer_free)(pa_defer_event *) = api->defer_free;
    pa_defer_event_cb_t cb = deferred_cb;
    int refs = stream->ref;

    deferred_cb = NULL;
    api->defer_free = free_deferred;
    if (cb)
        cb(api, (pa_defer_event *)&deferred_token, deferred_userdata);
    api->defer_free = defer_free;
    closes_done();
    check("dead device: the deferred call lets the stream go", stream->ref, refs - 1);
}

/* Defined further down, with the cases that first needed them. */
static void keep_begin(pa_context *context);
static void keep_end(pa_context *context);
static void run_deferred(pa_context *context);
static void timer_due(pa_context *context, pa_stream *stream);

static void
dead_device_end(pa_stream *stream)
{
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    check("dead device: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
}

/*
 * A device that dies under a stream is closed, and the stream gets one
 * again. Without a hand-over the stream's own timer opens it, and what the
 * library held is kept for it. In the moment of a hand-over the dead device
 * is given up as every device is: what the library held is dropped, the
 * position is held where the sound stopped, and there is room again, so
 * that the client's next write sets the timer that opens the card once the
 * file is gone. The way in is the library's own: the I/O path finds the
 * device dead and defers the reopen.
 */
static void
dead_device_cases(pa_context *context)
{
    const int64_t one = (int64_t)sizeof(dead_piece);
    const int64_t played = one / 2;
    pa_threaded_mainloop *loop;
    pa_context *own;
    pa_stream *stream;
    unsigned closes, opens;
    struct timespec before, after;
    int64_t waited;

    /* No hand-over: closed, with a timer that opens it; all is kept. */
    stream = dead_device_stream(context, "dead device, no hand-over");
    device_dies(context, stream);
    run_reopen(context, stream);
    check("no hand-over: the device is closed", stream->pcm != NULL, 0);
    check("no hand-over: the stream waits for its reopen", stream->reopen_wait, 1);
    check("no hand-over: the timer that opens it is set", wait_set(stream), 50);
    check("no hand-over: what the library held is kept", ring_readable(stream->rb), 176400);
    shim_stream_update_timing(stream);
    check("no hand-over: the position stands", stream->timing.read_index, played);
    check("no hand-over: the write position stands", stream->timing.write_index, played + 176400);
    dead_device_end(stream);

    /* The file is there when the dead device is taken away. */
    stream = dead_device_stream(context, "dead device, handed over");
    device_dies(context, stream);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    run_reopen(context, stream);
    check("handed over: the device is closed", stream->pcm != NULL, 0);
    check("handed over: it is not a reopen that is waited for", stream->reopen_wait, 0);
    check("handed over: what the library held is dropped", ring_readable(stream->rb), 0);
    shim_stream_update_timing(stream);
    check("handed over: the position is where the sound stopped", stream->timing.read_index, played);
    check("handed over: the write position is brought back to it", stream->timing.write_index, played);
    check("handed over: the clock itself stands there", stream_played_bytes(stream), played);
    check("handed over: there is room for the client again", pa_stream_writable_size(stream) > 0, 1);
    check("handed over: no timer before the client writes", stream->acquire_ev != NULL, 0);
    /* The client writes when there is room, and only then. */
    if (pa_stream_writable_size(stream) > 0)
        pa_stream_write(stream, dead_piece, sizeof(dead_piece), NULL, 0, PA_SEEK_RELATIVE);
    check("handed over: the client's write sets the timer, 50 ms", wait_set(stream), 50);
    /* The timer comes due while the file is there. */
    if (stream->acquire_ev)
        acquire_retry(context->api, stream->acquire_ev, NULL, stream);
    check("handed over: while the file is there the device stays closed", stream->pcm != NULL, 0);
    check("handed over: and the timer is set again, 50 ms", wait_set(stream), 50);
    check("handed over: what the client wrote is kept", ring_readable(stream->rb), (size_t)one);
    dead_device_end(stream);

    /* The file is there at the one look and gone straight after it: the
     * stream is handed over whole, and not left between the two. */
    stream = dead_device_stream(context, "dead device, the file goes");
    device_dies(context, stream);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    file_looks = 1;
    file_looked = 0;
    run_reopen(context, stream);
    check("the file goes: it was looked at once", file_looked, 1);
    check("the file goes: the dead device is not left with the stream", stream->pcm != NULL, 0);
    check("the file goes: what the library held is dropped", ring_readable(stream->rb), 0);
    check("the file goes: there is room for the client", pa_stream_writable_size(stream) > 0, 1);
    check("the file goes: it is not a reopen that is waited for", stream->reopen_wait, 0);
    file_looks = -1;
    dead_device_end(stream);

    /* A paused stream: given up the same way, and nothing opens the card
     * until the client tells the stream to play. */
    stream = dead_device_stream(context, "dead device, paused");
    run_operation(stream, cork_run, 1);
    check("paused: the device is kept", stream->pcm != NULL, 1);
    device_dies(context, stream);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    run_reopen(context, stream);
    check("paused, handed over: the device is closed", stream->pcm != NULL, 0);
    check("paused, handed over: what the library held is dropped", ring_readable(stream->rb), 0);
    shim_stream_update_timing(stream);
    check("paused, handed over: the position is where the sound stopped", stream->timing.read_index, played);
    check("paused, handed over: no timer", stream->acquire_ev != NULL, 0);
    run_operation(stream, cork_run, 0);
    check("paused, told to play: the device stays closed", stream->pcm != NULL, 0);
    check("paused, told to play: the timer is set, 50 ms", wait_set(stream), 50);
    dead_device_end(stream);

    /* The card was handed over before the deferred call came: it finds no
     * device, and leaves the stream as the hand-over left it. */
    stream = dead_device_stream(context, "dead device, handed over first");
    device_dies(context, stream);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    closes_done();
    check("handed over first: the device is closed", stream->pcm != NULL, 0);
    check("handed over first: write", pa_stream_write(stream, dead_piece, sizeof(dead_piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    check("handed over first: the write sets the timer", wait_set(stream), 50);
    run_reopen(context, stream);
    check("handed over first: the timer is left", wait_set(stream), 50);
    check("handed over first: what the client wrote is left", ring_readable(stream->rb), (size_t)one);
    check("handed over first: it is not a reopen that is waited for", stream->reopen_wait, 0);
    dead_device_end(stream);

    /* The card was handed over before the deferred call came, and the file
     * is gone again when it comes. The device the call was for went with
     * the hand-over: the call has nothing to take away and nothing to open
     * again, and the stream stays as the hand-over left it. A stream that
     * played is given the card at the client's next write. */
    stream = dead_device_stream(context, "dead device, handed over first, the file gone");
    device_dies(context, stream);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    closes_done();
    check("handed over first, the file gone: the device is closed", stream->pcm != NULL, 0);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    opens = open_calls;
    run_reopen(context, stream);
    check("handed over first, the file gone: it is not a reopen that is waited for", stream->reopen_wait, 0);
    check("handed over first, the file gone: no timer before the client writes", stream->acquire_ev != NULL, 0);
    check("handed over first, the file gone: write", pa_stream_write(stream, dead_piece, sizeof(dead_piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    check("handed over first, the file gone: the write is the try", open_calls - opens, 1);
    dead_device_end(stream);

    /* The same for a paused stream: nothing opens the card until the client
     * tells the stream to play. */
    stream = dead_device_stream(context, "dead device, paused, handed over first, the file gone");
    run_operation(stream, cork_run, 1);
    device_dies(context, stream);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    closes_done();
    check("paused, handed over first, the file gone: the device is closed", stream->pcm != NULL, 0);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    opens = open_calls;
    run_reopen(context, stream);
    check("paused, handed over first, the file gone: it is not a reopen that is waited for", stream->reopen_wait, 0);
    check("paused, handed over first, the file gone: no timer", stream->acquire_ev != NULL, 0);
    if (stream->acquire_ev)
        acquire_retry(context->api, stream->acquire_ev, NULL, stream);
    check("paused, handed over first, the file gone: no open is tried while the stream is paused", open_calls - opens, 0);
    run_operation(stream, cork_run, 0);
    check("paused, handed over first, the file gone: told to play, the open is tried at once", open_calls - opens, 1);
    dead_device_end(stream);

    /* The stream has a device again when the deferred call comes: handed
     * over, the file gone, and the card opened anew. The call was for the
     * device that died, and it leaves the new one alone. */
    stream = dead_device_stream(context, "dead device, handed over first, opened anew");
    device_dies(context, stream);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    closes_done();
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    stream->pcm = (snd_pcm_t *)&pcm_token;
    closes = close_calls;
    run_reopen(context, stream);
    closes_done();
    check("opened anew: the new device is still the stream's", stream->pcm != NULL, 1);
    check("opened anew: no device is closed", close_calls - closes, 0);
    check("opened anew: it is not a reopen that is waited for", stream->reopen_wait, 0);
    dead_device_end(stream);

    /* The new device dies as well before the deferred call came. One call
     * is on its way already and no second is asked for: the one that comes
     * takes the device that is dead now. */
    stream = dead_device_stream(context, "dead device, handed over first, opened anew, dead again");
    device_dies(context, stream);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    closes_done();
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    stream->pcm = (snd_pcm_t *)&pcm_token;
    stream->io_buf_bytes = sizeof(dead_piece);
    stream->io_buf = calloc(1, sizeof(dead_piece));
    check("dead again: write", pa_stream_write(stream, dead_piece, sizeof(dead_piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    pcm_avail = -EIO;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    pcm_avail = 0;
    check("dead again: the one call is still on its way", stream->reopen_pending, 1);
    run_reopen(context, stream);
    check("dead again: the device is closed", stream->pcm != NULL, 0);
    check("dead again: the stream waits for its reopen", stream->reopen_wait, 1);
    check("dead again: the timer that opens it is set", wait_set(stream), 50);
    dead_device_end(stream);

    /* A paused stream is emptied and its device is found in error. The
     * stream is filled next, so the device is not left for the loop's next
     * turn and a timer: it is taken away at the flush, its close is waited
     * for, and the card is tried there, once, as at every flush of a paused
     * stream that has no device. */
    stream = dead_device_stream(context, "in error at the flush");
    run_operation(stream, cork_run, 1);
    opens = open_calls;
    closes = close_calls;
    pcm_avail = -EIO;
    keep_begin(context);
    run_operation(stream, flush_run, 0);
    keep_end(context);
    pcm_avail = 0;
    check("in error at the flush: nothing is left for the loop's next turn", deferred_cb == NULL, 1);
    run_deferred(context);
    closes_done();
    check("in error at the flush: the device is taken away", stream->pcm != NULL, 0);
    check("in error at the flush: it is closed", close_calls - closes, 1);
    check("in error at the flush: the card is tried, once", open_calls - opens, 1);
    check("in error at the flush: the stream does not wait for a timer to try it", stream->reopen_wait, 0);
    check("in error at the flush: no timer is left", stream->acquire_ev != NULL, 0);
    /* The try failed, the stream is paused: nothing tries the card until
     * the client tells the stream to play. */
    timer_due(context, stream);
    check("in error at the flush: paused, no timer tries the card again", open_calls - opens, 1);
    run_operation(stream, cork_run, 0);
    check("in error at the flush: told to play, the card is tried", open_calls - opens, 2);
    dead_device_end(stream);

    /* The close of the device that was taken away does not return in the
     * time the flush gives it: the flush goes on without a try, and the
     * stream's timer tries the card, as after any death of a device. */
    stream = dead_device_stream(context, "in error at the flush, the close stays");
    run_operation(stream, cork_run, 1);
    opens = open_calls;
    __sync_fetch_and_add(&close_held, 1);
    pcm_avail = -EIO;
    clock_gettime(CLOCK_MONOTONIC, &before);
    keep_begin(context);
    run_operation(stream, flush_run, 0);
    keep_end(context);
    clock_gettime(CLOCK_MONOTONIC, &after);
    pcm_avail = 0;
    run_deferred(context);
    waited = ((int64_t)after.tv_sec - (int64_t)before.tv_sec) * 1000000000LL + (after.tv_nsec - before.tv_nsec);
    check("the close stays: the flush waited for it", waited >= 50 * 1000000LL, 1);
    check("the close stays: and no longer than a moment", waited < 2000 * 1000000LL, 1);
    check("the close stays: the device is taken away", stream->pcm != NULL, 0);
    check("the close stays: the flush does not try the card", open_calls - opens, 0);
    check("the close stays: the stream waits for its timer", stream->reopen_wait, 1);
    check("the close stays: the timer is set, 50 ms", wait_set(stream), 50);
    __sync_fetch_and_sub(&close_held, 1);
    timer_due(context, stream);
    check("the close stays: once it is back the timer is the try", open_calls - opens, 1);
    dead_device_end(stream);

    /* The close is still away when that timer comes due: its try is refused
     * as the flush's was. It was the one more try: no timer tries the card
     * for the paused stream after it, also with the close back, and the
     * stream is given the card when it is told to play, at once. */
    stream = dead_device_stream(context, "in error at the flush, the close stays past the timer");
    run_operation(stream, cork_run, 1);
    opens = open_calls;
    __sync_fetch_and_add(&close_held, 1);
    pcm_avail = -EIO;
    run_operation(stream, flush_run, 0);
    pcm_avail = 0;
    check("past the timer: the flush does not try the card", open_calls - opens, 0);
    check("past the timer: the timer is set, 50 ms", wait_set(stream), 50);
    acquire_retry(context->api, stream->acquire_ev, NULL, stream);
    check("past the timer: the timer's try is refused, the close is away", open_calls - opens, 0);
    __sync_fetch_and_sub(&close_held, 1);
    closes_done();
    if (stream->acquire_ev)
        acquire_retry(context->api, stream->acquire_ev, NULL, stream);
    check("past the timer: the close back, no timer tries the card for the paused stream", open_calls - opens, 0);
    check("past the timer: no timer is left", stream->acquire_ev != NULL, 0);
    run_operation(stream, cork_run, 0);
    check("past the timer: told to play, the card is tried at once", open_calls - opens, 1);
    dead_device_end(stream);

    /* No hand-over file is named. The device died while the stream played
     * and was taken away; the client pauses, which ends the wait, and then
     * empties the stream. Nothing the client is told goes by a try here,
     * and the flush makes none: the word to play is the try, at once. */
    stream = dead_device_stream(context, "died, paused and emptied, no file named");
    unsetenv("APULSE_YIELD_PATH");
    device_dies(context, stream);
    run_reopen(context, stream);
    run_operation(stream, cork_run, 1);
    check("no file named: the pause ends the wait", stream->reopen_wait, 0);
    check("no file named: and takes the timer away", stream->acquire_ev != NULL, 0);
    opens = open_calls;
    run_operation(stream, flush_run, 0);
    check("no file named: the flush is no try", open_calls - opens, 0);
    run_operation(stream, cork_run, 0);
    check("no file named: told to play, the card is tried at once", open_calls - opens, 1);
    dead_device_end(stream);

    /* The client disconnects the paused stream, and the flush it asked
     * for runs after that, while the close of the device is on its way. A
     * stream that is no longer connected is given no card: its flush
     * waits for no close and tries nothing. */
    stream = dead_device_stream(context, "flushed after the disconnect");
    run_operation(stream, cork_run, 1);
    opens = open_calls;
    __sync_fetch_and_add(&close_held, 1);
    check("after the disconnect: disconnect", pa_stream_disconnect(stream), 0);
    clock_gettime(CLOCK_MONOTONIC, &before);
    run_operation(stream, flush_run, 0);
    clock_gettime(CLOCK_MONOTONIC, &after);
    __sync_fetch_and_sub(&close_held, 1);
    waited = ((int64_t)after.tv_sec - (int64_t)before.tv_sec) * 1000000000LL + (after.tv_nsec - before.tv_nsec);
    check("after the disconnect: the flush does not wait for the close", waited < 50 * 1000000LL, 1);
    check("after the disconnect: the card is not tried", open_calls - opens, 0);
    pa_stream_unref(stream);
    closes_done();

    /* The hand-over file is there at that flush: the device is given up as
     * at every hand-over, and the card is not tried. */
    stream = dead_device_stream(context, "in error at the flush, the file there");
    run_operation(stream, cork_run, 1);
    opens = open_calls;
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    pcm_avail = -EIO;
    keep_begin(context);
    run_operation(stream, flush_run, 0);
    keep_end(context);
    pcm_avail = 0;
    run_deferred(context);
    closes_done();
    check("the file there: the device is closed", stream->pcm != NULL, 0);
    check("the file there: it is not a reopen that is waited for", stream->reopen_wait, 0);
    check("the file there: no timer", stream->acquire_ev != NULL, 0);
    check("the file there: the card is not tried", open_calls - opens, 0);
    dead_device_end(stream);

    /* The I/O path found the device dead under the paused stream, by a
     * prepare that failed, and the call that takes it away is on its way
     * when the stream is emptied. The device answers the flush without an
     * error and nothing else marks it; it is dead all the same, and it is
     * taken away at the flush as one found in error there. The call was
     * for that device: it leaves alone the one the stream was given
     * since. */
    stream = dead_device_stream(context, "dead at the flush, a call on its way");
    run_operation(stream, cork_run, 1);
    prepare_error = -EIO;
    device_dies(context, stream);
    prepare_error = 0;
    check("a call on its way: nothing but the call says the device is dead", stream->drop_unsafe, 0);
    opens = open_calls;
    closes = close_calls;
    run_operation(stream, flush_run, 0);
    closes_done();
    check("a call on its way: the device is taken away at the flush", stream->pcm != NULL, 0);
    check("a call on its way: it is closed", close_calls - closes, 1);
    check("a call on its way: the card is tried, once", open_calls - opens, 1);
    check("a call on its way: no timer is left", stream->acquire_ev != NULL, 0);
    stream->pcm = (snd_pcm_t *)&pcm_token;
    closes = close_calls;
    run_reopen(context, stream);
    closes_done();
    check("a call on its way: the new device is still the stream's", stream->pcm != NULL, 1);
    check("a call on its way: no device is closed", close_calls - closes, 0);
    check("a call on its way: it is not a reopen that is waited for", stream->reopen_wait, 0);
    dead_device_end(stream);

    /* The device died under the paused stream and was taken away; the
     * timer that opens the card again is not due yet when the stream is
     * emptied. The flush does not leave the try to that timer. */
    stream = dead_device_stream(context, "died under a pause, emptied before its timer");
    run_operation(stream, cork_run, 1);
    device_dies(context, stream);
    run_reopen(context, stream);
    check("emptied before its timer: the timer that opens the card is set", wait_set(stream), 50);
    opens = open_calls;
    run_operation(stream, flush_run, 0);
    check("emptied before its timer: the flush is the try", open_calls - opens, 1);
    check("emptied before its timer: the wait for the timer is over", stream->reopen_wait, 0);
    check("emptied before its timer: no timer is left", stream->acquire_ev != NULL, 0);
    timer_due(context, stream);
    check("emptied before its timer: paused, nothing tries the card again", open_calls - opens, 1);
    dead_device_end(stream);

    /* The wait for a close that is on its way goes by the time that has
     * passed, not by the number of its sleeps: with every sleep cut short
     * by a signal it lasts its 50 ms all the same, and all of them: it is
     * begun here just before the clock's second turns, where a count in
     * whole milliseconds comes out one too many. */
    stream = dead_device_stream(context, "the wait for a close, its sleeps cut short");
    __sync_fetch_and_add(&close_held, 1);
    device_dies(context, stream);
    run_deferred(context);
    check("sleeps cut short: the close is on its way", __sync_fetch_and_add(&pcm_closes_in_flight, 0), 1);
    {
        struct timespec from, to;
        int returned;

        do
            clock_gettime(CLOCK_MONOTONIC, &from);
        while (from.tv_nsec < 960 * 1000000L || from.tv_nsec >= 990 * 1000000L);
        wait_cut_short = 1;
        returned = stream_closes_returned(50);
        wait_cut_short = 0;
        clock_gettime(CLOCK_MONOTONIC, &to);
        check("sleeps cut short: the close has not returned", returned, 0);
        check("sleeps cut short: the wait lasted its 50 ms",
              ((int64_t)to.tv_sec - (int64_t)from.tv_sec) * 1000000000LL + (to.tv_nsec - from.tv_nsec) >= 50 * 1000000LL, 1);
    }
    __sync_fetch_and_sub(&close_held, 1);
    closes_done();
    dead_device_end(stream);

    /* A device is found dead with audio in the library, and the loop calls
     * the stream's output callback in the same turn: the device reported
     * room beside its error. Nothing is written to a device that is about
     * to be taken away; what the library holds is for the one that
     * follows. */
    stream = dead_device_stream(context, "found dead, room reported beside the error");
    device_dies(context, stream);
    pcm_avail = 1024;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT | PA_IO_EVENT_ERROR, stream);
    pcm_avail = 0;
    check("room beside the error: nothing is written to the device that is taken away",
          ring_readable(stream->rb), stream->attr.tlength);
    run_reopen(context, stream);
    dead_device_end(stream);

    /* The device died while the stream played, and the client pauses and
     * empties the stream, as Soloist does in one moment at a track change,
     * while the close of the dead device is still on its way. The pause
     * took the timer away, so the flush is the try: it waits for the close
     * and then tries the card. */
    stream = dead_device_stream(context, "died, paused and emptied, the close on its way");
    __sync_fetch_and_add(&close_held, 1);
    device_dies(context, stream);
    run_deferred(context);
    run_operation(stream, cork_run, 1);
    opens = open_calls;
    check("the close on its way: it has not returned at the flush", __sync_fetch_and_add(&pcm_closes_in_flight, 0), 1);
    close_let_go_in_wait = 1;
    run_operation(stream, flush_run, 0);
    check("the close on its way: the flush waited, and the close was let go in that wait", close_let_go_in_wait, 0);
    if (close_let_go_in_wait)
    {
        close_let_go_in_wait = 0;
        __sync_fetch_and_sub(&close_held, 1);
    }
    check("the close on its way: it was back when the flush returned", __sync_fetch_and_add(&pcm_closes_in_flight, 0), 0);
    check("the close on its way: and the flush tried the card, once", open_calls - opens, 1);
    closes_done();
    dead_device_end(stream);

    /* A stream that plays is emptied with its device in error: the loop's
     * next turn takes the device away, and the stream's timer opens the
     * card again, as when the I/O path finds a device dead. */
    stream = dead_device_stream(context, "in error at the flush, playing");
    opens = open_calls;
    pcm_avail = -EIO;
    keep_begin(context);
    run_operation(stream, flush_run, 0);
    keep_end(context);
    pcm_avail = 0;
    check("playing: the device is left for the loop's next turn", deferred_cb == reopen_defer, 1);
    check("playing: the flush does not try the card", open_calls - opens, 0);
    run_reopen(context, stream);
    check("playing: the stream waits for its reopen", stream->reopen_wait, 1);
    check("playing: the timer that opens it is set", wait_set(stream), 50);
    dead_device_end(stream);

    /* A stream on which a prepare once left a device dead has its device
     * replaced at every flush. That device has not failed: opened a moment
     * ago, at the third step of a row of waits, it has not died at once,
     * and the wait for its replacement is the first of the row. */
    stream = dead_device_stream(context, "replaced at the flush, not failed");
    stream->drop_unsafe = 1;
    stream_opened_now(stream);
    stream->opened_attempts = 2;
    keep_begin(context);
    run_operation(stream, flush_run, 0);
    keep_end(context);
    check("replaced, not failed: the device is left for the loop's next turn", deferred_cb == reopen_defer, 1);
    run_reopen(context, stream);
    check("replaced, not failed: the wait is the first of the row", wait_set(stream), 50);
    dead_device_end(stream);

    /* The device of such a stream answers the flush with an error: it has
     * failed, a moment after its open, and the row goes on. */
    stream = dead_device_stream(context, "replaced at the flush, in error");
    stream->drop_unsafe = 1;
    stream_opened_now(stream);
    stream->opened_attempts = 2;
    pcm_avail = -EIO;
    keep_begin(context);
    run_operation(stream, flush_run, 0);
    keep_end(context);
    pcm_avail = 0;
    run_reopen(context, stream);
    check("replaced, in error: the row goes on", wait_set(stream), 200);
    dead_device_end(stream);

    /* Such a stream paused and then emptied, as Soloist changes a track,
     * with a close that does not return while the flush waits: the timer
     * that stands is the first of the row as well. */
    stream = dead_device_stream(context, "replaced at a paused flush, the close stays away");
    stream->drop_unsafe = 1;
    run_operation(stream, cork_run, 1);
    stream_opened_now(stream);
    stream->opened_attempts = 2;
    __sync_fetch_and_add(&close_held, 1);
    run_operation(stream, flush_run, 0);
    check("replaced, paused, the close away: the timer that stands is the first of the row", wait_set(stream), 50);
    __sync_fetch_and_sub(&close_held, 1);
    closes_done();
    dead_device_end(stream);

    /* The loop is freed before it made the deferred call: the client
     * stopped the loop in that moment and has let go of the stream and of
     * the context. The call that was never made is all that holds them.
     * It lets go when the loop is freed, and the dead device is closed. */
    loop = pa_threaded_mainloop_new();
    own = pa_context_new(pa_threaded_mainloop_get_api(loop), "dead device, the loop goes");
    stream = dead_device_stream(own, "dead device, the loop goes");
    pcm_avail = -EIO;
    io_cb(own->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    pcm_avail = 0;
    check("the loop goes: the reopen is deferred", stream->reopen_pending, 1);
    closes = close_calls;
    pa_stream_unref(stream);
    pa_context_unref(own);
    closes_done();
    check("the loop goes: the deferred call holds the stream and its device", close_calls - closes, 0);
    pa_threaded_mainloop_free(loop);
    closes_done();
    check("the loop goes: with the loop freed the dead device is closed", close_calls - closes, 1);
}

/* Whether the stream's timer is the one that was set for this time. */
static int
timer_stands(pa_stream *stream, const struct timeval *when)
{
    return stream->acquire_ev && stream->acquire_ev->when.tv_sec == when->tv_sec &&
           stream->acquire_ev->when.tv_usec == when->tv_usec;
}

static void
timer_due(pa_context *context, pa_stream *stream)
{
    closes_done();
    if (stream->acquire_ev)
        acquire_retry(context->api, stream->acquire_ev, NULL, stream);
}

/*
 * While the library waits for the device its timer does the trying, after
 * 50, 100, 200, 400 and then every 800 ms. A write of the client in that
 * time is kept and is no try of its own: it does not open the device, it
 * leaves the wait that is set as it is, and the wait after it is the next
 * of the row. With no timer set, the write is the try. The same holds when
 * the client tells a stream to play that waits to play already, as Soloist
 * does at the start and at the end of a track: only the telling that finds
 * no timer is a try.
 */
static void
waiting_cases(pa_context *context)
{
    const struct timespec moment = {0, 5 * 1000 * 1000};
    const size_t one = sizeof(dead_piece);
    struct timeval when = {0, 0};
    const pa_timing_info *told;
    pa_stream *stream;
    unsigned opens, k;

    /* Another program holds the card when the stream is told to play. */
    stream = playing_stream(context, "waiting, the card is held");
    run_operation(stream, cork_run, 1);
    stream->pcm = NULL;
    open_error = -EBUSY;
    opens = open_calls;
    run_operation(stream, cork_run, 0);
    check("held: told to play, the open is tried once", open_calls - opens, 1);
    check("held: the first wait is set", wait_set(stream), 50);
    if (stream->acquire_ev)
        when = stream->acquire_ev->when;
    for (k = 0; k < 8; k++)
    {
        nanosleep(&moment, NULL);
        check("held: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    }
    check("held: eight writes are no tries", open_calls - opens, 1);
    check("held: the wait that was set stands", timer_stands(stream, &when), 1);
    check("held: the row of waits has not moved on", stream->acquire_attempts, 1);
    check("held: the card is not yet called busy for good", stream->busy_fail_logged, 0);
    check("held: what was written is kept", ring_readable(stream->rb), one / 2 + 8 * one);
    for (k = 0; k < 8; k++)
    {
        nanosleep(&moment, NULL);
        run_operation(stream, cork_run, 0);
    }
    check("held: told to play eight times more, no tries", open_calls - opens, 1);
    check("held: the wait that was set still stands", timer_stands(stream, &when), 1);
    check("held: the row of waits has still not moved on", stream->acquire_attempts, 1);
    check("held: the card is still not called busy for good", stream->busy_fail_logged, 0);
    timer_due(context, stream);
    check("held: the timer is the try", open_calls - opens, 2);
    check("held: the second wait is set", wait_set(stream), 100);
    open_error = -ENOENT;
    dead_device_end(stream);

    /* The device died and its reopen is waited for; the buffer has room. */
    stream = playing_stream(context, "waiting, the device died");
    device_dies(context, stream);
    run_reopen(context, stream);
    check("died: the device is closed", stream->pcm != NULL, 0);
    check("died: the first wait is set", wait_set(stream), 50);
    if (stream->acquire_ev)
        when = stream->acquire_ev->when;
    opens = open_calls;
    for (k = 0; k < 4; k++)
    {
        nanosleep(&moment, NULL);
        check("died: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    }
    check("died: four writes are no tries", open_calls - opens, 0);
    check("died: the wait that was set stands", timer_stands(stream, &when), 1);
    check("died: it is the reopen that is waited for", stream->reopen_wait, 1);
    for (k = 0; k < 4; k++)
    {
        nanosleep(&moment, NULL);
        run_operation(stream, cork_run, 0);
    }
    check("died: told to play four times, no tries", open_calls - opens, 0);
    check("died: the wait that was set still stands", timer_stands(stream, &when), 1);
    check("died: the row of waits has not moved on", stream->acquire_attempts, 1);
    timer_due(context, stream);
    check("died: the timer is the try", open_calls - opens, 1);
    check("died: the second wait is set", wait_set(stream), 100);
    check("died: what was written is kept", ring_readable(stream->rb), one / 2 + 4 * one);
    dead_device_end(stream);

    /* The card is handed over: the first write sets the timer, and the
     * writes after it leave it. */
    stream = playing_stream(context, "waiting, handed over");
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    closes_done();
    check("handed over: the device is closed", stream->pcm != NULL, 0);
    check("handed over: no timer before the client writes", stream->acquire_ev != NULL, 0);
    opens = open_calls;
    check("handed over: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    check("handed over: the write sets the timer", wait_set(stream), 50);
    if (stream->acquire_ev)
        when = stream->acquire_ev->when;
    for (k = 0; k < 4; k++)
    {
        nanosleep(&moment, NULL);
        check("handed over: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    }
    check("handed over: the timer that was set stands", timer_stands(stream, &when), 1);
    for (k = 0; k < 4; k++)
    {
        nanosleep(&moment, NULL);
        run_operation(stream, cork_run, 0);
    }
    check("handed over: told to play four times, the timer still stands", timer_stands(stream, &when), 1);
    timer_due(context, stream);
    check("handed over: with the file there the timer is set again", wait_set(stream), 50);
    check("handed over: with the file there no open is tried", open_calls - opens, 0);
    check("handed over: what was written is kept", ring_readable(stream->rb), 5 * one);
    dead_device_end(stream);

    /* No timer is set: the card was handed over and the file is gone.
     * The write is the try, and the one write only. */
    stream = playing_stream(context, "waiting, no timer");
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    shim_stream_update_timing(stream);
    closes_done();
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    check("no timer: none is set", stream->acquire_ev != NULL, 0);
    opens = open_calls;
    check("no timer: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    check("no timer: the write is the try", open_calls - opens, 1);
    check("no timer: the try failed, and the first wait is set", wait_set(stream), 50);
    check("no timer: write again", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    check("no timer: the second write is no try", open_calls - opens, 1);
    dead_device_end(stream);

    /* Paused and told to play: the pause took the timer away, so this
     * telling is the try, at once, and the row of waits starts anew. */
    stream = playing_stream(context, "waiting, paused and told to play");
    run_operation(stream, cork_run, 1);
    stream->pcm = NULL;
    open_error = -EBUSY;
    run_operation(stream, cork_run, 0);
    timer_due(context, stream);
    check("resume: the second wait is set", wait_set(stream), 100);
    run_operation(stream, cork_run, 1);
    check("resume: the pause takes the timer away", stream->acquire_ev != NULL, 0);
    opens = open_calls;
    run_operation(stream, cork_run, 0);
    check("resume: told to play, the open is tried at once", open_calls - opens, 1);
    check("resume: the first wait is set", wait_set(stream), 50);
    open_error = -ENOENT;
    dead_device_end(stream);

    /* The device died, and the stream is paused before the timer that opens
     * it again came due. The pause takes that timer away, and the wait for
     * it ends with it: the stream is a paused stream without a device, as
     * after any pause. Told to play, it tries the card at once. */
    stream = playing_stream(context, "waiting, died and then paused");
    device_dies(context, stream);
    run_reopen(context, stream);
    check("died, paused: the device is closed", stream->pcm != NULL, 0);
    check("died, paused: the first wait is set", wait_set(stream), 50);
    run_operation(stream, cork_run, 1);
    check("died, paused: the pause takes the timer away", stream->acquire_ev != NULL, 0);
    check("died, paused: no reopen is waited for without its timer", stream->reopen_wait, 0);
    open_error = -EBUSY;
    opens = open_calls;
    run_operation(stream, cork_run, 0);
    check("died, paused, told to play: the open is tried at once", open_calls - opens, 1);
    check("died, paused, told to play: the first wait is set", wait_set(stream), 50);
    open_error = -ENOENT;
    dead_device_end(stream);

    /* The same, and the client flushes the paused stream to fill it for the
     * next track while another program holds the card: the flush is the
     * try, once, and the client is told 0 for both positions from before
     * the fill. */
    stream = playing_stream(context, "waiting, died, paused and flushed");
    device_dies(context, stream);
    run_reopen(context, stream);
    run_operation(stream, cork_run, 1);
    open_error = -EBUSY;
    opens = open_calls;
    run_operation(stream, flush_run, 0);
    check("died, paused, flushed: the flush tries the card once", open_calls - opens, 1);
    check("died, paused, flushed: the stream has no device", stream->pcm != NULL, 0);
    check("died, paused, flushed: nothing is tried again while the stream is paused", stream->acquire_ev != NULL, 0);
    for (k = 0; k < 4; k++)
        check("died, paused, flushed: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("died, paused, filled: the write position told is 0", told->write_index, 0);
    check("died, paused, filled: the read position told is 0", told->read_index, 0);
    check("died, paused, filled: the count stands", stream->timing.write_index, 4 * (int64_t)one);
    check("died, paused, filled: what was written is kept", ring_readable(stream->rb), 4 * one);
    check("died, paused, filled: the fill is no try", open_calls - opens, 1);
    run_operation(stream, cork_run, 0);
    check("died, paused, told to play after the fill: the card is tried once more", open_calls - opens, 2);
    check("died, paused, told to play after the fill: the first wait is set", wait_set(stream), 50);
    open_error = -ENOENT;
    dead_device_end(stream);

    /* The other order: the device dies under a paused stream, whose timer
     * is to open it again, and the client pauses the stream once more
     * before that timer came due, as Soloist repeats its calls. That pause
     * takes the timer away like any other, and the flush is the try. */
    stream = playing_stream(context, "waiting, paused, died and paused again");
    run_operation(stream, cork_run, 1);
    device_dies(context, stream);
    run_reopen(context, stream);
    check("paused, died: the device is closed", stream->pcm != NULL, 0);
    check("paused, died: the timer that opens it again is set", wait_set(stream), 50);
    run_operation(stream, cork_run, 1);
    check("paused, died, paused again: the pause takes the timer away", stream->acquire_ev != NULL, 0);
    open_error = -EBUSY;
    opens = open_calls;
    run_operation(stream, flush_run, 0);
    check("paused, died, paused again: the flush tries the card once", open_calls - opens, 1);
    check("paused, died, paused again: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("paused, died, paused again, filled: the write position told is 0", told->write_index, 0);
    check("paused, died, paused again, filled: the read position told is 0", told->read_index, 0);
    check("paused, died, paused again, filled: the count stands", stream->timing.write_index, (int64_t)one);
    open_error = -ENOENT;
    dead_device_end(stream);
}

/* From keep_begin() to keep_end() a call the library defers is kept. */
static pa_defer_event *(*kept_defer_new)(pa_mainloop_api *, pa_defer_event_cb_t, void *);

static void
keep_begin(pa_context *context)
{
    kept_defer_new = context->api->defer_new;
    deferred_cb = NULL;
    context->api->defer_new = keep_deferred;
}

static void
keep_end(pa_context *context)
{
    context->api->defer_new = kept_defer_new;
}

/* The kept call is made, as the loop makes it on its next turn. */
static void
run_deferred(pa_context *context)
{
    pa_mainloop_api *api = context->api;
    void (*defer_free)(pa_defer_event *) = api->defer_free;
    pa_defer_event_cb_t cb = deferred_cb;

    deferred_cb = NULL;
    api->defer_free = free_deferred;
    if (cb)
        cb(api, (pa_defer_event *)&deferred_token, deferred_userdata);
    api->defer_free = defer_free;
}

static unsigned stream_answers;
static unsigned context_answers;

static void
stream_answered(pa_stream *stream, int success, void *userdata)
{
    (void)stream;
    (void)userdata;
    stream_answers += success ? 1 : 1000;
}

static void
context_answered(pa_context *context, int success, void *userdata)
{
    (void)context;
    (void)userdata;
    context_answers += success ? 1 : 1000;
}

/* The answer about a sink input ends with one call that carries none. */
static void
sink_input_answered(pa_context *context, const pa_sink_input_info *info, int eol, void *userdata)
{
    (void)context;
    (void)info;
    (void)userdata;
    if (eol)
        context_answers++;
}

/*
 * A cork, a flush, a timing update and the calls on the context are run by
 * the loop on its next turn. Between the call and that turn the client may
 * let go of the stream or of the context, or disconnect the stream. What
 * is run then finds its stream and its context still there, answers the
 * client as it always did, and opens no device for a stream that is no
 * longer connected.
 */
static void
pending_cases(pa_context *context)
{
    static const float piece[4096];
    pa_stream *stream;
    pa_context *other;
    pa_operation *operation;
    pa_threaded_mainloop *loop;
    pa_cvolume volume;
    unsigned opens, closes;
    int refs;

    /* An operation holds its stream until it has run. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 44100, 2);
    refs = stream->ref;
    stream_answers = 0;
    keep_begin(context);
    operation = pa_stream_cork(stream, 1, stream_answered, NULL);
    keep_end(context);
    pa_operation_unref(operation);
    check("cork: the operation holds the stream", stream->ref, refs + 1);
    run_deferred(context);
    check("cork: after it ran the stream is let go", stream->ref, refs);
    check("cork: the client was answered once", stream_answers, 1);
    free_stream(stream);

    /* The client disconnects and lets go before the loop's turn: the
     * operation runs on a stream that is still there, and frees it. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 44100, 2);
    refs = stream->ref;
    stream_answers = 0;
    keep_begin(context);
    operation = pa_stream_flush(stream, stream_answered, NULL);
    keep_end(context);
    pa_operation_unref(operation);
    check("flush: the operation holds the stream", stream->ref, refs + 1);
    check("flush, then gone: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    run_deferred(context);
    check("flush, then gone: the client was answered once", stream_answers, 1);

    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 44100, 2);
    refs = stream->ref;
    stream_answers = 0;
    keep_begin(context);
    operation = pa_stream_update_timing_info(stream, stream_answered, NULL);
    keep_end(context);
    pa_operation_unref(operation);
    check("timing: the operation holds the stream", stream->ref, refs + 1);
    check("timing, then gone: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    run_deferred(context);
    check("timing, then gone: the client was answered once", stream_answers, 1);

    /* Told to play, then disconnected before the loop's turn: the stream
     * is not connected, and no device is opened or waited for. Nor by a
     * write that comes after the disconnect. */
    stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 44100, 2);
    stream->pcm = NULL;
    stream->paused = 1;
    stream_answers = 0;
    keep_begin(context);
    operation = pa_stream_cork(stream, 0, stream_answered, NULL);
    keep_end(context);
    pa_operation_unref(operation);
    check("uncork, then disconnected: disconnect", pa_stream_disconnect(stream), 0);
    opens = open_calls;
    run_deferred(context);
    closes_done();
    check("uncork, then disconnected: no open is tried", open_calls - opens, 0);
    check("uncork, then disconnected: no timer waits for a device", stream->acquire_ev != NULL, 0);
    check("uncork, then disconnected: the client was answered once", stream_answers, 1);
    opens = open_calls;
    check("write after the disconnect: refused", pa_stream_write(stream, piece, sizeof(piece), NULL, 0, PA_SEEK_RELATIVE), -PA_ERR_BADSTATE);
    closes_done();
    check("write after the disconnect: no open is tried", open_calls - opens, 0);
    check("write after the disconnect: no timer waits for a device", stream->acquire_ev != NULL, 0);
    pa_stream_unref(stream);

    /* The same for a call on the context. */
    other = pa_context_new(context->api, "pending");
    context_answers = 0;
    keep_begin(context);
    operation = pa_context_subscribe(other, PA_SUBSCRIPTION_MASK_SINK_INPUT, context_answered, NULL);
    keep_end(context);
    pa_operation_unref(operation);
    check("subscribe: the operation holds the context", other->ref, 2);
    pa_context_unref(other);
    run_deferred(context);
    check("subscribe, then gone: the client was answered once", context_answers, 1);

    other = pa_context_new(context->api, "pending");
    context_answers = 0;
    keep_begin(context);
    operation = pa_context_get_sink_input_info(other, 1, sink_input_answered, NULL);
    keep_end(context);
    pa_operation_unref(operation);
    check("sink input: the operation holds the context", other->ref, 2);
    pa_context_unref(other);
    run_deferred(context);
    check("sink input, then gone: the client was answered once", context_answers, 1);

    other = pa_context_new(context->api, "pending");
    context_answers = 0;
    memset(&volume, 0, sizeof(volume));
    volume.channels = 2;
    volume.values[0] = volume.values[1] = PA_VOLUME_NORM;
    keep_begin(context);
    operation = pa_context_set_sink_input_volume(other, 1, &volume, context_answered, NULL);
    keep_end(context);
    pa_operation_unref(operation);
    check("volume: the operation holds the context", other->ref, 2);
    pa_context_unref(other);
    run_deferred(context);
    check("volume, then gone: the client was answered once", context_answers, 1);

    /* The loop is freed before it ran the operation: a client that stopped
     * the loop first and made the call after. The client has let go of the
     * stream and of the context; the operation is all that holds them. It
     * lets go when the loop is freed, and the device is closed. */
    loop = pa_threaded_mainloop_new();
    other = pa_context_new(pa_threaded_mainloop_get_api(loop), "never run");
    stream = new_stream(other, PA_SAMPLE_FLOAT32LE, 44100, 2);
    stream_answers = 0;
    closes = close_calls;
    operation = pa_stream_cork(stream, 1, stream_answered, NULL);
    pa_stream_unref(stream);
    pa_context_unref(other);
    closes_done();
    check("never run: the operation holds the stream and its device", close_calls - closes, 0);
    check("never run: it is waiting", pa_operation_get_state(operation), PA_OPERATION_RUNNING);
    pa_threaded_mainloop_free(loop);
    closes_done();
    check("never run: with the loop freed the device is closed", close_calls - closes, 1);
    check("never run: the operation is cancelled", pa_operation_get_state(operation), PA_OPERATION_CANCELLED);
    check("never run: the client is not answered", stream_answers, 0);
    pa_operation_unref(operation);
}

/*
 * A device that has not started is taken as ready once, on the loop's next
 * turn, whether or not it has said so: it may say so only once it runs, and
 * it runs once it has been written to. The write is left for the loop and
 * made there, once for each turn, until the device runs. A device that
 * runs is waited for as before. A stream that was flushed or paused before
 * the loop's turn is left alone, one the client has let go of is not
 * touched, and a call the loop never made lets go of the stream.
 */
static void
first_write_cases(pa_context *context)
{
    const size_t one = sizeof(dead_piece);
    pa_threaded_mainloop *loop;
    pa_context *own;
    pa_stream *stream;
    unsigned frames, closes, prepares, told;
    int tick[2];

    /* The stream of every case here: a piece was written and the device
     * took half of it and runs. The write found a device that had not
     * started and left a call for the loop; the device was woken first, as
     * a device that is ready is, and the loop's call finds it running. */
    keep_begin(context);
    stream = playing_stream(context, "first write");
    keep_end(context);
    /* The device's descriptor, as the open registers it with the loop. */
    check("first write: pipe", pipe(tick), 0);
    device_descriptor(context, stream, tick[0]);
    check("started by its descriptor: the write left a call for the loop", deferred_cb == first_write_defer, 1);
    check("started by its descriptor: the stream is held for the call", stream->ref, 2);
    frames = writei_frames;
    pcm_avail = 1024;
    run_deferred(context);
    check("started by its descriptor: the loop's call writes nothing", writei_frames - frames, 0);
    check("started by its descriptor: the stream is let go of", stream->ref, 1);

    /* The device runs: a write leaves nothing for the loop. */
    keep_begin(context);
    check("running: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    check("running: the device is waited for", deferred_cb == NULL, 1);

    /* A recovery prepares the device: it has not started. The recovery
     * leaves the call, and the loop's turn gives the device what the
     * library held, with no call of the client in between: Soloist makes
     * none while the library's buffer is full. */
    frames = writei_frames;
    keep_begin(context);
    device_has_played(stream);
    shim_stream_poll_error(stream);
    keep_end(context);
    check("recovered: the device has not started", pcm_state, SND_PCM_STATE_PREPARED);
    check("recovered: the recovery leaves a call for the loop", deferred_cb == first_write_defer, 1);
    check("recovered: the stream is held for the call", stream->ref, 2);
    check("recovered: nothing is written before the loop's turn", writei_frames - frames, 0);
    run_deferred(context);
    check("recovered: the loop's turn writes to the device", writei_frames - frames, 1024);
    check("recovered: the stream is let go of", stream->ref, 1);

    /* The device took it and has still not started: a write leaves the
     * call again, and a second write before the loop's turn leaves no
     * second one. */
    frames = writei_frames;
    keep_begin(context);
    check("prepared: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    check("prepared: the write leaves a call for the loop", deferred_cb == first_write_defer, 1);
    check("prepared: nothing is written before the loop's turn", writei_frames - frames, 0);
    deferred_cb = NULL;
    check("prepared: write again", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    check("prepared: the second write leaves no second call", deferred_cb == NULL, 1);
    keep_end(context);
    check("prepared: the stream is held once", stream->ref, 2);
    deferred_cb = first_write_defer;
    deferred_userdata = stream;
    run_deferred(context);
    check("prepared: the loop's turn writes to the device", writei_frames - frames, 1024);
    check("prepared: the stream is let go of", stream->ref, 1);

    /* Still not started: the next write leaves the call again. When the
     * device runs, no more. */
    keep_begin(context);
    check("not yet running: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    check("not yet running: the write leaves the call again", deferred_cb == first_write_defer, 1);
    pcm_state = SND_PCM_STATE_RUNNING;
    frames = writei_frames;
    run_deferred(context);
    check("not yet running: the loop's turn writes", writei_frames - frames, 1024);
    keep_begin(context);
    check("running again: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    check("running again: the device is waited for", deferred_cb == NULL, 1);

    /* Flushed before the loop's turn: the stream has nothing for the device
     * and does not wait to hear from it. The loop's call leaves it alone:
     * nothing is written and no dry spell begins. */
    keep_begin(context);
    device_has_played(stream);
    shim_stream_poll_error(stream);
    check("flushed: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    check("flushed: the recovery left the call", deferred_cb == first_write_defer, 1);
    run_operation(stream, flush_run, 0);
    frames = writei_frames;
    deferred_cb = first_write_defer;
    deferred_userdata = stream;
    run_deferred(context);
    check("flushed before the turn: nothing is written", writei_frames - frames, 0);
    check("flushed before the turn: no dry spell begins", stream->underflow_ev != NULL, 0);

    /* Told to play with nothing to give, as a stream is that Soloist starts
     * before it writes: the call is left, and the loop finds the stream
     * dry, as it does on a device that says it is ready. */
    run_operation(stream, cork_run, 1);
    keep_begin(context);
    run_operation(stream, cork_run, 0);
    keep_end(context);
    check("told to play, nothing written: the call is left", deferred_cb == first_write_defer, 1);
    frames = writei_frames;
    run_deferred(context);
    check("told to play, nothing written: nothing is written", writei_frames - frames, 0);
    check("told to play, nothing written: the dry spell begins", stream->underflow_ev != NULL, 1);

    /* Paused before the loop's turn: a device that has not started is
     * given nothing, silence neither. */
    keep_begin(context);
    device_has_played(stream);
    shim_stream_poll_error(stream);
    check("paused: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    check("paused: the recovery left the call", deferred_cb == first_write_defer, 1);
    run_operation(stream, cork_run, 1);
    deferred_cb = first_write_defer;
    deferred_userdata = stream;
    frames = writei_frames;
    run_deferred(context);
    check("paused before the turn: nothing is written", writei_frames - frames, 0);
    /* While it is paused a write leaves nothing; told to play, the call. */
    keep_begin(context);
    check("paused: write again", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    check("paused: a write leaves no call", deferred_cb == NULL, 1);
    run_operation(stream, cork_run, 0);
    keep_end(context);
    check("told to play: the call is left", deferred_cb == first_write_defer, 1);

    /* The client disconnects and lets go before the loop's turn: the
     * loop's call touches no device and lets go of the stream. */
    frames = writei_frames;
    check("gone: the stream is held for the call", stream->ref, 2);
    check("gone: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    run_deferred(context);
    check("gone before the turn: nothing is written", writei_frames - frames, 0);
    close(tick[0]);
    close(tick[1]);

    /* The client lets go without a disconnect before the loop's turn: the
     * call is all that holds the stream. It writes nothing to a device
     * nobody plays on, and with it the stream and its device go. */
    keep_begin(context);
    stream = playing_stream(context, "first write, let go");
    keep_end(context);
    check("let go: pipe", pipe(tick), 0);
    device_descriptor(context, stream, tick[0]);
    run_deferred(context);
    keep_begin(context);
    device_has_played(stream);
    shim_stream_poll_error(stream);
    check("let go: write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    check("let go: the recovery left the call", deferred_cb == first_write_defer, 1);
    frames = writei_frames;
    closes = close_calls;
    pcm_avail = 1024;
    pa_stream_unref(stream);
    closes_done();
    check("let go: the call holds the stream and its device", close_calls - closes, 0);
    run_deferred(context);
    closes_done();
    check("let go before the turn: nothing is written", writei_frames - frames, 0);
    check("let go before the turn: the device is closed", close_calls - closes, 1);
    close(tick[0]);
    close(tick[1]);

    /* The stream is paused and emptied, as Soloist does before the next
     * track, and stays paused for longer than the device holds audio. An
     * emptied stream has nothing for the device and does not have it
     * polled: the device plays out what it holds and stops. Told to play,
     * the stream finds it run dry. That is a device to recover and not one
     * to replace: it is prepared, once, and kept, the client is told of no
     * underflow, and the fill goes out on the loop's next turn. */
    keep_begin(context);
    stream = playing_stream(context, "run dry under an emptied pause");
    keep_end(context);
    pa_stream_set_underflow_callback(stream, underflow, NULL);
    check("emptied pause: pipe", pipe(tick), 0);
    device_descriptor(context, stream, tick[0]);
    pcm_avail = 1024;
    run_deferred(context);
    stream->pcm_started = 1;
    run_operation(stream, cork_run, 1);
    check("emptied pause: paused, the device that runs stays polled", stream->ioe->events, PA_IO_EVENT_INPUT);
    run_operation(stream, flush_run, 0);
    check("emptied pause: emptied, the device is not polled", stream->ioe->events, PA_IO_EVENT_NULL);
    pcm_state = SND_PCM_STATE_XRUN;
    pcm_avail = -EPIPE;
    delay_error = -EPIPE;
    avail_after_prepare = 1024;
    frames = writei_frames;
    prepares = prepare_calls;
    told = underflows;
    check("emptied pause: the fill", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    check("emptied pause: the fill gives the device nothing", writei_frames - frames, 0);
    check("emptied pause: the fill prepares nothing", prepare_calls - prepares, 0);
    keep_begin(context);
    run_operation(stream, cork_run, 0);
    check("run dry: told to play, the device is polled again", stream->ioe->events, PA_IO_EVENT_INPUT);
    io_cb(context->api, stream->ioe, tick[0], PA_IO_EVENT_OUTPUT, stream);
    keep_end(context);
    check("run dry: the device is prepared, once", prepare_calls - prepares, 1);
    check("run dry: the device is kept", stream->pcm != NULL, 1);
    check("run dry: no call to take it away is left", stream->reopen_pending, 0);
    check("run dry: it is not taken for a device a prepare leaves dead", stream->drop_unsafe, 0);
    check("run dry: nothing is written before the loop's turn", writei_frames - frames, 0);
    check("run dry: the recovery leaves a call for the loop", deferred_cb == first_write_defer, 1);
    run_deferred(context);
    check("run dry: the loop's turn writes the fill to the device", writei_frames - frames, 1024);
    check("run dry: the client is told of no underflow", underflows - told, 0);
    avail_after_prepare = -1;
    pcm_state = SND_PCM_STATE_RUNNING;
    pcm_avail = 1024;
    check("run dry: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    close(tick[0]);
    close(tick[1]);

    /* The loop is freed before its turn, and the client has let go of the
     * stream without a disconnect: the call that was never made lets go,
     * and the device is closed. */
    loop = pa_threaded_mainloop_new();
    own = pa_context_new(pa_threaded_mainloop_get_api(loop), "first write, the loop goes");
    stream = playing_stream(own, "first write, the loop goes");
    check("the loop goes: the stream is held for the call", stream->ref, 2);
    closes = close_calls;
    pa_stream_unref(stream);
    pa_context_unref(own);
    closes_done();
    check("the loop goes: the call holds the stream and its device", close_calls - closes, 0);
    pa_threaded_mainloop_free(loop);
    closes_done();
    check("the loop goes: with the loop freed the device is closed", close_calls - closes, 1);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
}

/*
 * A paused stream feeds silence to a device that runs, and that is all it
 * gives it. A device that has stopped (it ran dry and was prepared, it
 * underran during the pause, or the pause came before the first sound) is
 * given nothing, and its descriptor is ready for as long as it is polled:
 * the loop must not turn on it for the length of the pause. The stream is
 * polled again when it is told to play.
 */
static void
paused_idle_cases(pa_threaded_mainloop *mainloop, pa_context *context)
{
    static const int16_t samples[64];
    const struct timespec window = {0, 100 * 1000 * 1000};
    pa_stream *stream = new_stream(context, PA_SAMPLE_S16LE, 44100, 2);
    int tick[2];
    unsigned calls, turns, frames, sound;

    check("paused: pipe", pipe(tick), 0);
    check("paused: tick", write(tick[1], "t", 1), 1);
    stream->alsa_fmt = client_format(stream->ss.format);
    stream->alsa_fs = shim_alsa_frame_size(stream->alsa_fmt, stream->ss.channels);
    stream->io_buf_bytes = sizeof(samples);
    stream->io_buf = calloc(1, sizeof(samples));
    stream->period = 8;
    pcm_avail = 8;
    device_descriptor(context, stream, tick[0]);

    /* Paused on a device that runs: silence, and the device stays polled. */
    run_operation(stream, cork_run, 1);
    check("paused: the pause has the device polled", stream->ioe->events, PA_IO_EVENT_INPUT);
    check("paused: the client's piece is taken", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    memset(stream->io_buf, 0x55, stream->io_buf_bytes);
    writei_frame_size = stream->alsa_fs;
    frames = __sync_fetch_and_add(&writei_frames, 0);
    sound = __sync_fetch_and_add(&writei_sound, 0);
    io_cb(context->api, stream->ioe, tick[0], PA_IO_EVENT_OUTPUT, stream);
    check("paused, the device runs: it is given a turn's worth", __sync_fetch_and_add(&writei_frames, 0) - frames, 8);
    check("paused, the device runs: what it is given is silence", __sync_fetch_and_add(&writei_sound, 0) - sound, 0);
    check("paused, the device runs: the client's piece stays in the ring", ring_readable(stream->rb), sizeof(samples));
    check("paused, the device runs: it stays polled", stream->ioe->events, PA_IO_EVENT_INPUT);

    /* The device stops during the pause. */
    pcm_state = SND_PCM_STATE_PREPARED;
    frames = __sync_fetch_and_add(&writei_frames, 0);
    calls = __sync_fetch_and_add(&avail_calls, 0);
    check("paused: loop starts", pa_threaded_mainloop_start(mainloop), 0);
    nanosleep(&window, NULL);
    turns = __sync_fetch_and_add(&avail_calls, 0) - calls;
    check("paused, the device stopped: the loop does not turn on it", turns <= 2, 1);
    if (turns > 2)
        fprintf(stderr, "paused, the device stopped: %u turns in 100 ms\n", turns);

    pa_threaded_mainloop_lock(mainloop);
    check("paused, the device stopped: it is given nothing", __sync_fetch_and_add(&writei_frames, 0) - frames, 0);
    check("paused, the device stopped: it is not polled", stream->ioe->events, PA_IO_EVENT_NULL);
    check("paused, the device stopped: the device is kept", stream->pcm != NULL, 1);
    /* A write of the client during the pause does not have it polled. */
    check("paused, the device stopped: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    check("paused, the device stopped: a write leaves it alone", stream->ioe->events, PA_IO_EVENT_NULL);
    /* Told to play: polled again. */
    pcm_avail = 0;
    run_operation(stream, cork_run, 0);
    check("told to play: the device is polled again", stream->ioe->events, PA_IO_EVENT_INPUT);
    stream_detach_io(stream);
    pa_threaded_mainloop_unlock(mainloop);
    pa_threaded_mainloop_stop(mainloop);
    writei_frame_size = 0;
    close(tick[0]);
    close(tick[1]);
    free_stream(stream);
}

/*
 * What the loop asks of poll() while the test watches a timer: every call,
 * and every call that does not wait although the timer is still ahead.
 */
/* How many fields of the two differ, the two positions left out. */
static int
differ_beside_the_positions(const pa_timing_info *a, const pa_timing_info *b)
{
    return (a->timestamp.tv_sec != b->timestamp.tv_sec) +
           (a->timestamp.tv_usec != b->timestamp.tv_usec) +
           (a->synchronized_clocks != b->synchronized_clocks) +
           (a->sink_usec != b->sink_usec) +
           (a->source_usec != b->source_usec) +
           (a->transport_usec != b->transport_usec) +
           (a->playing != b->playing) +
           (a->write_index_corrupt != b->write_index_corrupt) +
           (a->read_index_corrupt != b->read_index_corrupt) +
           (a->configured_sink_usec != b->configured_sink_usec) +
           (a->configured_source_usec != b->configured_source_usec) +
           (a->since_underrun != b->since_underrun);
}

/*
 * What the client is told of the positions. It reads the structure by its
 * layout, and the layout is the one a client built with a 64-bit time
 * reads, on every architecture. While the hand-over file keeps a connected
 * stream off the device, corked or told to play, the client is told 0 for
 * the write position and 0 for the read position, and nothing else is
 * changed: the count of what was written stands, what was written is kept,
 * the playing field is the stream's own and no device is opened. Without
 * the file the client is told the positions as they are counted, with a
 * device and without one, and after a hand-over the played position is not
 * behind where it was when the hand-over began.
 *
 * With a hand-over file named and not there, the corked connect tries the
 * card, once. A stream whose last try found the card held by another
 * program is told 0 for both positions in the same way, from before the
 * fill, for as long as that stands: through a pause, while the file is
 * there, until a try finds the card no longer held or the stream has a
 * device. With no hand-over file named the connect tries nothing and a
 * held card is told with the count.
 */
static void
held_positions_cases(pa_context *context)
{
    static const float piece[8192];
    const int64_t one = (int64_t)sizeof(piece);
    const int64_t small = (int64_t)sizeof(dead_piece);
    pa_sample_spec spec = {PA_SAMPLE_FLOAT32LE, 44100, 2};
    pa_buffer_attr attr;
    pa_stream *stream;
    const pa_timing_info *told;
    unsigned opens, k;

    check("layout: the time stamp takes sixteen bytes", sizeof(((pa_timing_info *)0)->timestamp), 16);
    check("layout: sink_usec", offsetof(pa_timing_info, sink_usec), 24);
    check("layout: playing", offsetof(pa_timing_info, playing), 48);
    check("layout: write_index", offsetof(pa_timing_info, write_index), 56);
    check("layout: read_index", offsetof(pa_timing_info, read_index), 72);

    memset(&attr, 0xff, sizeof(attr));
    attr.tlength = 176400;
    attr.minreq = 7056;

    /* A start while the card is handed over, as Soloist makes it: the
     * stream is connected corked, filled, and then told to play. */
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    opens = open_calls;
    stream = pa_stream_new(context, "held start", &spec, NULL);
    check("held start: connect", pa_stream_connect_playback(stream, NULL, &attr, PA_STREAM_START_CORKED, NULL, NULL), 0);
    told = pa_stream_get_timing_info(stream);
    check("held start, nothing written: the write position told", told->write_index, 0);
    check("held start, nothing written: the read position told", told->read_index, 0);
    for (k = 0; k < 6; k++)
        check("held start: write", pa_stream_write(stream, piece, sizeof(piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("held start, filled: the write position told is 0", told->write_index, 0);
    check("held start, filled: the read position told is 0", told->read_index, 0);
    check("held start, filled: the playing field told is the stream's own", told->playing, stream->timing.playing);
    check("held start, filled: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    check("held start, filled: the count stands", stream->timing.write_index, 6 * one);
    check("held start, filled: what was written is kept", ring_readable(stream->rb), (size_t)(6 * one));
    run_operation(stream, cork_run, 0);
    told = pa_stream_get_timing_info(stream);
    check("held start, told to play: the write position told is 0", told->write_index, 0);
    check("held start, told to play: the read position told is 0", told->read_index, 0);
    check("held start, told to play: the playing field told is the stream's own", told->playing, stream->timing.playing);
    check("held start, told to play: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    check("held start, told to play: the count stands", stream->timing.write_index, 6 * one);
    check("held start, told to play: what was written is kept", ring_readable(stream->rb), (size_t)(6 * one));
    check("held start: the open of the device is not tried", open_calls - opens, 0);
    check("held start: the stream has no device", stream->pcm != NULL, 0);
    /* The file goes, and no device is open yet. */
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    told = pa_stream_get_timing_info(stream);
    check("held start, the file gone: the write position told is the count", told->write_index, 6 * one);
    check("held start, the file gone: the read position told is the count", told->read_index, stream->timing.read_index);
    check("held start, the file gone: nothing has been played", told->read_index, 0);
    check("held start: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    /* No file, and no other program holds the card: the connect tries the
     * card, once, and a corked stream that is filled is told what it has
     * written. (No device is opened in these tests: the try fails here as
     * for a device that is not there.) */
    opens = open_calls;
    stream = pa_stream_new(context, "free start", &spec, NULL);
    check("free start: connect", pa_stream_connect_playback(stream, NULL, &attr, PA_STREAM_START_CORKED, NULL, NULL), 0);
    check("free start: the connect tries the card once", open_calls - opens, 1);
    check("free start: nothing is tried again while the stream is corked", stream->acquire_ev != NULL, 0);
    for (k = 0; k < 6; k++)
        check("free start: write", pa_stream_write(stream, piece, sizeof(piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("free start, filled: the write position told is the count", told->write_index, 6 * one);
    check("free start, filled: the read position told", told->read_index, 0);
    check("free start, filled: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    check("free start, filled: the fill is no try", open_calls - opens, 1);
    check("free start: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    /* A start while another program holds the card, with a hand-over file
     * named and not there, as Soloist makes it: connected corked, corked
     * once more, filled, then told to play. The connect is the try that
     * finds the card held. From then on the client is told 0 for both
     * positions, corked and told to play, and nothing else is changed; a
     * pause between two tries leaves it so. No try is made while the
     * stream is corked; told to play, the stream waits as for any card
     * that is held. */
    open_error = -EBUSY;
    opens = open_calls;
    stream = pa_stream_new(context, "held card", &spec, NULL);
    check("held card: connect", pa_stream_connect_playback(stream, NULL, &attr, PA_STREAM_START_CORKED, NULL, NULL), 0);
    check("held card: the connect tries the card once", open_calls - opens, 1);
    check("held card: the stream has no device", stream->pcm != NULL, 0);
    check("held card: nothing is tried again while the stream is corked", stream->acquire_ev != NULL, 0);
    told = pa_stream_get_timing_info(stream);
    check("held card, nothing written: the write position told", told->write_index, 0);
    check("held card, nothing written: the read position told", told->read_index, 0);
    run_operation(stream, cork_run, 1);
    for (k = 0; k < 6; k++)
        check("held card: write", pa_stream_write(stream, piece, sizeof(piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("held card, filled: the write position told is 0", told->write_index, 0);
    check("held card, filled: the read position told is 0", told->read_index, 0);
    check("held card, filled: the playing field told is the stream's own", told->playing, stream->timing.playing);
    check("held card, filled: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    check("held card, filled: the count stands", stream->timing.write_index, 6 * one);
    check("held card, filled: what was written is kept", ring_readable(stream->rb), (size_t)(6 * one));
    check("held card, filled: neither the pause nor the fill is a try", open_calls - opens, 1);
    check("held card, filled: no timer is set", stream->acquire_ev != NULL, 0);
    run_operation(stream, cork_run, 0);
    check("held card, told to play: the card is tried once more", open_calls - opens, 2);
    check("held card, told to play: the first wait is set", wait_set(stream), 50);
    told = pa_stream_get_timing_info(stream);
    check("held card, told to play: the write position told is 0", told->write_index, 0);
    check("held card, told to play: the read position told is 0", told->read_index, 0);
    check("held card, told to play: the playing field told is the stream's own", told->playing, stream->timing.playing);
    check("held card, told to play: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    check("held card, told to play: the count stands", stream->timing.write_index, 6 * one);
    check("held card, told to play: what was written is kept", ring_readable(stream->rb), (size_t)(6 * one));
    /* Paused while it waits: no try is made, and what the last try found
     * stands. */
    run_operation(stream, cork_run, 1);
    check("held card, paused: the pause takes the timer away", stream->acquire_ev != NULL, 0);
    told = pa_stream_get_timing_info(stream);
    check("held card, paused: the write position told is 0", told->write_index, 0);
    check("held card, paused: the read position told is 0", told->read_index, 0);
    check("held card, paused: the pause is no try", open_calls - opens, 2);
    /* The hand-over file comes while the card is held: it is the file
     * that keeps the device closed, and no open is tried. */
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    run_operation(stream, cork_run, 0);
    told = pa_stream_get_timing_info(stream);
    check("held card, the file there: the write position told is 0", told->write_index, 0);
    check("held card, the file there: the read position told is 0", told->read_index, 0);
    check("held card, the file there: no open is tried", open_calls - opens, 2);
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    /* The other program has let go, and the next try does not find the
     * card held: the client is told the positions as they are counted. */
    open_error = -ENOENT;
    timer_due(context, stream);
    check("held card, let go: the timer is the try", open_calls - opens, 3);
    told = pa_stream_get_timing_info(stream);
    check("held card, let go: the write position told is the count", told->write_index, 6 * one);
    check("held card, let go: the read position told", told->read_index, 0);
    check("held card, let go: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    /* With a device the client is told the positions as they are counted,
     * whatever an earlier try found. */
    open_error = -EBUSY;
    timer_due(context, stream);
    told = pa_stream_get_timing_info(stream);
    check("held card, held again: the write position told is 0", told->write_index, 0);
    stream->pcm = (snd_pcm_t *)&pcm_token;
    told = pa_stream_get_timing_info(stream);
    check("held card, a device: the write position told is the count", told->write_index, 6 * one);
    stream->pcm = NULL;
    open_error = -ENOENT;
    check("held card: disconnect", pa_stream_disconnect(stream), 0);
    check("held card, disconnected: what the last try found still stands", stream->card_busy, 1);
    told = pa_stream_get_timing_info(stream);
    check("held card, disconnected: the client is told the positions as they are counted", told == &stream->timing, 1);
    pa_stream_unref(stream);
    closes_done();

    /* No hand-over file is named. The connect tries nothing, and a card
     * that another program holds when the stream is told to play is told
     * with the count: nobody has said that the card comes back. */
    unsetenv("APULSE_YIELD_PATH");
    open_error = -EBUSY;
    opens = open_calls;
    stream = pa_stream_new(context, "held card, no file named", &spec, NULL);
    check("no file named: connect", pa_stream_connect_playback(stream, NULL, &attr, PA_STREAM_START_CORKED, NULL, NULL), 0);
    check("no file named: the connect does not try the card", open_calls - opens, 0);
    for (k = 0; k < 6; k++)
        check("no file named: write", pa_stream_write(stream, piece, sizeof(piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("no file named, filled: the write position told is the count", told->write_index, 6 * one);
    check("no file named, filled: the read position told", told->read_index, 0);
    run_operation(stream, cork_run, 0);
    check("no file named, told to play: the card is tried once", open_calls - opens, 1);
    check("no file named, told to play: the first wait is set", wait_set(stream), 50);
    told = pa_stream_get_timing_info(stream);
    check("no file named, told to play: the write position told is the count", told->write_index, 6 * one);
    check("no file named, told to play: the read position told", told->read_index, 0);
    check("no file named, told to play: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    open_error = -ENOENT;
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    check("no file named: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    /* A paused stream whose device is found in error when it is emptied
     * for the next fill, with a hand-over file named and not there. The
     * card is tried at that flush, so whose it is is known before the
     * fill. Another program holds it: the client is told 0 for both
     * positions from the first piece of the fill on, and not the count
     * while it fills the stream and 0 once a timer has tried the card. */
    stream = playing_stream(context, "in error at the flush, the card held");
    check("in error at the flush, held: the stream that played did not find the card held", stream->card_busy, 0);
    open_error = -EBUSY;
    run_operation(stream, cork_run, 1);
    opens = open_calls;
    pcm_avail = -EIO;
    keep_begin(context);
    run_operation(stream, flush_run, 0);
    keep_end(context);
    pcm_avail = 0;
    run_deferred(context);
    closes_done();
    check("in error at the flush, held: the stream has no device", stream->pcm != NULL, 0);
    check("in error at the flush, held: the card was tried before the fill", open_calls - opens, 1);
    told = pa_stream_get_timing_info(stream);
    check("in error at the flush, held, nothing written: the write position told", told->write_index, 0);
    for (k = 0; k < 6; k++)
    {
        check("in error at the flush, held: write", pa_stream_write(stream, piece, sizeof(piece), NULL, 0, PA_SEEK_RELATIVE), 0);
        told = pa_stream_get_timing_info(stream);
        check("in error at the flush, held: at each piece the write position told is 0", told->write_index, 0);
        check("in error at the flush, held: at each piece the read position told is 0", told->read_index, 0);
    }
    check("in error at the flush, held, filled: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    check("in error at the flush, held, filled: the count stands", stream->timing.write_index, 6 * one);
    check("in error at the flush, held, filled: what was written is kept", ring_readable(stream->rb), (size_t)(6 * one));
    check("in error at the flush, held, filled: the fill is no try", open_calls - opens, 1);
    timer_due(context, stream);
    told = pa_stream_get_timing_info(stream);
    check("in error at the flush, held, a timer due: the write position told is 0", told->write_index, 0);
    run_operation(stream, cork_run, 0);
    told = pa_stream_get_timing_info(stream);
    check("in error at the flush, held, told to play: the write position told is 0", told->write_index, 0);
    check("in error at the flush, held, told to play: the read position told is 0", told->read_index, 0);
    check("in error at the flush, held, told to play: the count stands", stream->timing.write_index, 6 * one);
    open_error = -ENOENT;
    check("in error at the flush, held: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    /* The same with no other program on the card: the try at the flush
     * does not find it held, and the fill is told what it has written.
     * (No device is opened in these tests: the try fails here as for a
     * device that is not there.) */
    stream = playing_stream(context, "in error at the flush, the card not held");
    run_operation(stream, cork_run, 1);
    opens = open_calls;
    pcm_avail = -EIO;
    keep_begin(context);
    run_operation(stream, flush_run, 0);
    keep_end(context);
    pcm_avail = 0;
    run_deferred(context);
    closes_done();
    check("in error at the flush, not held: the card was tried before the fill", open_calls - opens, 1);
    for (k = 0; k < 6; k++)
        check("in error at the flush, not held: write", pa_stream_write(stream, piece, sizeof(piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("in error at the flush, not held, filled: the write position told is the count", told->write_index, 6 * one);
    check("in error at the flush, not held, filled: the read position told", told->read_index, 0);
    check("in error at the flush, not held, filled: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    check("in error at the flush, not held: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    /* A stream that plays is told the positions as they are counted. The
     * file comes: the device is given up, what the library held is dropped
     * and the write position is brought back to where the sound stopped,
     * as at every hand-over, and the client is told 0 for both. */
    stream = playing_stream(context, "handed over while it plays");
    told = pa_stream_get_timing_info(stream);
    check("playing: the write position told is the count", told->write_index, small);
    check("playing: the read position told is the count", told->read_index, small / 2);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    told = pa_stream_get_timing_info(stream);
    closes_done();
    check("handed over: the device is closed", stream->pcm != NULL, 0);
    check("handed over: the write position told is 0", told->write_index, 0);
    check("handed over: the read position told is 0", told->read_index, 0);
    check("handed over: nothing else told differs", differ_beside_the_positions(told, &stream->timing), 0);
    check("handed over: the played position stands where the sound stopped", stream->timing.read_index, small / 2);
    check("handed over: the write position stands there too", stream->timing.write_index, small / 2);
    /* The file goes. */
    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    told = pa_stream_get_timing_info(stream);
    check("handed over, the file gone: the read position told is where the sound stopped", told->read_index, small / 2);
    check("handed over, the file gone: the write position told is the count", told->write_index, small / 2);
    check("handed over: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
}

static pthread_mutex_t watch_lock = PTHREAD_MUTEX_INITIALIZER;
static struct timeval watch_when;
static int watch_on;
static unsigned watch_polls;
static unsigned watch_early;
static unsigned watch_fired;

/*
 * A poll of the loop that the test holds on its way back. A client calls
 * while the loop is in its poll, and the loop makes what was called for
 * after the poll and before it tells the events what the poll found. The
 * poll that finds the descriptor ready is held until the test lets it go,
 * and the loop's next poll says that the turn after it is over.
 */
#define HOLD_OFF 0
#define HOLD_SET 1
#define HOLD_HELD 2
#define HOLD_LET_GO 3
#define HOLD_TURNED 4
static int hold_state;
static int hold_fd = -1;
/* A descriptor that reports an error once, in the next poll that carries
 * it and whatever it is polled for, as the descriptor of a device does that
 * has played out and stopped. The loop's next poll after that one says that
 * the turn of the error is over. */
static int error_fd = -1;

/* poll() itself fails for as long as this is set, as it does where the
 * system is out of memory or the files it may look at are too few. */
static int poll_fails;
static int polls_failed;

int __real_poll(struct pollfd *fds, nfds_t nfds, int timeout);

int __wrap_poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    struct timeval now;
    nfds_t k;
    int found, error;

    if (__atomic_load_n(&poll_fails, __ATOMIC_ACQUIRE))
    {
        __atomic_add_fetch(&polls_failed, 1, __ATOMIC_RELAXED);
        for (k = 0; k < nfds; k++)
            fds[k].revents = POLLIN | POLLOUT;
        errno = ENOMEM;
        return -1;
    }
    pthread_mutex_lock(&watch_lock);
    if (watch_on && !watch_fired)
    {
        gettimeofday(&now, NULL);
        watch_polls++;
        if (timeout == 0 && timercmp(&now, &watch_when, <))
            watch_early++;
    }
    if (hold_state == HOLD_LET_GO)
        hold_state = HOLD_TURNED;
    pthread_mutex_unlock(&watch_lock);
    found = __real_poll(fds, nfds, timeout);
    error = errno;
    pthread_mutex_lock(&watch_lock);
    for (k = 0; found >= 0 && k < nfds; k++)
    {
        if (error_fd >= 0 && fds[k].fd == error_fd)
        {
            if (!fds[k].revents)
                found++;
            fds[k].revents |= POLLERR;
            error_fd = -1;
            hold_state = HOLD_LET_GO;
        }
        if (hold_state == HOLD_SET && fds[k].fd == hold_fd && (fds[k].revents & POLLIN))
            hold_state = HOLD_HELD;
    }
    while (hold_state == HOLD_HELD)
    {
        pthread_mutex_unlock(&watch_lock);
        sched_yield();
        pthread_mutex_lock(&watch_lock);
    }
    pthread_mutex_unlock(&watch_lock);
    errno = error;
    return found;
}

/*
 * A build that fortifies calls poll() by this name wherever the compiler
 * knows the size of the array, as the compiler of Ubuntu 22.04 does for the
 * loop's own call. It is the same call and is watched the same way.
 */
int __wrap___poll_chk(struct pollfd *fds, nfds_t nfds, int timeout, size_t size)
{
    (void)size;
    return __wrap_poll(fds, nfds, timeout);
}

static void
watched_timer(pa_mainloop_api *api, pa_time_event *event, const struct timeval *tv,
              void *userdata)
{
    (void)tv;
    (void)userdata;
    pthread_mutex_lock(&watch_lock);
    watch_fired = 1;
    pthread_mutex_unlock(&watch_lock);
    api->time_free(event);
}

/*
 * The loop sleeps until its next timer is due. poll() takes whole
 * milliseconds: for the last part of one the loop must ask for a wait of a
 * millisecond and not for none, or it turns without a pause until the
 * timer is due. Twenty timers are set here, each 30 ms and a part of a
 * millisecond ahead, with the loop running as it runs under Soloist.
 */
static void
loop_timer_cases(pa_threaded_mainloop *mainloop, pa_context *context)
{
    const struct timespec step = {0, 2 * 1000 * 1000};
    pa_mainloop_api *api = context->api;
    unsigned round, waited, fired, all_fired = 0, polls = 0, early = 0;

    check("loop timer: the loop starts", pa_threaded_mainloop_start(mainloop), 0);
    for (round = 0; round < 20; round++)
    {
        pa_threaded_mainloop_lock(mainloop);
        pthread_mutex_lock(&watch_lock);
        gettimeofday(&watch_when, NULL);
        watch_when.tv_usec += 30000 + 50 * (long)round;
        if (watch_when.tv_usec >= 1000000)
        {
            watch_when.tv_sec++;
            watch_when.tv_usec -= 1000000;
        }
        watch_polls = 0;
        watch_early = 0;
        watch_fired = 0;
        watch_on = 1;
        pthread_mutex_unlock(&watch_lock);
        api->time_new(api, &watch_when, watched_timer, NULL);
        pa_threaded_mainloop_unlock(mainloop);
        for (waited = 0, fired = 0; !fired && waited < 3000; waited += 2)
        {
            nanosleep(&step, NULL);
            pthread_mutex_lock(&watch_lock);
            fired = watch_fired;
            pthread_mutex_unlock(&watch_lock);
        }
        pthread_mutex_lock(&watch_lock);
        watch_on = 0;
        all_fired += watch_fired;
        polls += watch_polls;
        early += watch_early;
        pthread_mutex_unlock(&watch_lock);
    }
    pa_threaded_mainloop_stop(mainloop);
    check("loop timer: each of the twenty timers came due", all_fired, 20);
    check("loop timer: the loop was seen to wait for them", polls >= 20, 1);
    check("loop timer: no turn without a wait while a timer was still ahead", early, 0);
    printf("loop timer: %u calls of poll for twenty timers, %u of them without a wait before the timer was due\n", polls, early);
}

/*
 * A device that ran empty is recovered the same way whatever emptied it,
 * and the library says which it was, because only one of the three is its
 * own lateness. The stream was paused and flushed, and the device was owed
 * nothing more. Or the client had written nothing more. Or the device was
 * being given audio, or silence, and ran empty all the same: an underrun.
 *
 * The reason stands from the moment the library stops giving until the
 * device takes frames again. A device may be found empty only when it is
 * next asked for room, and by then the stream plays again and holds audio.
 */
static const char *
found_by_the_poll(pa_context *context, pa_stream *stream)
{
    said_begin();
    keep_begin(context);
    shim_stream_poll_error(stream);
    keep_end(context);
    return said_end();
}

/* The device is asked for room, as the loop asks it when it may write. */
static const char *
found_by_the_question(pa_context *context, pa_stream *stream)
{
    said_begin();
    keep_begin(context);
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    keep_end(context);
    return said_end();
}

/* The device has played all it was given and has stopped. */
static void
device_ran_empty(void)
{
    pcm_state = SND_PCM_STATE_XRUN;
    delay_error = -EPIPE;
    avail_after_prepare = 1024;
}

/* The device runs, as one does that was written to. */
static void
device_runs(void)
{
    pcm_state = SND_PCM_STATE_RUNNING;
    delay_error = 0;
    pcm_delay = 0;
}

/* The stream of playing_stream(), with the call its first write left made. */
static pa_stream *
ran_empty_stream(pa_context *context, const char *name)
{
    pa_stream *stream;

    keep_begin(context);
    stream = playing_stream(context, name);
    keep_end(context);
    run_deferred(context);
    return stream;
}

static void
ran_empty_end(pa_context *context, pa_stream *stream)
{
    run_deferred(context);
    avail_after_prepare = -1;
    device_runs();
    pcm_avail = 1024;
    check("ran empty: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
}

static void
ran_empty_cases(pa_context *context)
{
    const size_t piece = sizeof(dead_piece);
    pa_stream *stream;
    const char *said;
    unsigned frames;

    /* Paused and flushed, as Soloist does when playback moves away and
     * before the next track: the device is given nothing more, plays out
     * what it holds and stops. The poll reports it. */
    stream = ran_empty_stream(context, "ran empty: paused and flushed");
    run_operation(stream, cork_run, 1);
    run_operation(stream, flush_run, 0);
    device_ran_empty();
    said = found_by_the_poll(context, stream);
    check("paused and flushed: the poll's line", lines_with(said, "poll error, pcm XRUN"), 1);
    check("paused and flushed: said so",
          lines_with(said, "pcm ran empty: the stream was paused and flushed, the device was given nothing more"), 1);
    check("paused and flushed: not the client's", lines_with(said, "the client had written nothing more"), 0);
    check("paused and flushed: not an underrun", lines_with(said, "pcm underrun"), 0);
    check("paused and flushed: the device is prepared", pcm_state, SND_PCM_STATE_PREPARED);

    /* The reason does not outlive the frames the device takes next. The
     * stream is filled and told to play, the device takes a period and
     * runs, and runs empty with audio held for it: an underrun. */
    run_deferred(context);
    check("after the recovery: the fill", pa_stream_write(stream, dead_piece, piece, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_begin(context);
    run_operation(stream, cork_run, 0);
    keep_end(context);
    frames = writei_frames;
    run_deferred(context);
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("after the recovery: the device took a period", writei_frames - frames, 1024);
    device_runs();
    device_ran_empty();
    said = found_by_the_poll(context, stream);
    check("after the recovery: an underrun, with what was held",
          lines_with(said, "pcm underrun: the device ran empty while the library was feeding it (ring=8192 bytes, paused=0)"), 1);
    check("after the recovery: the pause is not said again", lines_with(said, "pcm ran empty"), 0);
    ran_empty_end(context, stream);

    /* Paused and flushed, then filled and told to play before anything
     * asked the device: the question of room is what finds it empty. The
     * stream plays and holds audio by then, and it was the pause all the
     * same. */
    stream = ran_empty_stream(context, "ran empty: found at the next write");
    run_operation(stream, cork_run, 1);
    run_operation(stream, flush_run, 0);
    device_ran_empty();
    pcm_avail = -EPIPE;
    check("found at the next write: the fill", pa_stream_write(stream, dead_piece, piece, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_begin(context);
    run_operation(stream, cork_run, 0);
    keep_end(context);
    run_deferred(context);
    said = found_by_the_question(context, stream);
    check("found at the next write: the question's line", lines_with(said, "avail Broken pipe"), 1);
    check("found at the next write: it was the pause",
          lines_with(said, "pcm ran empty: the stream was paused and flushed, the device was given nothing more"), 1);
    check("found at the next write: not an underrun", lines_with(said, "pcm underrun"), 0);
    ran_empty_end(context, stream);

    /* The stream plays and the client writes nothing more: the device is
     * given the last of what the library holds and plays it out. */
    stream = ran_empty_stream(context, "ran empty: the client wrote nothing more");
    pcm_avail = 1024;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("nothing more written: the library holds nothing", ring_readable(stream->rb), 0);
    device_ran_empty();
    said = found_by_the_poll(context, stream);
    check("nothing more written: said so",
          lines_with(said, "pcm ran empty: the client had written nothing more for it"), 1);
    check("nothing more written: not the pause", lines_with(said, "paused and flushed"), 0);
    check("nothing more written: not an underrun", lines_with(said, "pcm underrun"), 0);
    ran_empty_end(context, stream);

    /* The same, and the client writes again before anything asked the
     * device: found by the question of room, with audio held. */
    stream = ran_empty_stream(context, "ran empty: the client wrote too late");
    pcm_avail = 1024;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    device_ran_empty();
    pcm_avail = -EPIPE;
    keep_begin(context);
    check("written too late: the write", pa_stream_write(stream, dead_piece, piece, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    run_deferred(context);
    said = found_by_the_question(context, stream);
    check("written too late: the question's line", lines_with(said, "avail Broken pipe"), 1);
    check("written too late: the client had written nothing more",
          lines_with(said, "pcm ran empty: the client had written nothing more for it"), 1);
    check("written too late: not an underrun", lines_with(said, "pcm underrun"), 0);
    ran_empty_end(context, stream);

    /* A flush of a stream that plays empties what the library holds: the
     * device plays out, and nothing is written. */
    stream = ran_empty_stream(context, "ran empty: flushed while playing");
    run_operation(stream, flush_run, 0);
    device_ran_empty();
    said = found_by_the_poll(context, stream);
    check("flushed while playing: the client had written nothing more",
          lines_with(said, "pcm ran empty: the client had written nothing more for it"), 1);
    check("flushed while playing: not the pause", lines_with(said, "paused and flushed"), 0);
    check("flushed while playing: not an underrun", lines_with(said, "pcm underrun"), 0);
    ran_empty_end(context, stream);

    /* The stream plays and holds audio, the device was given a period of
     * it and runs empty: the library did not come in time. */
    stream = ran_empty_stream(context, "ran empty: an underrun");
    device_ran_empty();
    said = found_by_the_poll(context, stream);
    check("underrun: said so, with what was held",
          lines_with(said, "pcm underrun: the device ran empty while the library was feeding it (ring=8192 bytes, paused=0)"), 1);
    check("underrun: nothing of a device that was given nothing", lines_with(said, "pcm ran empty"), 0);
    ran_empty_end(context, stream);

    /* Paused and not flushed, the running device is fed silence. The ring
     * ran dry before the pause, and the silence the device then took ends
     * that: empty after it, it is an underrun of a paused stream. */
    stream = ran_empty_stream(context, "ran empty: fed silence");
    pcm_avail = 1024;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("fed silence: the library holds nothing", ring_readable(stream->rb), 0);
    run_operation(stream, cork_run, 1);
    frames = writei_frames;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("fed silence: the paused stream gives the device a period", writei_frames - frames, 1024);
    device_ran_empty();
    said = found_by_the_poll(context, stream);
    check("fed silence: an underrun of a paused stream",
          lines_with(said, "pcm underrun: the device ran empty while the library was feeding it (ring=0 bytes, paused=1)"), 1);
    check("fed silence: nothing of a device that was given nothing", lines_with(said, "pcm ran empty"), 0);
    ran_empty_end(context, stream);

    /* The client had written nothing more, and writes again while the
     * device still plays what it holds: the feeding has begun again in
     * time. The device takes nothing yet, having no room, and runs empty
     * before the library has written to it: that is the library's
     * lateness, with the client's audio held. */
    stream = ran_empty_stream(context, "ran empty: refilled in time");
    pcm_avail = 1024;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("refilled in time: the library held nothing", ring_readable(stream->rb), 0);
    pcm_avail = 0;
    keep_begin(context);
    check("refilled in time: the write", pa_stream_write(stream, dead_piece, piece, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    run_deferred(context);
    device_ran_empty();
    said = found_by_the_poll(context, stream);
    check("refilled in time: an underrun, with what was held",
          lines_with(said, "pcm underrun: the device ran empty while the library was feeding it (ring=16384 bytes, paused=0)"), 1);
    check("refilled in time: not the client's", lines_with(said, "pcm ran empty"), 0);
    ran_empty_end(context, stream);

    /* Paused and flushed, then filled and told to play while the device
     * still plays what it holds: the same. Empty after that, it was not
     * the pause. */
    stream = ran_empty_stream(context, "ran empty: told to play in time");
    run_operation(stream, cork_run, 1);
    run_operation(stream, flush_run, 0);
    pcm_avail = 0;
    check("told to play in time: the fill", pa_stream_write(stream, dead_piece, piece, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_begin(context);
    run_operation(stream, cork_run, 0);
    keep_end(context);
    run_deferred(context);
    device_ran_empty();
    said = found_by_the_poll(context, stream);
    check("told to play in time: an underrun, with what was held",
          lines_with(said, "pcm underrun: the device ran empty while the library was feeding it (ring=16384 bytes, paused=0)"), 1);
    check("told to play in time: not the pause", lines_with(said, "pcm ran empty"), 0);
    ran_empty_end(context, stream);

    /* A device in another error has not run empty, and nothing is said of
     * that: the poll's line names its state. */
    stream = ran_empty_stream(context, "ran empty: another error");
    pcm_state = SND_PCM_STATE_SUSPENDED;
    avail_after_prepare = 1024;
    said = found_by_the_poll(context, stream);
    check("another error: the poll's line", lines_with(said, "poll error, pcm SUSPENDED"), 1);
    check("another error: nothing of running empty", lines_with(said, "pcm ran empty"), 0);
    check("another error: nothing of an underrun", lines_with(said, "pcm underrun"), 0);
    ran_empty_end(context, stream);
}

/* The next poll of the loop that finds the descriptor ready is held. */
static void
hold_next_ready(int fd)
{
    pthread_mutex_lock(&watch_lock);
    hold_fd = fd;
    hold_state = HOLD_SET;
    pthread_mutex_unlock(&watch_lock);
}

static void
hold_let_go(void)
{
    pthread_mutex_lock(&watch_lock);
    if (hold_state == HOLD_HELD)
        hold_state = HOLD_LET_GO;
    pthread_mutex_unlock(&watch_lock);
}

static void
hold_off(void)
{
    pthread_mutex_lock(&watch_lock);
    hold_state = HOLD_OFF;
    hold_fd = -1;
    error_fd = -1;
    pthread_mutex_unlock(&watch_lock);
}

/* The descriptor reports an error in the next poll that carries it. */
static void
error_in_next_poll(int fd)
{
    pthread_mutex_lock(&watch_lock);
    hold_state = HOLD_OFF;
    error_fd = fd;
    pthread_mutex_unlock(&watch_lock);
}

/* Whether the loop comes there, waited for two seconds at most. */
static int
hold_reaches(int state)
{
    const struct timespec step = {0, 1000 * 1000};
    unsigned waited;
    int there = 0;

    for (waited = 0; !there && waited < 2000; waited++)
    {
        pthread_mutex_lock(&watch_lock);
        there = hold_state == state;
        pthread_mutex_unlock(&watch_lock);
        if (!there)
            nanosleep(&step, NULL);
    }
    return there;
}

static unsigned plain_told;

/* The callback of a plain descriptor. Nothing reads its pipe, so it stays
 * ready: told once, the event asks for nothing more. */
static void
plain_ready(pa_mainloop_api *api, pa_io_event *event, int fd,
            pa_io_event_flags_t events, void *userdata)
{
    (void)fd;
    (void)events;
    (void)userdata;
    plain_told++;
    api->io_enable(event, PA_IO_EVENT_NULL);
}

/*
 * What the loop tells an event goes by what the event asks for when it is
 * told, not by what it asked for when the poll was made. A client calls
 * while the loop is in its poll, and the loop makes those calls after the
 * poll and before it tells the events what the poll found: a call that
 * turns an event off comes between the two. Soloist pauses and flushes a
 * stream that way. The device that poll had found ready was then given one
 * more turn of silence, which it was not owed, and when it was found empty
 * it read as a device the library had been feeding.
 */
static void
turned_off_cases(pa_threaded_mainloop *mainloop, pa_context *context)
{
    static const int16_t samples[64];
    const struct timespec step = {0, 1000 * 1000};
    pa_mainloop_api *api = context->api;
    pa_stream *stream = new_stream(context, PA_SAMPLE_S16LE, 44100, 2);
    pa_io_event *event;
    const char *said;
    int tick[2], tock[2];
    unsigned frames, told, now, waited;

    /* One tick that nothing takes: the device's descriptor stays ready. */
    check("turned off: pipe", pipe(tick), 0);
    check("turned off: tick", write(tick[1], "t", 1), 1);
    stream->alsa_fmt = client_format(stream->ss.format);
    stream->alsa_fs = shim_alsa_frame_size(stream->alsa_fmt, stream->ss.channels);
    stream->io_buf_bytes = sizeof(samples);
    stream->io_buf = calloc(1, sizeof(samples));
    stream->period = 8;
    pcm_avail = 8;
    writei_frame_size = stream->alsa_fs;
    device_descriptor(context, stream, tick[0]);

    /* The stream plays and the poll finds its device ready. Before the loop
     * has told the stream, the client pauses and flushes it. */
    hold_next_ready(tick[0]);
    check("turned off: the loop starts", pa_threaded_mainloop_start(mainloop), 0);
    check("turned off: the poll found the device ready", hold_reaches(HOLD_HELD), 1);
    pa_threaded_mainloop_lock(mainloop);
    frames = writei_frames;
    pa_operation_unref(pa_stream_cork(stream, 1, NULL, NULL));
    pa_operation_unref(pa_stream_flush(stream, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    hold_let_go();
    check("turned off: the loop made its turn", hold_reaches(HOLD_TURNED), 1);

    pa_threaded_mainloop_lock(mainloop);
    check("paused and flushed in the poll: the stream is paused", stream->paused, 1);
    check("paused and flushed in the poll: the device is no longer polled", stream->ioe->events, PA_IO_EVENT_NULL);
    check("paused and flushed in the poll: the device is given nothing more", writei_frames - frames, 0);

    /* The device plays out what it holds and stops. Its descriptor reports
     * that whatever it is polled for, and the loop tells the stream. */
    device_ran_empty();
    said_begin();
    error_in_next_poll(tick[0]);
    pa_threaded_mainloop_unlock(mainloop);
    check("turned off: the loop made the turn of the error", hold_reaches(HOLD_TURNED), 1);
    pa_threaded_mainloop_lock(mainloop);
    said = said_end();
    check("the device stopped: the stream is told, though its device is not polled", lines_with(said, "poll error, pcm XRUN"), 1);
    check("the device stopped: it was the pause",
          lines_with(said, "pcm ran empty: the stream was paused and flushed, the device was given nothing more"), 1);
    check("the device stopped: not an underrun", lines_with(said, "pcm underrun"), 0);
    check("the device stopped: it is prepared", pcm_state, SND_PCM_STATE_PREPARED);
    check("the device stopped: it is still given nothing", writei_frames - frames, 0);

    /* The stream is filled and told to play, and the device runs. The poll
     * finds it ready again, and this time the client flushes the stream
     * that plays. Nothing is held for the device, and it is not asked: no
     * wait for an underflow is set, as none is by a flush at any other
     * moment. */
    device_runs();
    pcm_avail = 8;
    underflows = 0;
    pa_stream_set_underflow_callback(stream, underflow, NULL);
    check("turned off: the fill", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    hold_next_ready(tick[0]);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    check("turned off: the poll found the playing stream's device ready", hold_reaches(HOLD_HELD), 1);
    pa_threaded_mainloop_lock(mainloop);
    pa_operation_unref(pa_stream_flush(stream, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    hold_let_go();
    check("turned off: the loop made the turn of the flush", hold_reaches(HOLD_TURNED), 1);
    pa_threaded_mainloop_lock(mainloop);
    check("flushed while playing, in the poll: the stream plays", stream->paused, 0);
    check("flushed while playing, in the poll: nothing is held for the device", ring_readable(stream->rb), 0);
    check("flushed while playing, in the poll: the device is no longer polled", stream->ioe->events, PA_IO_EVENT_NULL);
    check("flushed while playing, in the poll: no wait for an underflow is set",
          (stream->underflow_ev != NULL) + underflows, 0);
    stream_detach_io(stream);
    pa_threaded_mainloop_unlock(mainloop);

    /* The same for the event of a plain descriptor, as a client may set one
     * on the library's loop: turned off in the poll that found it ready, it
     * is told nothing, and asked for again it is told. */
    check("turned off: second pipe", pipe(tock), 0);
    check("turned off: second tick", write(tock[1], "t", 1), 1);
    pa_threaded_mainloop_lock(mainloop);
    hold_next_ready(tock[0]);
    event = api->io_new(api, tock[0], PA_IO_EVENT_INPUT, plain_ready, NULL);
    pa_threaded_mainloop_unlock(mainloop);
    check("a descriptor: the poll found it ready", hold_reaches(HOLD_HELD), 1);
    pa_threaded_mainloop_lock(mainloop);
    api->io_enable(event, PA_IO_EVENT_NULL);
    pa_threaded_mainloop_unlock(mainloop);
    hold_let_go();
    check("a descriptor: the loop made its turn", hold_reaches(HOLD_TURNED), 1);
    pa_threaded_mainloop_lock(mainloop);
    check("a descriptor turned off in the poll: it is told nothing", plain_told, 0);
    told = plain_told;
    api->io_enable(event, PA_IO_EVENT_INPUT);
    pa_threaded_mainloop_unlock(mainloop);
    for (waited = 0, now = told; now == told && waited < 2000; waited++)
    {
        nanosleep(&step, NULL);
        pa_threaded_mainloop_lock(mainloop);
        now = plain_told;
        pa_threaded_mainloop_unlock(mainloop);
    }
    pa_threaded_mainloop_lock(mainloop);
    check("a descriptor asked for again: it is told", plain_told - told, 1);
    api->io_free(event);
    pa_threaded_mainloop_unlock(mainloop);

    hold_off();
    pa_threaded_mainloop_stop(mainloop);
    writei_frame_size = 0;
    avail_after_prepare = -1;
    close(tick[0]);
    close(tick[1]);
    close(tock[0]);
    close(tock[1]);
    free_stream(stream);
}

/*
 * The lookup before an open searches ALSA's configuration. An update may
 * free the tree it replaces, so the lookup searches a tree it holds, where
 * alsa-lib hands one out held, and lets it go on every way out. An older
 * alsa-lib has no such call: there the lookup goes by the global tree
 * after an update, as before. Both ways are run: this program is built a
 * second time without the stand-ins of the two calls.
 */
static void
config_held_cases(void)
{
    char said[256];

    check("lookup: the device is found", stream_look_up_device("default", said, sizeof(said)), 0);
    search_error = -ENOENT;
    check("lookup: a device that is not found", stream_look_up_device("default", said, sizeof(said)), -ENOENT);
    search_error = 0;
    check("lookup: each search is made", searches, 2);
#ifndef SHIM_TEST_OLD_ALSA
    check("lookup: each search had the tree handed out held", config_held, 2);
    check("lookup: each search ran on the tree that was held", searches_on_held, 2);
    check("lookup: the tree is let go on every way out", config_let_go, 2);
    check("lookup: the global tree is not gone by", config_updates, 0);
    held_error = -ENOMEM;
    check("lookup: no tree handed out: the error is told", stream_look_up_device("default", said, sizeof(said)), -ENOMEM);
    held_error = 0;
    check("lookup: no tree handed out: nothing is searched", searches, 2);
    check("lookup: no tree handed out: nothing is let go", config_let_go, 2);
#else
    check("older alsa-lib: no tree is handed out held", config_held, 0);
    check("older alsa-lib: the configuration is updated before each search", config_updates, 2);
    check("older alsa-lib: nothing is let go", config_let_go, 0);
#endif
}

/*
 * A call to the device that a signal interrupts has done nothing, and the
 * device is as it was: the library makes the call again. The device plays on
 * with what it holds. It is not prepared, which would throw that away, and
 * not opened again, and the client is told what it would have been told.
 */
static void
interrupted_cases(pa_context *context)
{
    const size_t one = sizeof(dead_piece);
    const size_t fs = 2 * sizeof(float);
    pa_stream *stream;
    unsigned frames, prepares, closes;
    int64_t told;
    size_t held;

    keep_begin(context);
    stream = playing_stream(context, "interrupted");
    check("write", pa_stream_write(stream, dead_piece, one, NULL, 0, PA_SEEK_RELATIVE), 0);
    keep_end(context);
    pcm_state = SND_PCM_STATE_RUNNING;
    pcm_avail = 64;
    prepares = prepare_calls;
    closes = close_calls;
    held = ring_readable(stream->rb);

    frames = writei_frames;
    writei_interrupted = 2;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("write interrupted: it was", writei_interrupted, 0);
    check("write interrupted: the device is not prepared", prepare_calls - prepares, 0);
    check("write interrupted: the device is given it once", writei_frames - frames, 64);
    check("write interrupted: the library lets go of it once", held - ring_readable(stream->rb), 64 * fs);

    frames = writei_frames;
    avail_interrupted = 2;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("room interrupted: it was", avail_interrupted, 0);
    check("room interrupted: the device is not prepared", prepare_calls - prepares, 0);
    check("room interrupted: the device is written to", writei_frames - frames, 64);

    /* The position: a running device that does not say what it holds is
     * taken to hold nothing, and that is not what an interruption says. */
    pcm_delay = 128;
    shim_stream_update_timing(stream);
    told = stream->timing.read_index;
    delay_interrupted = 2;
    shim_stream_update_timing(stream);
    check("position interrupted: it was", delay_interrupted, 0);
    check("position interrupted: the client is told the same", stream->timing.read_index, told);

    /* A flush asks the device too, to see whether it is dead. */
    avail_interrupted = 2;
    run_operation(stream, flush_run, 0);
    check("flush interrupted: it was", avail_interrupted, 0);
    check("flush interrupted: the device is not given up", stream->reopen_due, 0);

    /* Paused, a device that runs is kept fed with silence. */
    run_operation(stream, cork_run, 1);
    pcm_state = SND_PCM_STATE_RUNNING;
    writei_interrupted = 2;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("silence interrupted: it was", writei_interrupted, 0);
    check("silence interrupted: the device is not prepared", prepare_calls - prepares, 0);

    /* A device that ran empty is prepared, and is the same device after. */
    pcm_state = SND_PCM_STATE_XRUN;
    prepare_interrupted = 2;
    check("prepare interrupted: the device is recovered", stream_prepare(stream), 0);
    check("prepare interrupted: it was", prepare_interrupted, 0);
    check("prepare interrupted: it was prepared once", prepare_calls - prepares, 1);

    /* One that answers so whatever it is asked has failed: the library does
     * not ask for ever, and takes the device away. */
    avail_interrupted = 1000;
    prepare_interrupted = 1000;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("always interrupted: the device is given up", stream->reopen_due, 1);
    check("always interrupted: it was asked a few times", avail_interrupted > 900 && prepare_interrupted > 900, 1);
    avail_interrupted = 0;
    prepare_interrupted = 0;

    closes_done();
    check("the device was not closed before", close_calls - closes, 0);
    check("disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
}

static unsigned gone_told;

/* In the place of the stream's own callback: who tells the event, and when. */
static void
gone_ready(pa_mainloop_api *api, pa_io_event *event, int fd,
           pa_io_event_flags_t events, void *userdata)
{
    (void)api;
    (void)event;
    (void)fd;
    (void)events;
    (void)userdata;
    gone_told++;
}

/* A client that gives its stream up when it is told that it ran dry, and
 * begins another event in its place. */
static pa_io_event *in_its_place;

static void
gives_up(pa_stream *stream, void *userdata)
{
    const int *other = userdata;
    pa_mainloop_api *api = stream->c->api;

    underflows++;
    pa_stream_disconnect(stream);
    in_its_place = api->io_new(api, *other, PA_IO_EVENT_INPUT, gone_ready, NULL);
}

/*
 * The device of a stream reports an error, and a prepare leaves it dead: the
 * client is told of the underflow, and gives the stream up in that call. The
 * event of the device goes with the stream. The loop was about to tell it of
 * the error, and must not: neither the event that is gone nor one that was
 * made meanwhile and may be where that one was.
 */
static void
given_up_cases(pa_threaded_mainloop *mainloop, pa_context *context)
{
    pa_stream *stream = new_stream(context, PA_SAMPLE_S16LE, 44100, 2);
    int tick[2], other[2];

    check("given up: pipe", pipe(tick), 0);
    check("given up: second pipe", pipe(other), 0);
    check("given up: tick", write(tick[1], "t", 1), 1);
    device_descriptor(context, stream, tick[0]);
    stream->ioe->cb = gone_ready;
    pa_stream_set_underflow_callback(stream, gives_up, &other[0]);
    underflows = 0;
    pcm_state = SND_PCM_STATE_XRUN;
    pcm_avail = -EIO;
    hold_next_ready(tick[0]);
    check("given up: the loop starts", pa_threaded_mainloop_start(mainloop), 0);
    check("given up: the poll found the device ready", hold_reaches(HOLD_HELD), 1);
    pa_threaded_mainloop_lock(mainloop);
    stream->ioe->events = PA_IO_EVENT_NULL;
    poll_answer = -EIO;
    pa_threaded_mainloop_unlock(mainloop);
    hold_let_go();
    check("given up: the loop made its turn", hold_reaches(HOLD_TURNED), 1);
    pa_threaded_mainloop_lock(mainloop);
    check("given up: the client was told of the underflow once", underflows, 1);
    check("given up: the stream is gone", pa_stream_get_state(stream), PA_STREAM_TERMINATED);
    check("given up: its event is told nothing after that", gone_told, 0);
    context->api->io_free(in_its_place);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);
    pa_threaded_mainloop_stop(mainloop);
    hold_off();
    closes_done();
    close(tick[0]);
    close(tick[1]);
    close(other[0]);
    close(other[1]);
}

static pa_io_event *
own_io_new(pa_mainloop_api *api, int fd, pa_io_event_flags_t events,
           pa_io_event_cb_t cb, void *userdata)
{
    (void)api;
    (void)fd;
    (void)events;
    (void)cb;
    (void)userdata;
    return NULL;
}

/*
 * A client may have a loop of its own behind the same interface. The library
 * plays on the loop it makes: what it keeps of the loop is not in that one,
 * and it says so at the context instead of taking the client's memory for it.
 */
static void
own_loop_cases(pa_context *context)
{
    pa_mainloop_api own = *context->api;
    pa_context *other;

    own.userdata = malloc(1);
    own.io_new = own_io_new;
    other = pa_context_new(&own, "a loop of the client's own");
    check("own loop: no context is made for it", other != NULL, 0);
    if (other)
    {
        pa_context_connect(other, NULL, PA_CONTEXT_NOFLAGS, NULL);
        pa_context_unref(other);
    }
    free(own.userdata);
    other = pa_context_new(NULL, "no loop");
    check("own loop: nor without a loop", other != NULL, 0);
    if (other)
        pa_context_unref(other);
    other = pa_context_new(context->api, "the library's loop");
    check("own loop: one is for the library's", other != NULL, 1);
    pa_context_unref(other);
}

/* The loop has no memory for one more call. */
static pa_defer_event *
no_call(pa_mainloop_api *api, pa_defer_event_cb_t cb, void *userdata)
{
    (void)api;
    (void)cb;
    (void)userdata;
    return NULL;
}

/* Lets the loop turn until the stream's device has been written to, or has
 * been taken away, a second at most. */
static int
comes_about(pa_threaded_mainloop *mainloop, pa_stream *stream, int taken_away)
{
    const struct timespec step = {0, 5 * 1000 * 1000};
    int waited, so = 0;

    for (waited = 0; !so && waited < 1000; waited += 5)
    {
        pa_threaded_mainloop_unlock(mainloop);
        nanosleep(&step, NULL);
        pa_threaded_mainloop_lock(mainloop);
        so = taken_away ? stream->pcm == NULL : __sync_fetch_and_add(&writei_frames, 0) > 0;
    }
    return so;
}

/* Lets the loop turn for so long, and gives how often the device was tried. */
static unsigned
tries_in(pa_threaded_mainloop *mainloop, int ms)
{
    const struct timespec step = {ms / 1000, (ms % 1000) * 1000000L};
    const unsigned before = open_calls;

    pa_threaded_mainloop_unlock(mainloop);
    nanosleep(&step, NULL);
    pa_threaded_mainloop_lock(mainloop);
    return open_calls - before;
}

/*
 * Two things are done on the loop's next turn and not where they come up: a
 * device that has not started is written to, and a dead device is taken away.
 * The loop is asked for that turn with a call of its own, which takes memory.
 * Without memory the turn is made all the same: such a device need not say
 * anything through its descriptor, and nobody else would come back to it.
 */
static void
no_call_cases(pa_threaded_mainloop *mainloop, pa_context *context)
{
    pa_mainloop_api *api = context->api;
    pa_defer_event *(*defer_new)(pa_mainloop_api *, pa_defer_event_cb_t, void *) = api->defer_new;
    pa_stream *stream;
    unsigned tries;
    int tick[2];

    check("no call: pipe", pipe(tick), 0);
    check("no call: the loop starts", pa_threaded_mainloop_start(mainloop), 0);
    pa_threaded_mainloop_lock(mainloop);
    stream = ran_empty_stream(context, "no call: the first write");
    device_descriptor(context, stream, tick[0]);
    shim_stream_set_output(stream, 0);
    stream->pcm_started = 0;
    pcm_state = SND_PCM_STATE_PREPARED;
    pcm_avail = 1024;
    writei_frames = 0;
    api->defer_new = no_call;
    stream_output_on(stream);
    api->defer_new = defer_new;
    check("no call: a device that says nothing is written to", comes_about(mainloop, stream, 0), 1);

    /* Turned off before that turn, it is left alone. */
    shim_stream_set_output(stream, 0);
    stream->pcm_started = 0;
    pcm_state = SND_PCM_STATE_PREPARED;
    writei_frames = 0;
    api->defer_new = no_call;
    check("no call: a write", pa_stream_write(stream, dead_piece, sizeof(dead_piece), NULL, 0, PA_SEEK_RELATIVE), 0);
    stream_output_on(stream);
    api->defer_new = defer_new;
    shim_stream_set_output(stream, 0);
    check("no call: turned off again, it is not", comes_about(mainloop, stream, 0), 0);

    /* The device is dead and its descriptor says nothing of it. */
    shim_stream_set_output(stream, 1);
    pcm_state = SND_PCM_STATE_RUNNING;
    pcm_avail = -EIO;
    avail_after_prepare = -EIO;
    tries = open_calls;
    api->defer_new = no_call;
    shim_stream_poll_error(stream);
    api->defer_new = defer_new;
    check("no call: the dead device is there yet", stream->pcm != NULL, 1);
    check("no call: it is taken away", comes_about(mainloop, stream, 1), 1);
    check("no call: the stream waits for another", stream->acquire_ev != NULL || open_calls > tries, 1);
    pa_stream_disconnect(stream);
    pa_stream_unref(stream);

    /*
     * A device is tried again by a timer, and that takes memory too. The
     * buffer is full, so the client has nothing to write; it plays already,
     * so it has no reason to say so. Nobody but the library comes back to
     * the device, and it does, with the waits it has for every device.
     */
    stream = ran_empty_stream(context, "no timer: a dead device");
    while (pa_stream_writable_size(stream) >= sizeof(dead_piece))
        pa_stream_write(stream, dead_piece, sizeof(dead_piece), NULL, 0, PA_SEEK_RELATIVE);
    open_error = -EBUSY;
    timers_refused = 1;
    stream_reopen_pcm(stream);
    check("no timer: the dead device is taken away", stream->pcm != NULL, 0);
    check("no timer: a wait is not tried through", tries_in(mainloop, 20), 0);
    tries = tries_in(mainloop, 600);
    check("no timer: the device is tried again", tries >= 2, 1);
    check("no timer: and not at every turn", tries <= 4, 1);
    run_operation(stream, cork_run, 1);
    check("no timer: a paused stream tries nothing", tries_in(mainloop, 200), 0);
    run_operation(stream, cork_run, 0);
    tries = tries_in(mainloop, 300);
    check("no timer: told to play, it is tried again", tries >= 1, 1);
    run_operation(stream, cork_run, 0);
    timers_refused = 0;
    tries_in(mainloop, 1000);
    check("no timer: with memory again there is one", stream->acquire_ev != NULL, 1);
    timers_refused = 1;
    run_operation(stream, cork_run, 1);
    run_operation(stream, cork_run, 0);
    pa_stream_disconnect(stream);
    check("no timer: a disconnected stream tries nothing", tries_in(mainloop, 200), 0);
    pa_stream_unref(stream);

    /* Let go of while the loop owes it a try: of the stream, and then, with
     * another stream, of the loop. */
    stream = ran_empty_stream(context, "no timer: let go of");
    stream_reopen_pcm(stream);
    pa_stream_unref(stream);
    check("no timer: a stream that is gone is not tried for", tries_in(mainloop, 200), 0);
    timers_refused = 0;
    pa_threaded_mainloop_unlock(mainloop);
    pa_threaded_mainloop_stop(mainloop);
    closes_done();
    close(tick[0]);
    close(tick[1]);
}

static unsigned let_go_of;

/* A client that is done with its stream when it is first told anything of it.
 * Of the end of the stream it is told in the middle of that. */
static void
lets_go_of_it(pa_stream *stream, void *userdata)
{
    (void)userdata;
    let_go_of++;
    if (let_go_of > 1)
        return;
    pa_stream_disconnect(stream);
    pa_stream_unref(stream);
}

/* And one that is done with the context, and with a stream of it. */
static void
context_let_go_of(pa_context *context, void *userdata)
{
    (void)userdata;
    let_go_of++;
    if (let_go_of > 1)
        return;
    pa_context_disconnect(context);
    pa_context_unref(context);
}

static void
last_stream_let_go_of(pa_stream *stream, void *userdata)
{
    let_go_of++;
    pa_stream_unref(stream);
    pa_context_unref(userdata);
}

/*
 * A client may let go of a stream, or of the context, in any call the library
 * makes to it. That call is made in the middle of the library's own work, and
 * the work goes on after it: what it is done on must still be there. Memory
 * that is used after it was given back shows with the address sanitizer.
 */
static void
let_go_in_call_cases(pa_context *context)
{
    pa_context *other;
    pa_stream *stream;
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 44100, 2};
    const char *said;

    /* The diagnostics name the calls of the client. What the library holds
     * and lets go of by itself is none. */
    stream = ran_empty_stream(context, "let go in a call: nothing is let go of");
    other = pa_context_new(context->api, "let go in a call");
    said_begin();
    pcm_avail = 1024;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    pa_context_connect(other, NULL, PA_CONTEXT_NOFLAGS, NULL);
    said = said_end();
    check("let go in a call: the client let go of no stream", lines_with(said, "pa_stream_unref"), 0);
    check("let go in a call: and of no context", lines_with(said, "pa_context_unref"), 0);
    said_begin();
    pa_context_unref(other);
    said = said_end();
    check("let go in a call: it lets go of one", lines_with(said, "pa_context_unref"), 1);
    pa_stream_disconnect(stream);
    pa_stream_unref(stream);
    closes_done();

    stream = ran_empty_stream(context, "let go in a call: started");
    pa_stream_set_started_callback(stream, lets_go_of_it, NULL);
    let_go_of = 0;
    pcm_avail = 1024;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("let go in a call: told that it started", let_go_of, 1);
    closes_done();

    stream = ran_empty_stream(context, "let go in a call: the device is dead");
    pa_stream_set_underflow_callback(stream, lets_go_of_it, NULL);
    let_go_of = 0;
    pcm_avail = -EIO;
    avail_after_prepare = -EIO;
    io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("let go in a call: told of the underflow", let_go_of, 1);
    closes_done();

    stream = ran_empty_stream(context, "let go in a call: the poll finds an error");
    pa_stream_set_underflow_callback(stream, lets_go_of_it, NULL);
    let_go_of = 0;
    pcm_avail = -EIO;
    avail_after_prepare = -EIO;
    shim_stream_poll_error(stream);
    check("let go in a call: told of the underflow at the poll's error", let_go_of, 1);
    closes_done();

    stream = pa_stream_new(context, "let go in a call", &spec, NULL);
    pa_stream_set_state_callback(stream, lets_go_of_it, NULL);
    let_go_of = 0;
    check("let go in a call: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    check("let go in a call: told that it is connected, and that it is not", let_go_of, 2);
    closes_done();

    other = pa_context_new(context->api, "let go in a call");
    pa_context_set_state_callback(other, context_let_go_of, NULL);
    let_go_of = 0;
    check("let go in a call: the context's connect", pa_context_connect(other, NULL, PA_CONTEXT_NOFLAGS, NULL), 0);
    check("let go in a call: told that it connects, and that it is gone", let_go_of, 2);

    other = pa_context_new(context->api, "let go in a call");
    check("let go in a call: a context with a stream", pa_context_connect(other, NULL, PA_CONTEXT_NOFLAGS, NULL), 0);
    stream = pa_stream_new(other, "let go in a call", &spec, NULL);
    stream->state = PA_STREAM_READY;
    pa_stream_set_state_callback(stream, last_stream_let_go_of, other);
    let_go_of = 0;
    pa_context_disconnect(other);
    check("let go in a call: told that the stream is gone", let_go_of, 1);
}

#define LETS_GO 200000

static void *
lets_go(void *operation)
{
    int i;

    for (i = 0; i < LETS_GO; i++)
        pa_operation_unref(operation);
    return NULL;
}

/*
 * An operation is let go of by the client and by the loop that carried it
 * out. A client does it where it has the operation, often after it has given
 * the lock back, and the loop may do it at that moment.
 */
static void
let_go_by_two_cases(pa_context *context)
{
    pa_operation *operation = shim_op_new(context, NULL);
    pthread_t one, two;

    operation->ref += 2 * LETS_GO;
    check("let go by two: a thread", pthread_create(&one, NULL, lets_go, operation), 0);
    check("let go by two: another", pthread_create(&two, NULL, lets_go, operation), 0);
    pthread_join(one, NULL);
    pthread_join(two, NULL);
    check("let go by two: each time is counted", operation->ref, 1);
    if (operation->ref == 1)
        pa_operation_unref(operation);
}

/*
 * A stream is made in a format the card can be opened in, sample for sample,
 * and in no other: the buffer the device is fed from is measured in the
 * client's frames and filled in the device's.
 */
static void
formats_cases(pa_context *context)
{
    static const pa_sample_format_t carried[] = {
        PA_SAMPLE_S16LE, PA_SAMPLE_S16BE, PA_SAMPLE_FLOAT32LE,
        PA_SAMPLE_FLOAT32BE, PA_SAMPLE_S32LE, PA_SAMPLE_S24_32LE};
    int format;
    char name[80];

    for (format = -1; format <= PA_SAMPLE_MAX; format++)
    {
        pa_sample_spec spec = {(pa_sample_format_t)format, 44100, 2};
        pa_stream *stream = pa_stream_new(context, "formats", &spec, NULL);
        int expected = 0;
        size_t k;

        for (k = 0; k < sizeof(carried) / sizeof(carried[0]); k++)
            expected |= carried[k] == (pa_sample_format_t)format;
        snprintf(name, sizeof(name), "formats: a stream in format %d", format);
        check(name, stream != NULL, expected);
        snprintf(name, sizeof(name), "formats: what the context says of format %d", format);
        if (!expected)
            check(name, pa_context_errno(context),
                  format < 0 || format == PA_SAMPLE_MAX ? PA_ERR_INVALID : PA_ERR_NOTSUPPORTED);
        if (!stream)
            continue;
        snprintf(name, sizeof(name), "formats: a frame of the device in format %d", format);
        check(name, stream->alsa_fs, shim_frame_size(&spec));
        pa_stream_unref(stream);
    }
    {
        pa_sample_spec spec = {PA_SAMPLE_FLOAT32LE, 0, 2};

        check("formats: a stream without a rate", pa_stream_new(context, "formats", &spec, NULL) != NULL, 0);
        check("formats: what the context says of it", pa_context_errno(context), PA_ERR_INVALID);
    }
    /* As fast as PulseAudio takes one, 768 kHz and the hundredth it allows
     * for, and no faster. Whether the card does it is the card's to say. */
    {
        static const struct { uint32_t rate; int made; } rates[] = {
            {1, 1}, {192000, 1}, {384000, 1}, {768000, 1}, {775680, 1}, {775681, 0}, {4000000000U, 0}, {UINT32_MAX, 0}};
        size_t k;

        for (k = 0; k < sizeof(rates) / sizeof(rates[0]); k++)
        {
            pa_sample_spec spec = {PA_SAMPLE_FLOAT32LE, rates[k].rate, 2};
            pa_stream *stream = pa_stream_new(context, "formats", &spec, NULL);

            snprintf(name, sizeof(name), "formats: a stream at %u Hz", (unsigned)rates[k].rate);
            check(name, stream != NULL, rates[k].made);
            if (stream)
                pa_stream_unref(stream);
            else
                check("formats: what the context says of that", pa_context_errno(context), PA_ERR_INVALID);
        }
    }
}

/*
 * A stream and a volume have 32 channels at most, and what is kept for each
 * channel is kept in tables of that length. A count beyond it is taken for
 * neither.
 */
static void
channels_cases(pa_context *context)
{
    static const struct { unsigned channels; int made; } streams[] = {
        {0, 0}, {1, 1}, {2, 1}, {PA_CHANNELS_MAX, 1}, {PA_CHANNELS_MAX + 1, 0}, {255, 0}};
    static const struct { unsigned channels, kept; } volumes[] = {
        {1, 1}, {2, 2}, {PA_CHANNELS_MAX, PA_CHANNELS_MAX}, {PA_CHANNELS_MAX + 1, PA_CHANNELS_MAX},
        {200, PA_CHANNELS_MAX}, {256, PA_CHANNELS_MAX}};
    pa_cvolume volume;
    char name[80];
    size_t k;

    for (k = 0; k < sizeof(streams) / sizeof(streams[0]); k++)
    {
        pa_sample_spec spec = {PA_SAMPLE_FLOAT32LE, 44100, (uint8_t)streams[k].channels};
        pa_stream *stream = pa_stream_new(context, "channels", &spec, NULL);

        snprintf(name, sizeof(name), "channels: a stream of %u", streams[k].channels);
        check(name, stream != NULL, streams[k].made);
        if (stream)
            pa_stream_unref(stream);
        else
            check(name, pa_context_errno(context), PA_ERR_INVALID);
    }
    for (k = 0; k < sizeof(volumes) / sizeof(volumes[0]); k++)
    {
        memset(&volume, 0x55, sizeof(volume));
        snprintf(name, sizeof(name), "channels: a volume for %u", volumes[k].channels);
        check(name, pa_cvolume_set(&volume, volumes[k].channels, PA_VOLUME_NORM) == &volume, 1);
        check(name, volume.channels, volumes[k].kept);
        check(name, pa_cvolume_avg(&volume), PA_VOLUME_NORM);
    }
    /* A volume is half of what its type holds at most, as the header says. */
    pa_cvolume_set(&volume, 2, PA_VOLUME_MAX + 1U);
    check("channels: a volume above the largest", volume.values[1], PA_VOLUME_MAX);
    /* One a program has filled in itself. */
    volume.channels = PA_CHANNELS_MAX + 1;
    check("channels: the average of a volume for more than there are", pa_cvolume_avg(&volume), PA_VOLUME_MUTED);
    volume.channels = 0;
    check("channels: the average of a volume for none", pa_cvolume_avg(&volume), PA_VOLUME_MUTED);
}

/*
 * The volume and the trim are applied in each format a stream is made in.
 * The left sample is scaled to a half and the right one to a quarter, and
 * beyond full scale an integer stays at its end and does not turn over.
 */
static void
volume_cases(void)
{
    static const struct {
        const char *name;
        pa_sample_format_t format;
        size_t bytes;
        unsigned char plain[2][4];  /* 0.5 and -0.5 of full scale */
        unsigned char scaled[2][4]; /* the left one halved, the right one quartered */
        unsigned char loud[2][4];   /* both eight times louder */
        unsigned char trimmed[2][4]; /* both at +12 dB, where it is the format's end */
    } forms[] = {
        {"S16LE", PA_SAMPLE_S16LE, 2, {{0x00, 0x40}, {0x00, 0xc0}},
         {{0x00, 0x20}, {0x00, 0xf0}}, {{0xff, 0x7f}, {0x00, 0x80}}, {{0xff, 0x7f}, {0x00, 0x80}}},
        {"S16BE", PA_SAMPLE_S16BE, 2, {{0x40, 0x00}, {0xc0, 0x00}},
         {{0x20, 0x00}, {0xf0, 0x00}}, {{0x7f, 0xff}, {0x80, 0x00}}, {{0x7f, 0xff}, {0x80, 0x00}}},
        {"S24_32LE", PA_SAMPLE_S24_32LE, 4, {{0x00, 0x00, 0x40, 0x00}, {0x00, 0x00, 0xc0, 0xff}},
         {{0x00, 0x00, 0x20, 0x00}, {0x00, 0x00, 0xf0, 0xff}},
         {{0xff, 0xff, 0x7f, 0x00}, {0x00, 0x00, 0x80, 0xff}},
         {{0xff, 0xff, 0x7f, 0x00}, {0x00, 0x00, 0x80, 0xff}}},
        /* The top byte of a 24-bit sample says nothing: here it is not the sign. */
        {"S24_32LE, its top byte empty", PA_SAMPLE_S24_32LE, 4, {{0x00, 0x00, 0x40, 0x00}, {0x00, 0x00, 0xc0, 0x00}},
         {{0x00, 0x00, 0x20, 0x00}, {0x00, 0x00, 0xf0, 0xff}},
         {{0xff, 0xff, 0x7f, 0x00}, {0x00, 0x00, 0x80, 0xff}},
         {{0xff, 0xff, 0x7f, 0x00}, {0x00, 0x00, 0x80, 0xff}}},
        {"S32LE", PA_SAMPLE_S32LE, 4, {{0x00, 0x00, 0x00, 0x40}, {0x00, 0x00, 0x00, 0xc0}},
         {{0x00, 0x00, 0x00, 0x20}, {0x00, 0x00, 0x00, 0xf0}},
         {{0xff, 0xff, 0xff, 0x7f}, {0x00, 0x00, 0x00, 0x80}},
         {{0xff, 0xff, 0xff, 0x7f}, {0x00, 0x00, 0x00, 0x80}}},
        {"FLOAT32LE", PA_SAMPLE_FLOAT32LE, 4, {{0x00, 0x00, 0x00, 0x3f}, {0x00, 0x00, 0x00, 0xbf}},
         {{0x00, 0x00, 0x80, 0x3e}, {0x00, 0x00, 0x00, 0xbe}},
         {{0x00, 0x00, 0x80, 0x40}, {0x00, 0x00, 0x80, 0xc0}}, {{0}}},
        {"FLOAT32BE", PA_SAMPLE_FLOAT32BE, 4, {{0x3f, 0x00, 0x00, 0x00}, {0xbf, 0x00, 0x00, 0x00}},
         {{0x3e, 0x80, 0x00, 0x00}, {0xbe, 0x00, 0x00, 0x00}},
         {{0x40, 0x80, 0x00, 0x00}, {0xc0, 0x80, 0x00, 0x00}}, {{0}}}};
    static const pa_volume_t down[PA_CHANNELS_MAX] = {PA_VOLUME_NORM / 2, PA_VOLUME_NORM / 4},
                             up[PA_CHANNELS_MAX] = {PA_VOLUME_NORM * 8, PA_VOLUME_NORM * 8},
                             mute[PA_CHANNELS_MAX] = {0},
                             full[PA_CHANNELS_MAX] = {PA_VOLUME_NORM, PA_VOLUME_NORM},
                             /* full for a client that counts in 16 bits, as Soloist does */
                             full16[PA_CHANNELS_MAX] = {PA_VOLUME_NORM - 1, PA_VOLUME_NORM - 1};
    size_t k, side, frame;

    for (k = 0; k < sizeof(forms) / sizeof(forms[0]); k++)
    {
        const pa_sample_spec spec = {forms[k].format, 44100, 2};
        const size_t bytes = forms[k].bytes;
        _Alignas(4) unsigned char buf[3 * 8];
        const unsigned char silent[3 * 8] = {0};
        char name[120];
        struct { const char *what; const pa_volume_t *volume; const char *trim; const unsigned char (*after)[4]; } turns[] = {
            {"a half and a quarter", down, NULL, forms[k].scaled},
            {"eight times", up, NULL, forms[k].loud},
            {"trimmed up", NULL, "12", forms[k].trimmed}};
        size_t turn;

        for (turn = 0; turn < sizeof(turns) / sizeof(turns[0]); turn++)
        {
            int wrong = 0;

            if (turns[turn].trim && forms[k].trimmed[0][0] == 0 && forms[k].trimmed[0][1] == 0)
                continue; /* a float has no end */
            for (frame = 0; frame < 3; frame++)
                for (side = 0; side < 2; side++)
                    memcpy(buf + (frame * 2 + side) * bytes, forms[k].plain[side], bytes);
            if (turns[turn].trim)
            {
                setenv("APULSE_OUTPUT_TRIM_DB", turns[turn].trim, 1);
                shim_apply_gain(buf, 3 * 2 * bytes, NULL, &spec);
                unsetenv("APULSE_OUTPUT_TRIM_DB");
            }
            else
                shim_apply_gain(buf, 3 * 2 * bytes, turns[turn].volume, &spec);
            for (frame = 0; frame < 3; frame++)
                for (side = 0; side < 2; side++)
                    wrong += memcmp(buf + (frame * 2 + side) * bytes, turns[turn].after[side], bytes) != 0;
            snprintf(name, sizeof(name), "volume: %s, %s: samples that are wrong", forms[k].name, turns[turn].what);
            check(name, wrong, 0);
        }
        /* Every value as it is at full volume, and silence at none. */
        for (frame = 0; frame < 3; frame++)
            for (side = 0; side < 2; side++)
                memcpy(buf + (frame * 2 + side) * bytes, forms[k].plain[side], bytes);
        shim_apply_gain(buf, 3 * 2 * bytes, full, &spec);
        for (frame = 0, side = 0; frame < 3; frame++)
            side += memcmp(buf + frame * 2 * bytes, forms[k].plain[0], bytes) != 0 ||
                    memcmp(buf + (frame * 2 + 1) * bytes, forms[k].plain[1], bytes) != 0;
        snprintf(name, sizeof(name), "volume: %s, full: frames that are changed", forms[k].name);
        check(name, side, 0);
        shim_apply_gain(buf, 3 * 2 * bytes, full16, &spec);
        for (frame = 0, side = 0; frame < 3; frame++)
            side += memcmp(buf + frame * 2 * bytes, forms[k].plain[0], bytes) != 0 ||
                    memcmp(buf + (frame * 2 + 1) * bytes, forms[k].plain[1], bytes) != 0;
        snprintf(name, sizeof(name), "volume: %s, full in 16 bits: frames that are changed", forms[k].name);
        check(name, side, 0);
        shim_apply_gain(buf, 3 * 2 * bytes, mute, &spec);
        /* A float may be silent and have a sign. */
        for (frame = 0; frame < 3 * 2 * bytes; frame++)
            buf[frame] &= forms[k].format == PA_SAMPLE_FLOAT32LE || forms[k].format == PA_SAMPLE_FLOAT32BE ? 0x7f : 0xff;
        snprintf(name, sizeof(name), "volume: %s, none: it is silent", forms[k].name);
        check(name, memcmp(buf, silent, 3 * 2 * bytes), 0);
    }

    /* Every sample of 16 bits that Soloist plays as a float comes out as it was
     * at full volume, and a step below full is a step below. */
    {
        const pa_sample_spec spec = {PA_SAMPLE_FLOAT32NE, 44100, 2};
        const pa_volume_t below[PA_CHANNELS_MAX] = {PA_VOLUME_NORM - 2, PA_VOLUME_NORM - 2};
        float pair[2];
        int sample, changed = 0;

        for (sample = -32768; sample < 32768; sample++)
        {
            pair[0] = pair[1] = (float)sample / 32768.f;
            shim_apply_gain(pair, sizeof(pair), full16, &spec);
            changed += pair[0] != (float)sample / 32768.f || pair[1] != pair[0];
        }
        check("volume: 16-bit samples that are changed at full", changed, 0);
        pair[0] = pair[1] = 1.f;
        shim_apply_gain(pair, sizeof(pair), below, &spec);
        check("volume: a step below full is a step below", pair[0] == 65534.f / 65536.f && pair[1] == pair[0], 1);
    }

    /* Three times as loud and 12 dB down is three quarters in the end, and no
     * sample is beyond the end of its format then. */
    {
        const pa_sample_spec spec = {PA_SAMPLE_S16NE, 44100, 2};
        const pa_volume_t three[PA_CHANNELS_MAX] = {PA_VOLUME_NORM * 3, PA_VOLUME_NORM * 3};
        int16_t both[2] = {16384, -16384};

        setenv("APULSE_OUTPUT_TRIM_DB", "-12", 1);
        shim_apply_gain(both, sizeof(both), three, &spec);
        unsetenv("APULSE_OUTPUT_TRIM_DB");
        check("volume: turned up and trimmed down", both[0], 12346);
        check("volume: turned up and trimmed down, the other way", both[1], -12346);
    }
}

/* Nothing taken out of a full buffer leaves it full: its two marks are at one
 * place, as they are in an empty one. */
static void
full_ring_cases(void)
{
    struct ring *ring = ring_new(64);
    char in[64], out[64];

    memset(in, 0x5a, sizeof(in));
    check("full ring: it is filled", ring_write(ring, in, sizeof(in)), sizeof(in));
    ring_drop(ring, 0);
    check("full ring: nothing is dropped", ring_readable(ring), sizeof(in));
    check("full ring: nothing is read", ring_read(ring, out, 0), 0);
    check("full ring: and it is full", ring_readable(ring), sizeof(in));
    check("full ring: with no room", ring_writable(ring), 0);
    check("full ring: all of it is read", ring_read(ring, out, sizeof(out)), sizeof(out));
    check("full ring: as it was written", memcmp(in, out, sizeof(in)), 0);
    check("full ring: then it is empty", ring_readable(ring), 0);
    ring_free(ring);
}

/*
 * A write is kept whole or is refused, and the client is told which. What it
 * writes beyond the room it was told of is kept too, up to the 4 MiB a
 * PulseAudio server keeps for a stream.
 */
static unsigned freed_writes;

static void
write_freed(void *data)
{
    (void)data;
    freed_writes++;
}

static void
writes_cases(pa_context *context)
{
    enum { PIECE = 32768, MOST = 4 * 1024 * 1024 };
    static unsigned char piece[PIECE], back[PIECE];
    pa_stream *stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 44100, 2);
    size_t held, k, n, capacity, differ = 0;
    int64_t written;

    stream->pcm = NULL;
    stream->paused = 1;
    stream->want_running = 0;

    /* A part of a frame would leave every later frame out of step. */
    for (k = 1; k < 8; k++)
        check("writes: a part of a frame is refused",
              pa_stream_write(stream, piece, k, write_freed, 0, PA_SEEK_RELATIVE), -PA_ERR_INVALID);
    check("writes: frames and a part of one are refused",
          pa_stream_write(stream, piece, 8 * 100 + 4, write_freed, 0, PA_SEEK_RELATIVE), -PA_ERR_INVALID);
    check("writes: the context has the reason", pa_context_errno(context), PA_ERR_INVALID);
    check("writes: of nowhere is refused", pa_stream_write(stream, NULL, 8, write_freed, 0, PA_SEEK_RELATIVE), -PA_ERR_INVALID);
    check("writes: nothing of them is kept", ring_readable(stream->rb), 0);
    check("writes: nothing of them is counted", stream->timing.write_index, 0);
    check("writes: and they are the client's yet", freed_writes, 0);

    /* The buffer's marks are brought to its middle, so that what it holds
     * goes over its end when it is made longer. */
    capacity = ring_capacity(stream->rb);
    check("writes: a first one", pa_stream_write(stream, piece, PIECE, write_freed, 0, PA_SEEK_RELATIVE), 0);
    check("writes: it is given back to the client", freed_writes, 1);
    while (ring_readable(stream->rb) < capacity - PIECE)
        ring_write(stream->rb, piece, PIECE);
    ring_drop(stream->rb, ring_readable(stream->rb));
    stream->timing.write_index = 0;

    /* Twice as much as the library had room for, each piece of its own. */
    for (written = 0; written < 2 * (int64_t)capacity; written += PIECE)
    {
        for (k = 0; k < PIECE; k++)
            piece[k] = (unsigned char)(written / PIECE * 31 + k * 7 + k / 256);
        check("writes: beyond the room", pa_stream_write(stream, piece, PIECE, NULL, 0, PA_SEEK_RELATIVE), 0);
    }
    check("writes: all of it is kept", ring_readable(stream->rb), written);
    check("writes: all of it is counted", stream->timing.write_index, written);
    for (held = 0; held < (size_t)written; held += PIECE)
    {
        n = ring_read(stream->rb, back, PIECE);
        for (k = 0; k < n; k++)
            differ += back[k] != (unsigned char)(held / PIECE * 31 + k * 7 + k / 256);
        differ += PIECE - n;
    }
    check("writes: as it was written", differ, 0);

    /* No more is kept than a server keeps. What is taken are whole frames,
     * and what is counted is what was taken. */
    stream->timing.write_index = 0;
    for (written = 0; written < 2 * MOST; written += PIECE - 8)
        check("writes: without end", pa_stream_write(stream, piece, PIECE - 8, NULL, 0, PA_SEEK_RELATIVE), 0);
    check("writes: no more than 4 MiB is kept", ring_readable(stream->rb), MOST);
    check("writes: and no more is counted", stream->timing.write_index, MOST);
    pa_stream_unref(stream);

    /* The same where the end of the buffer is not the end of a frame. */
    stream = new_stream(context, PA_SAMPLE_S16LE, 44100, 6);
    stream->pcm = NULL;
    stream->paused = 1;
    for (written = 0; written < 2 * MOST; written += 12 * 2000)
        pa_stream_write(stream, piece, 12 * 2000, NULL, 0, PA_SEEK_RELATIVE);
    check("writes: of six channels, whole frames are kept", ring_readable(stream->rb) % 12, 0);
    check("writes: of six channels, as many as there is room for", ring_readable(stream->rb), MOST - MOST % 12);
    check("writes: of six channels, and counted", stream->timing.write_index, MOST - MOST % 12);

    /* A stream that is disconnected takes no more. */
    check("writes: disconnect", pa_stream_disconnect(stream), 0);
    held = ring_readable(stream->rb);
    check("writes: after the disconnect", pa_stream_write(stream, piece, 12, write_freed, 0, PA_SEEK_RELATIVE), -PA_ERR_BADSTATE);
    check("writes: the reason is its state", pa_context_errno(context), PA_ERR_BADSTATE);
    check("writes: nothing of it is kept", ring_readable(stream->rb), held);
    check("writes: and it is the client's yet", freed_writes, 1);
    pa_stream_unref(stream);
}

/*
 * The system's clock is set while the library waits, as network time does on
 * a board that has no clock of its own. What the library and the program wait
 * for is a length of time, and it lasts as long as it did.
 */
#define AN_HOUR (3600 * 1000LL)
static int64_t clock_set_ms;
static unsigned clock_fired;

int gettimeofday(struct timeval *restrict tv, void *restrict zone)
{
    struct timespec now;

    (void)zone;
    clock_gettime(CLOCK_REALTIME, &now);
    tv->tv_sec = now.tv_sec + __atomic_load_n(&clock_set_ms, __ATOMIC_ACQUIRE) / 1000;
    tv->tv_usec = now.tv_nsec / 1000;
    return 0;
}

static void
clock_timer(pa_mainloop_api *api, pa_time_event *event, const struct timeval *tv,
            void *userdata)
{
    (void)tv;
    (void)userdata;
    api->time_free(event);
    clock_fired++;
}

/* One timer, of the library's own or the program's, and the clock set by so
 * much right after; whether it has fired after each of two times. */
static void
clock_set_under(pa_threaded_mainloop *mainloop, pa_context *context, const char *name,
                int own, unsigned ms, int64_t by, unsigned look, unsigned fired, unsigned look_again)
{
    const struct timespec first = {look / 1000, (look % 1000) * 1000000L},
                          second = {look_again / 1000, (look_again % 1000) * 1000000L};
    struct timeval when;
    char text[120];

    pa_threaded_mainloop_lock(mainloop);
    __atomic_store_n(&clock_set_ms, 0, __ATOMIC_RELEASE);
    clock_fired = 0;
    if (own)
    {
        shim_after_ms(context->api, ms, clock_timer, NULL);
    }
    else
    {
        gettimeofday(&when, NULL);
        when.tv_usec += (long)ms * 1000;
        when.tv_sec += when.tv_usec / 1000000;
        when.tv_usec %= 1000000;
        context->api->time_new(context->api, &when, clock_timer, NULL);
    }
    __atomic_store_n(&clock_set_ms, by, __ATOMIC_RELEASE);
    pa_threaded_mainloop_unlock(mainloop);
    nanosleep(&first, NULL);
    pa_threaded_mainloop_lock(mainloop);
    snprintf(text, sizeof(text), "clock set: %s, a first look", name);
    check(text, clock_fired, fired);
    pa_threaded_mainloop_unlock(mainloop);
    nanosleep(&second, NULL);
    pa_threaded_mainloop_lock(mainloop);
    snprintf(text, sizeof(text), "clock set: %s, a second look", name);
    check(text, clock_fired, 1);
    __atomic_store_n(&clock_set_ms, 0, __ATOMIC_RELEASE);
    pa_threaded_mainloop_unlock(mainloop);
}

static void
clock_set_cases(pa_threaded_mainloop *mainloop, pa_context *context)
{
    const struct timespec past_the_cap = {0, 100 * 1000000L};
    pa_stream *stream = new_stream(context, PA_SAMPLE_FLOAT32LE, 48000, 2);
    unsigned before = underflows;

    /* A dry spell of a device that goes on reporting a delay ends by the
     * time it has lasted. */
    pa_stream_set_underflow_callback(stream, underflow, NULL);
    stream->timing.write_index = 48000 * 8;
    stream->configured_sink_usec = 10000;
    pcm_delay = 480;
    stream_arm_underflow(stream);
    clock_set_ms = -AN_HOUR;
    nanosleep(&past_the_cap, NULL);
    pcm_delay = 400;
    fire_underflow_check(stream);
    check("clock set: a dry spell ends all the same", underflows, before + 1);
    clock_set_ms = 0;
    free_stream(stream);

    check("clock set: the loop starts", pa_threaded_mainloop_start(mainloop), 0);
    clock_set_under(mainloop, context, "back, the library's own timer", 1, 100, -AN_HOUR, 400, 1, 10);
    clock_set_under(mainloop, context, "back, a timer of the program", 0, 100, -AN_HOUR, 400, 1, 10);
    clock_set_under(mainloop, context, "ahead, the library's own timer", 1, 600, AN_HOUR, 100, 0, 900);
    clock_set_under(mainloop, context, "ahead, a timer of the program", 0, 600, AN_HOUR, 100, 0, 900);
    pa_threaded_mainloop_stop(mainloop);
}

static void
poll_answered(pa_context *context, int success, void *userdata)
{
    (void)context;
    (void)success;
    (void)userdata;
    clock_fired++;
}

/*
 * A poll that fails is not made again at once, without end. What does not
 * hang on it, the timers and the calls of the client, goes on, and so does
 * everything when it succeeds again.
 */
static void
poll_fails_cases(pa_threaded_mainloop *mainloop, pa_context *context)
{
    const struct timespec while_it_fails = {0, 400 * 1000000L}, after = {0, 200 * 1000000L};

    check("poll fails: the loop starts", pa_threaded_mainloop_start(mainloop), 0);
    __atomic_store_n(&poll_fails, 1, __ATOMIC_RELEASE);
    pa_threaded_mainloop_lock(mainloop);
    clock_fired = 0;
    shim_after_ms(context->api, 100, clock_timer, NULL);
    pa_operation_unref(pa_context_subscribe(context, PA_SUBSCRIPTION_MASK_ALL, poll_answered, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    nanosleep(&while_it_fails, NULL);
    pa_threaded_mainloop_lock(mainloop);
    check("poll fails: the timer and the call are made", clock_fired, 2);
    pa_threaded_mainloop_unlock(mainloop);
    check("poll fails: it is not asked without end", __atomic_load_n(&polls_failed, __ATOMIC_RELAXED) < 40, 1);
    __atomic_store_n(&poll_fails, 0, __ATOMIC_RELEASE);
    pa_threaded_mainloop_lock(mainloop);
    pa_operation_unref(pa_context_subscribe(context, PA_SUBSCRIPTION_MASK_ALL, poll_answered, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    nanosleep(&after, NULL);
    pa_threaded_mainloop_lock(mainloop);
    check("poll fails: and then it goes on", clock_fired, 3);
    pa_threaded_mainloop_unlock(mainloop);
    pa_threaded_mainloop_stop(mainloop);
}

/* What the library makes of a setting, in lines it writes: none for a value
 * it takes as it stands, and one, the first time only, for any other. */
static void
setting_cases(pa_context *context)
{
    static const struct {
        const char *value;
        double gain_db;
        int lines;
    } trims[] = {
        {"", 0, 0},         {"0", 0, 0},        {"-6", -6, 0},       {"+3", 3, 0},
        {"-6.5", -6.5, 0},  {" -6 ", -6, 0},    {".5", 0.5, 0},      {"12", 12, 0},
        {"-12.0", -12, 0},  {"nan", 0, 1},      {"-nan", 0, 1},      {"NAN(1)", 0, 1},
        {"inf", 0, 1},      {"1e999", 1, 1},    {"99", 12, 1},       {"-99", -12, 1},
        {"6dB", 6, 1},      {"-6 dB", -6, 1},   {"6,5", 6, 1},       {"0x10", 0, 1},
        {"abc", 0, 1},      {"--6", 0, 1},      {"-", 0, 1},         {".", 0, 1},
        {"\xe2\x88\x92" "6", 0, 1},
    };
    static const struct {
        pa_volume_t asked;
        int external;
        const char *what, *line;
    } volumes[] = {
        {65535, 0, "full in 16 bits", "volume 65535 of 65536\n"},
        {65535, 0, "the same again", NULL},
        {32768, 0, "a half", "volume 32768 of 65536\n"},
        {65535, 1, "the mixer's", "volume 65535 of 65536, left to the mixer\n"},
    };
    /* At 44.1 kHz in float a millisecond is 352.8 bytes. Soloist asks for
     * two seconds here; a cap makes that less and never more. */
    static const struct {
        const char *value;
        uint32_t tlength;
        int lines;
    } caps[] = {
        {"", 705600, 0},            {"0", 705600, 0},          {"500", 176400, 0},
        {"2000", 705600, 0},        {"5000", 705600, 0},       {"20", 7056, 0},
        {"97392000", 705600, 0},    {"99999999999999999999999999", 705600, 1},
        {"1", 7056, 1},             {"12ms", 7056, 1},         {"500ms", 176400, 1},
        {"-5", 705600, 1},          {"nan", 705600, 1},        {"half", 705600, 1},
    };
    const pa_sample_spec spec = {PA_SAMPLE_FLOAT32LE, 44100, 2};
    char what[96];
    size_t k;
    pa_stream *stream;
    pa_buffer_attr asked;
    const char *said;
    float sample[2];
    double db;
    int lines, mark;

    for (k = 0; k < sizeof(trims) / sizeof(trims[0]); k++)
    {
        setenv("APULSE_OUTPUT_TRIM_DB", trims[k].value, 1);
        mark = 0;
        said_begin();
        shim_setting("APULSE_OUTPUT_TRIM_DB", -12, 12, &db, &mark);
        shim_setting("APULSE_OUTPUT_TRIM_DB", -12, 12, &db, &mark);
        said = said_end();
        lines = lines_with(said, "APULSE_OUTPUT_TRIM_DB");
        sample[0] = sample[1] = 0.125f;
        shim_apply_gain((char *)sample, sizeof(sample), NULL, &spec);
        snprintf(what, sizeof(what), "the trim '%s': the gain, in millionths", trims[k].value);
        check(what, llround(sample[1] * 8e6), llround(pow(10, trims[k].gain_db / 20) * 1e6));
        snprintf(what, sizeof(what), "the trim '%s': the lines", trims[k].value);
        check(what, lines, trims[k].lines);
    }
    unsetenv("APULSE_OUTPUT_TRIM_DB");

    for (k = 0; k < sizeof(caps) / sizeof(caps[0]); k++)
    {
        setenv("APULSE_MAX_TLENGTH_MS", caps[k].value, 1);
        memset(&asked, 0xff, sizeof(asked));
        said_begin();
        setting_cap_said = 0;
        stream = pa_stream_new(context, "settings", &spec, NULL);
        adjust_attr(stream, &asked);
        adjust_attr(stream, &asked);
        said = said_end();
        lines = lines_with(said, "APULSE_MAX_TLENGTH_MS");
        snprintf(what, sizeof(what), "the cap '%s': the length", caps[k].value);
        check(what, stream->attr.tlength, caps[k].tlength);
        snprintf(what, sizeof(what), "the cap '%s': the lines", caps[k].value);
        check(what, lines, caps[k].lines);
        pa_stream_unref(stream);
    }
    unsetenv("APULSE_MAX_TLENGTH_MS");

    /* The volume the client asks for is in the log: once for each change, and
     * with whether the library is the one that applies it. */
    stream = pa_stream_new(context, "settings", &spec, NULL);
    for (k = 0; k < sizeof(volumes) / sizeof(volumes[0]); k++)
    {
        pa_cvolume volume;
        pa_operation *operation;

        pa_cvolume_set(&volume, 2, volumes[k].asked);
        if (volumes[k].external)
            setenv("APULSE_EXTERNAL_VOLUME", "1", 1);
        said_begin();
        keep_begin(context);
        operation = pa_context_set_sink_input_volume(context, pa_stream_get_index(stream), &volume, NULL, NULL);
        keep_end(context);
        run_deferred(context);
        pa_operation_unref(operation);
        said = said_end();
        unsetenv("APULSE_EXTERNAL_VOLUME");
        snprintf(what, sizeof(what), "volume %u, %s: the lines", volumes[k].asked, volumes[k].what);
        check(what, lines_with(said, "soloist-shim: volume "), volumes[k].line ? 1 : 0);
        if (volumes[k].line)
            check(what, lines_with(said, volumes[k].line), 1);
    }
    pa_stream_unref(stream);
}

int main(int argc, char **argv)
{
    pa_threaded_mainloop *mainloop;
    pa_context *context;

    /* The library writes its lines only with this set, and reads it once,
     * at its first line. */
    if (argc == 2 && (strcmp(argv[1], "ran-empty") == 0 || strcmp(argv[1], "turned-off") == 0 ||
                      strcmp(argv[1], "settings") == 0 ||
                      strcmp(argv[1], "let-go-in-call") == 0))
        setenv("APULSE_DIAG", "1", 1);
    mainloop = pa_threaded_mainloop_new();
    context = pa_context_new(pa_threaded_mainloop_get_api(mainloop), "timing-test");

    setenv("APULSE_YIELD_PATH", "/nonexistent/soloist-test-yield", 1);
    if (argc == 2 && strcmp(argv[1], "completion") == 0)
        completion_cases(context);
    else if (argc == 2 && strcmp(argv[1], "lifecycle") == 0)
        lifecycle_cases(context);
    else if (argc == 2 && strcmp(argv[1], "precision") == 0)
        precision_cases(context);
    else if (argc == 2 && strcmp(argv[1], "drain") == 0)
        drain_cases(context);
    else if (argc == 2 && strcmp(argv[1], "dryspell") == 0)
        dryspell_cases(context);
    else if (argc == 2 && strcmp(argv[1], "idle") == 0)
        idle_cases(mainloop, context);
    else if (argc == 2 && strcmp(argv[1], "dead-device") == 0)
        dead_device_cases(context);
    else if (argc == 2 && strcmp(argv[1], "pending") == 0)
        pending_cases(context);
    else if (argc == 2 && strcmp(argv[1], "paused-idle") == 0)
        paused_idle_cases(mainloop, context);
    else if (argc == 2 && strcmp(argv[1], "waiting") == 0)
        waiting_cases(context);
    else if (argc == 2 && strcmp(argv[1], "loop-timer") == 0)
        loop_timer_cases(mainloop, context);
    else if (argc == 2 && strcmp(argv[1], "first-write") == 0)
        first_write_cases(context);
    else if (argc == 2 && strcmp(argv[1], "held-positions") == 0)
        held_positions_cases(context);
    else if (argc == 2 && strcmp(argv[1], "ran-empty") == 0)
        ran_empty_cases(context);
    else if (argc == 2 && strcmp(argv[1], "turned-off") == 0)
        turned_off_cases(mainloop, context);
    else if (argc == 2 && strcmp(argv[1], "config-held") == 0)
        config_held_cases();
    else if (argc == 2 && strcmp(argv[1], "interrupted") == 0)
        interrupted_cases(context);
    else if (argc == 2 && strcmp(argv[1], "own-loop") == 0)
        own_loop_cases(context);
    else if (argc == 2 && strcmp(argv[1], "no-call") == 0)
        no_call_cases(mainloop, context);
    else if (argc == 2 && strcmp(argv[1], "let-go-in-call") == 0)
        let_go_in_call_cases(context);
    else if (argc == 2 && strcmp(argv[1], "given-up") == 0)
        given_up_cases(mainloop, context);
    else if (argc == 2 && strcmp(argv[1], "let-go-by-two") == 0)
        let_go_by_two_cases(context);
    else if (argc == 2 && strcmp(argv[1], "formats") == 0)
        formats_cases(context);
    else if (argc == 2 && strcmp(argv[1], "channels") == 0)
        channels_cases(context);
    else if (argc == 2 && strcmp(argv[1], "volume") == 0)
        volume_cases();
    else if (argc == 2 && strcmp(argv[1], "full-ring") == 0)
        full_ring_cases();
    else if (argc == 2 && strcmp(argv[1], "writes") == 0)
        writes_cases(context);
    else if (argc == 2 && strcmp(argv[1], "clock-set") == 0)
        clock_set_cases(mainloop, context);
    else if (argc == 2 && strcmp(argv[1], "poll-fails") == 0)
        poll_fails_cases(mainloop, context);
    else if (argc == 2 && strcmp(argv[1], "settings") == 0)
        setting_cases(context);
    else
        return 2;
    pa_context_unref(context);
    pa_threaded_mainloop_free(mainloop);
    printf("%s: %u checks, %u failures\n", argv[1], checks, failures);
    return failures ? 1 : 0;
}