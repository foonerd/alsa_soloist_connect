/*
 * The open of the device, against ALSA itself: no ALSA call is replaced.
 * The device is the test device of pcm_fixed.c, held at 48 kHz with a
 * period of 1024 frames, behind plug.
 *
 *   shim_open_test MODULE     MODULE is the built pcm_fixed module
 */
#include "../src/stream.c"

#include <inttypes.h>
#include <sched.h>

static unsigned checks;
static unsigned failures;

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

/* Adds the test device to the configuration ALSA has loaded. */
static int
add_device(const char *module)
{
    char text[1200];
    snd_input_t *in;
    int err;

    err = snprintf(text, sizeof(text),
                   "pcm_type.shim_fixed { lib \"%s\" }\n"
                   "pcm.held48 { type shim_fixed  rate 48000  period 1024  periods 8 }\n",
                   module);
    if (err < 0 || (size_t)err >= sizeof(text))
        return -ENAMETOOLONG;
    err = snd_config_update();
    if (err < 0)
        return err;
    err = snd_input_buffer_open(&in, text, (ssize_t)strlen(text));
    if (err < 0)
        return err;
    err = snd_config_load(snd_config, in);
    snd_input_close(in);
    return err;
}

/*
 * Connects a stream at the rate, as a client does, and plays a piece
 * through it. Gives the period and the buffer ALSA says the device was
 * opened with, 0 and 0 when it was not opened.
 */
static void
play_at(pa_context *context, unsigned rate, snd_pcm_uframes_t *period,
        snd_pcm_uframes_t *buffer)
{
    static const int16_t samples[2 * 8192];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, rate, 2};
    pa_stream *stream = pa_stream_new(context, "open", &spec, NULL);
    unsigned turn;

    *period = 0;
    *buffer = 0;
    check("connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    check("the device is open", stream->pcm != NULL, 1);
    if (stream->pcm)
    {
        check("the setup is read", snd_pcm_get_params(stream->pcm, buffer, period), 0);
        check("the period kept is the device's", stream->period, *period);
        check("write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
        check("the piece is queued", ring_readable(stream->rb), sizeof(samples));
        for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
            io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
        check("the device took the piece", ring_readable(stream->rb), 0);
        check("the device is running", snd_pcm_state(stream->pcm), SND_PCM_STATE_RUNNING);
    }
    check("disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    while (__sync_fetch_and_add(&pcm_closes_in_flight, 0))
        sched_yield();
}

int main(int argc, char **argv)
{
    pa_threaded_mainloop *mainloop;
    pa_context *context;
    snd_pcm_uframes_t period, buffer;

    if (argc != 2)
        return 2;
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
    unsetenv("APULSE_YIELD_PATH");
    check("the test device is added", add_device(argv[1]), 0);
    mainloop = pa_threaded_mainloop_new();
    context = pa_context_new(pa_threaded_mainloop_get_api(mainloop), "open-test");

    /* The device's own rate: its period, and a whole number of them. */
    play_at(context, 48000, &period, &buffer);
    check("48 kHz: the device's period", period, 1024);
    check("48 kHz: the buffer is whole periods", buffer >= 2 * 1024 && buffer % 1024 == 0, 1);

    /*
     * 44.1 kHz: 1024 frames of the device are 940.8 of the client's. No
     * whole number of frames is the period, and no whole number of periods
     * is the buffer; the device is opened with the nearest it offers.
     */
    play_at(context, 44100, &period, &buffer);
    check("44.1 kHz: the nearest period", period == 940 || period == 941, 1);
    check("44.1 kHz: a buffer the device offers", buffer >= 2 * 940 && buffer <= 8 * 941, 1);

    pa_context_unref(context);
    pa_threaded_mainloop_free(mainloop);
    snd_config_update_free_global();
    printf("open: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
