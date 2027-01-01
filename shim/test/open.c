/*
 * The open of the device, against ALSA itself: no ALSA call is replaced.
 * The device is the test device of pcm_fixed.c, held at 48 kHz with a
 * period of 1024 frames, behind plug. Then the cases in which the device
 * is not opened, and what the library writes about each, and how often.
 *
 *   shim_open_test MODULE     MODULE is the built pcm_fixed module
 *   shim_open_test MODULE failing-hook
 *                             the first open of a process whose ALSA
 *                             configuration has a hook that cannot run
 *   shim_open_test MODULE slow-open
 *                             opens that take long, with the loop running
 *   shim_open_test MODULE recoveries
 *                             a device that fails again after every
 *                             recovery, with the loop running
 */
#include <glob.h>

/* The cards' status is looked for by this function (see held_by_itself). */
static int status_glob(const char *pattern, int flags,
                       int (*failed)(const char *, int), glob_t *found);
#define glob(pattern, flags, failed, found) status_glob(pattern, flags, failed, found)
#include "../src/stream.c"

#include "said.h"
#include "thread_names.h"
#include "timer_note.h"

#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <sys/stat.h>
#include <time.h>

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

/* Adds the text to the configuration ALSA has loaded. */
static int
add_config(const char *text)
{
    snd_input_t *in;
    int err;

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

/* Adds the test device. */
static int
add_device(const char *module)
{
    char text[1200];
    int err;

    err = snprintf(text, sizeof(text),
                   "pcm_type.shim_fixed { lib \"%s\" }\n"
                   "pcm.held48 { type shim_fixed  rate 48000  period 1024  periods 8 }\n"
                   "pcm.broken48 { type shim_fixed  nonsense 1 }\n",
                   module);
    if (err < 0 || (size_t)err >= sizeof(text))
        return -ENAMETOOLONG;
    return add_config(text);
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

/* The lines of the text that are this line, whole. */
static int
lines_equal(const char *text, const char *line)
{
    size_t len = strlen(line);
    int n = 0;

    while (*text)
    {
        const char *end = strchr(text, '\n');
        size_t this = end ? (size_t)(end - text) : strlen(text);

        if (this == len && !memcmp(text, line, len))
            n++;
        text += this + (end ? 1 : 0);
    }
    return n;
}

/* The lines of the text that begin with the piece. */
static int
lines_starting(const char *text, const char *piece)
{
    size_t len = strlen(piece);
    int n = 0;

    while (*text)
    {
        const char *end = strchr(text, '\n');

        if (!strncmp(text, piece, len))
            n++;
        if (!end)
            break;
        text = end + 1;
    }
    return n;
}

static void
closes_done(void)
{
    while (__sync_fetch_and_add(&pcm_closes_in_flight, 0))
        sched_yield();
}

/* The open is tried again as the timer of the stream tries it. */
static void
try_again(pa_stream *stream, int times)
{
    int turn;

    for (turn = 0; turn < times; turn++)
    {
        closes_done();
        shim_stream_acquire(stream);
    }
    closes_done();
}

/*
 * A device that refuses what the client plays is not opened, and the
 * library says which part was refused: once, however often the open is
 * tried, and again when the device has been open in between. The raw
 * test device takes two channels only; the stream has one.
 */
static void
refused(pa_context *context)
{
    char line[200];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 1};
    pa_stream *stream = pa_stream_new(context, "refused", &spec, NULL);
    const char *said;

    snprintf(line, sizeof(line),
             "soloist-shim: pcm open held48 failed: the channels are refused "
             "(rate=48000 channels=1 client_fmt=%d)", (int)PA_SAMPLE_S16LE);
    setenv("APULSE_PLAYBACK_DEVICE", "held48", 1);
    said_begin();
    check("refused: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    try_again(stream, 5);
    said = said_end();
    check("refused: the device is not open", stream->pcm != NULL, 0);
    check("refused: said once in six tries", lines_equal(said, line), 1);
    check("refused: no other line says failed", lines_with(said, "failed"), 1);

    /* Behind plug the same stream is taken. */
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
    said_begin();
    try_again(stream, 1);
    said = said_end();
    check("refused: behind plug the device is open", stream->pcm != NULL, 1);
    check("refused: an open says nothing of failing", lines_with(said, "failed"), 0);

    /* Closed, and refused once more: a new refusal, said once more. */
    stream_release(stream, 0);
    setenv("APULSE_PLAYBACK_DEVICE", "held48", 1);
    said_begin();
    try_again(stream, 3);
    said = said_end();
    check("refused again: the device is not open", stream->pcm != NULL, 0);
    check("refused again: said once in three tries", lines_equal(said, line), 1);

    check("refused: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/*
 * While the hand-over file is there the device is not opened, and the
 * library says that the stream waits for it: once for each wait. With the
 * file gone the device is opened.
 */
static void
handed_over(pa_context *context)
{
    char path[] = "/tmp/shim-open-test-XXXXXX";
    char line[200];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream = pa_stream_new(context, "handed over", &spec, NULL);
    const char *said;
    int fd = mkstemp(path);

    check("handed over: the file is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    snprintf(line, sizeof(line),
             "soloist-shim: pcm wait plug:held48: the hand-over file %s is there", path);
    setenv("APULSE_YIELD_PATH", path, 1);

    said_begin();
    check("handed over: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    try_again(stream, 5);
    said = said_end();
    check("handed over: the device is not open", stream->pcm != NULL, 0);
    check("handed over: said once in six tries", lines_equal(said, line), 1);
    check("handed over: no other line says wait", lines_with(said, "pcm wait"), 1);

    /* The file goes: the next try opens the device. */
    check("handed over: the file is removed", unlink(path), 0);
    said_begin();
    try_again(stream, 1);
    said = said_end();
    check("handed over: with the file gone the device is open", stream->pcm != NULL, 1);
    check("handed over: an open says nothing of waiting", lines_with(said, "pcm wait"), 0);

    /* The file comes back while the device is open: handed over, and a
     * new wait, said once more. */
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("handed over again: the file is made", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
    said_begin();
    shim_stream_maybe_yield(stream);
    check("handed over again: the device is closed", stream->pcm != NULL, 0);
    try_again(stream, 3);
    said = said_end();
    check("handed over again: the device is not open", stream->pcm != NULL, 0);
    check("handed over again: said once in three tries", lines_equal(said, line), 1);

    check("handed over: the file is removed at the end", unlink(path), 0);
    unsetenv("APULSE_YIELD_PATH");
    check("handed over: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
}

/*
 * The positions the client is told. While the hand-over file keeps the
 * stream off the device they are 0, and what was written is kept and
 * counted. With the file gone the device is opened and the client is told
 * the positions as they are counted: all it has written, and a played
 * position within it, and neither steps back while the device plays what
 * was kept.
 */
static void
held_positions(pa_context *context)
{
    static const int16_t samples[2 * 8192];
    char path[] = "/tmp/shim-open-test-XXXXXX";
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream = pa_stream_new(context, "held positions", &spec, NULL);
    const pa_timing_info *told;
    int64_t write_told, read_told;
    int fd = mkstemp(path);
    unsigned turn;

    check("positions: the file is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    setenv("APULSE_YIELD_PATH", path, 1);

    check("positions: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    check("positions: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    try_again(stream, 2);
    told = pa_stream_get_timing_info(stream);
    check("positions, held: the device is not open", stream->pcm != NULL, 0);
    check("positions, held: the write position told is 0", told->write_index, 0);
    check("positions, held: the read position told is 0", told->read_index, 0);
    check("positions, held: the count stands", stream->timing.write_index, sizeof(samples));
    check("positions, held: what was written is kept", ring_readable(stream->rb), sizeof(samples));

    /* The file goes: the next try opens the device. */
    check("positions: the file is removed", unlink(path), 0);
    try_again(stream, 1);
    check("positions, the file gone: the device is open", stream->pcm != NULL, 1);
    told = pa_stream_get_timing_info(stream);
    write_told = told->write_index;
    read_told = told->read_index;
    check("positions, the file gone: the write position told is all that was written", write_told, sizeof(samples));
    check("positions, the file gone: the read position told is within it", read_told >= 0 && read_told <= write_told, 1);
    for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("positions: the device took what was kept", ring_readable(stream->rb), 0);
    told = pa_stream_get_timing_info(stream);
    check("positions, played: the write position told has not stepped back", told->write_index >= write_told, 1);
    check("positions, played: the read position told has not stepped back", told->read_index >= read_told, 1);
    check("positions, played: the read position told is within what was written", told->read_index <= told->write_index, 1);

    unsetenv("APULSE_YIELD_PATH");
    check("positions: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
}

/*
 * A name ALSA does not know, and a rate the opened device does not do:
 * each is said once, however often the open is tried, and once more when
 * the reason has been another in between.
 */
static void
not_said_again(pa_context *context)
{
    static const char unknown[] =
        "soloist-shim: pcm open plug:no_device_of_this_name failed: "
        "No such file or directory";
    static const char rate[] = "soloist-shim: pcm rate 44100 refused (near=48000)";
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 44100, 2};
    pa_stream *stream = pa_stream_new(context, "not said again", &spec, NULL);
    const char *said;

    setenv("APULSE_PLAYBACK_DEVICE", "plug:no_device_of_this_name", 1);
    said_begin();
    check("unknown name: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    try_again(stream, 5);
    said = said_end();
    check("unknown name: the device is not open", stream->pcm != NULL, 0);
    check("unknown name: said once in six tries", lines_starting(said, unknown), 1);

    /* The raw test device is held at 48 kHz; the stream is at 44.1 kHz. */
    setenv("APULSE_PLAYBACK_DEVICE", "held48", 1);
    said_begin();
    try_again(stream, 6);
    said = said_end();
    check("refused rate: the device is not open", stream->pcm != NULL, 0);
    check("refused rate: said once in six tries", lines_equal(said, rate), 1);

    setenv("APULSE_PLAYBACK_DEVICE", "plug:no_device_of_this_name", 1);
    said_begin();
    try_again(stream, 3);
    said = said_end();
    check("unknown name again: said once in three tries", lines_starting(said, unknown), 1);

    check("not said again: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/*
 * What ALSA says about a device it does not open is on the library's
 * line. The test device with a field it does not know says which field.
 */
static void
alsa_explains(pa_context *context)
{
    static const char line[] =
        "soloist-shim: pcm open broken48 failed: Invalid argument "
        "(ALSA: shim_fixed: unknown or malformed field nonsense)";
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream = pa_stream_new(context, "alsa explains", &spec, NULL);
    const char *said;

    setenv("APULSE_PLAYBACK_DEVICE", "broken48", 1);
    said_begin();
    check("alsa explains: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    try_again(stream, 2);
    said = said_end();
    check("alsa explains: the device is not open", stream->pcm != NULL, 0);
    check("alsa explains: the line holds what ALSA said, once in three tries", lines_equal(said, line), 1);
    check("alsa explains: no other line says failed", lines_with(said, "failed"), 1);

    check("alsa explains: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/* The milliseconds the stream's timer was set ahead; -1 without a timer. */
static int
wait_set(pa_stream *stream)
{
    return timer_set_ms(stream->acquire_ev);
}

/* The timer of the stream comes due: the open is tried as it tries it. */
static void
timer_due(pa_context *context, pa_stream *stream)
{
    closes_done();
    acquire_retry(context->api, stream->acquire_ev, NULL, stream);
}

/* The stream is paused (1) or told to play (0), as the loop does it. */
static void
told_to(pa_stream *stream, uint32_t paused)
{
    pa_operation *operation = shim_op_new(stream->c->api, cork_run);

    operation->s = stream;
    operation->idx = paused;
    cork_run(operation);
}

/* The stream is flushed, as the loop does it. */
static void
flushed(pa_stream *stream)
{
    pa_operation *operation = shim_op_new(stream->c->api, flush_run);

    operation->s = stream;
    flush_run(operation);
}

/*
 * A start as Soloist makes it, with a hand-over file named and not there:
 * the stream is connected paused, paused once more, filled, and then told
 * to play. The connect tries the card, once.
 *
 * While another program holds the card the stream has no device, and the
 * client is told 0 for both positions from before the fill until the card
 * is the stream's: the count stands and what was written is kept. When the
 * other program lets go, the stream's timer opens the device, the client
 * is told all it has written, and the device is given what was kept.
 *
 * A card that is free is opened at the connect and kept, not started and
 * given nothing, until the stream is told to play; no second open follows.
 * The client is told the positions as they are counted.
 *
 * A stream the client keeps is filled again after a flush: the next track
 * as Soloist starts it is a pause, a flush, the fill, and the word to play.
 * The flush of a paused stream without a device is the same try as the
 * connect, with the same two ends. A flush tries nothing while the file is
 * there, while the stream waits to play, and after the disconnect.
 *
 * With no hand-over file named the connect tries nothing, and a card that
 * is held when the stream is told to play is told with the count. With the
 * file there the connect tries nothing either.
 *
 * The test device is not opened for as long as the file of its
 * configuration is there: its open finds it busy.
 */
static void
held_card(pa_context *context)
{
    static const int16_t samples[2 * 8192];
    const char *wait_line = "soloist-shim: pcm wait plug:busy48";
    const char *open_line = "soloist-shim: pcm open plug:busy48 period=";
    char busy[] = "/tmp/shim-open-test-XXXXXX";
    char path[] = "/tmp/shim-open-test-XXXXXX";
    char text[400];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream;
    const pa_timing_info *told;
    const char *said;
    int64_t write_told, read_told;
    int fd = mkstemp(busy), fd_path = mkstemp(path);
    unsigned turn;

    check("card: the files are made", fd >= 0 && fd_path >= 0, 1);
    if (fd >= 0)
        close(fd);
    if (fd_path >= 0)
        close(fd_path);
    if (fd < 0 || fd_path < 0)
        return;
    check("card: the hand-over file is named and not there", unlink(path), 0);
    snprintf(text, sizeof(text),
             "pcm.busy48 { type shim_fixed  rate 48000  period 1024  periods 8  busy_while \"%s\" }\n", busy);
    check("card: the device is added", add_config(text), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:busy48", 1);
    setenv("APULSE_YIELD_PATH", path, 1);

    /* Another program holds the card. */
    stream = pa_stream_new(context, "held card", &spec, NULL);
    said_begin();
    check("held card: connect, paused",
          pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    said = said_end();
    check("held card: the connect tried the card and found it held, said once", lines_starting(said, wait_line), 1);
    check("held card: it is not the hand-over file that is said", lines_with(said, "the hand-over file"), 0);
    check("held card: the stream has no device", stream->pcm != NULL, 0);
    check("held card: nothing is tried again while the stream is paused", wait_set(stream), -1);
    told = pa_stream_get_timing_info(stream);
    check("held card, nothing written: the write position told", told->write_index, 0);
    check("held card, nothing written: the read position told", told->read_index, 0);
    told_to(stream, 1);
    check("held card: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("held card, filled: the write position told is 0", told->write_index, 0);
    check("held card, filled: the read position told is 0", told->read_index, 0);
    check("held card, filled: the count stands", stream->timing.write_index, sizeof(samples));
    check("held card, filled: what was written is kept", ring_readable(stream->rb), sizeof(samples));
    check("held card, filled: the fill sets no timer", wait_set(stream), -1);
    said_begin();
    told_to(stream, 0);
    said = said_end();
    check("held card, told to play: the card is tried and still held, said once", lines_starting(said, wait_line), 1);
    check("held card, told to play: the stream has no device", stream->pcm != NULL, 0);
    check("held card, told to play: the first wait is set", wait_set(stream), 50);
    told = pa_stream_get_timing_info(stream);
    check("held card, told to play: the write position told is 0", told->write_index, 0);
    check("held card, told to play: the read position told is 0", told->read_index, 0);
    check("held card, told to play: the count stands", stream->timing.write_index, sizeof(samples));
    check("held card, told to play: what was written is kept", ring_readable(stream->rb), sizeof(samples));

    /* The other program lets go: the stream's timer opens the device. */
    check("held card: the other program lets go", unlink(busy), 0);
    said_begin();
    timer_due(context, stream);
    said = said_end();
    check("held card, let go: the device is open", stream->pcm != NULL, 1);
    check("held card, let go: the open is said", lines_starting(said, open_line), 1);
    told = pa_stream_get_timing_info(stream);
    write_told = told->write_index;
    read_told = told->read_index;
    check("held card, let go: the write position told is all that was written", write_told, sizeof(samples));
    check("held card, let go: the read position told is within it", read_told >= 0 && read_told <= write_told, 1);
    for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("held card: the device took what was kept", ring_readable(stream->rb), 0);
    check("held card: the device runs", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_RUNNING);
    told = pa_stream_get_timing_info(stream);
    check("held card, played: the write position told has not stepped back", told->write_index >= write_told, 1);
    check("held card, played: the read position told has not stepped back", told->read_index >= read_told, 1);
    check("held card: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    /* The card is free. */
    stream = pa_stream_new(context, "free card", &spec, NULL);
    said_begin();
    check("free card: connect, paused",
          pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    said = said_end();
    check("free card: the connect opens the device", stream->pcm != NULL, 1);
    check("free card: the open is said, once", lines_starting(said, open_line), 1);
    check("free card: nothing is said of a wait", lines_with(said, "pcm wait"), 0);
    check("free card: no timer is set", wait_set(stream), -1);
    told_to(stream, 1);
    check("free card: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    for (turn = 0; turn < 8; turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("free card, filled: the device is given nothing while the stream is paused", ring_readable(stream->rb), sizeof(samples));
    check("free card, filled: the device has not started", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_PREPARED);
    told = pa_stream_get_timing_info(stream);
    check("free card, filled: the write position told is the count", told->write_index, sizeof(samples));
    check("free card, filled: the read position told", told->read_index, 0);
    said_begin();
    told_to(stream, 0);
    said = said_end();
    check("free card, told to play: no second open", lines_with(said, "pcm open"), 0);
    check("free card, told to play: no timer is set", wait_set(stream), -1);
    for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("free card: the device took what was written", ring_readable(stream->rb), 0);
    check("free card: the device runs", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_RUNNING);
    told = pa_stream_get_timing_info(stream);
    check("free card, played: the write position told is the count", told->write_index, sizeof(samples));
    check("free card, played: the read position told is within it", told->read_index >= 0 && told->read_index <= told->write_index, 1);

    /* The hand-over file appears while the stream holds the card: the card
     * is given up, as at every hand-over. */
    fd_path = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("free card: the hand-over file appears", fd_path >= 0, 1);
    if (fd_path >= 0)
        close(fd_path);
    shim_stream_maybe_yield(stream);
    check("free card, handed over: the device is closed", stream->pcm != NULL, 0);
    check("free card: the hand-over file is removed", unlink(path), 0);
    check("free card: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    /* A free card, and the hand-over file appears before the stream is
     * told to play: the card that was kept is given up. */
    stream = pa_stream_new(context, "free card, handed over while paused", &spec, NULL);
    check("kept card: connect, paused",
          pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    check("kept card: the connect opens the device", stream->pcm != NULL, 1);
    check("kept card: the library's own look for the file is set, 50 ms ahead", timer_set_ms(stream->yield_ev), 50);
    fd_path = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("kept card: the hand-over file appears", fd_path >= 0, 1);
    if (fd_path >= 0)
        close(fd_path);
    shim_stream_maybe_yield(stream);
    check("kept card, handed over: the device is closed", stream->pcm != NULL, 0);
    told = pa_stream_get_timing_info(stream);
    check("kept card, handed over: the write position told is 0", told->write_index, 0);
    check("kept card, handed over: the read position told is 0", told->read_index, 0);
    check("kept card: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    /* The file is there and the card is held: the connect tries nothing. */
    fd = open(busy, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("file there: the other program holds the card again", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
    stream = pa_stream_new(context, "held card, the file there", &spec, NULL);
    said_begin();
    check("file there: connect, paused",
          pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    said = said_end();
    check("file there: the connect does not try the card", lines_with(said, "pcm "), 0);
    check("file there: the stream has no device", stream->pcm != NULL, 0);
    check("file there: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    check("file there: the hand-over file is removed", unlink(path), 0);

    /* A stream that had the card and gave it up at a hand-over. The file
     * goes while another program still holds the card, and the next fill
     * begins. */
    check("kept stream: the other program has let go of the card", unlink(busy), 0);
    stream = pa_stream_new(context, "kept stream", &spec, NULL);
    check("kept stream: connect, paused",
          pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    told_to(stream, 1);
    check("kept stream: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    told_to(stream, 0);
    for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("kept stream: the device runs", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_RUNNING);
    told_to(stream, 1);
    fd_path = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("kept stream: the hand-over file appears", fd_path >= 0, 1);
    if (fd_path >= 0)
        close(fd_path);
    shim_stream_maybe_yield(stream);
    check("kept stream, handed over: the device is closed", stream->pcm != NULL, 0);
    closes_done();
    fd = open(busy, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("kept stream: another program holds the card", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
    check("kept stream: the hand-over file goes", unlink(path), 0);
    told_to(stream, 1);
    said_begin();
    flushed(stream);
    said = said_end();
    check("kept stream, flushed: the flush tried the card and found it held, said once", lines_starting(said, wait_line), 1);
    check("kept stream, flushed: the stream has no device", stream->pcm != NULL, 0);
    check("kept stream, flushed: nothing is tried again while the stream is paused", wait_set(stream), -1);
    check("kept stream: the fill", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("kept stream, filled: the write position told is 0", told->write_index, 0);
    check("kept stream, filled: the read position told is 0", told->read_index, 0);
    check("kept stream, filled: the count stands", stream->timing.write_index, sizeof(samples));
    check("kept stream, filled: what was written is kept", ring_readable(stream->rb), sizeof(samples));
    check("kept stream, filled: the fill sets no timer", wait_set(stream), -1);
    said_begin();
    told_to(stream, 0);
    said = said_end();
    check("kept stream, told to play: the wait is not said a second time", lines_starting(said, wait_line), 0);
    check("kept stream, told to play: the stream has no device", stream->pcm != NULL, 0);
    check("kept stream, told to play: the first wait is set", wait_set(stream), 50);
    told = pa_stream_get_timing_info(stream);
    check("kept stream, told to play: the write position told is 0", told->write_index, 0);
    check("kept stream, told to play: the read position told is 0", told->read_index, 0);

    /* A flush while the stream waits to play is no try of its own. */
    turn = (unsigned)stream->busy_waits;
    said_begin();
    flushed(stream);
    said = said_end();
    check("kept stream, flushed while it waits: the card is not tried", (unsigned)stream->busy_waits, turn);
    check("kept stream, flushed while it waits: nothing is said of the card", lines_with(said, "pcm wait") + lines_with(said, "pcm open"), 0);
    check("kept stream, flushed while it waits: the wait stands", wait_set(stream), 50);
    check("kept stream: the fill after it", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);

    /* The other program lets go: the stream's timer opens the device. */
    check("kept stream: the other program lets go", unlink(busy), 0);
    said_begin();
    timer_due(context, stream);
    said = said_end();
    check("kept stream, let go: the device is open", stream->pcm != NULL, 1);
    check("kept stream, let go: the open is said", lines_starting(said, open_line), 1);
    told = pa_stream_get_timing_info(stream);
    check("kept stream, let go: the write position told is all that was written", told->write_index, sizeof(samples));
    for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("kept stream: the device took what was kept", ring_readable(stream->rb), 0);
    check("kept stream: the device runs again", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_RUNNING);

    /* The same stream gives the card up once more. The file goes and the
     * card is free when the next fill begins: the flush opens the device
     * and keeps it. */
    told_to(stream, 1);
    fd_path = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("kept stream: the hand-over file appears again", fd_path >= 0, 1);
    if (fd_path >= 0)
        close(fd_path);
    shim_stream_maybe_yield(stream);
    check("kept stream, handed over again: the device is closed", stream->pcm != NULL, 0);
    closes_done();
    told_to(stream, 1);
    said_begin();
    flushed(stream);
    said = said_end();
    check("kept stream, the file there: the flush does not try the card", lines_with(said, "pcm wait") + lines_with(said, "pcm open"), 0);
    check("kept stream, the file there: the stream has no device", stream->pcm != NULL, 0);
    check("kept stream: the hand-over file goes again", unlink(path), 0);
    said_begin();
    flushed(stream);
    said = said_end();
    check("kept stream, free card: the flush opens the device", stream->pcm != NULL, 1);
    check("kept stream, free card: the open is said, once", lines_starting(said, open_line), 1);
    check("kept stream, free card: no timer is set", wait_set(stream), -1);
    check("kept stream, free card: the fill", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    for (turn = 0; turn < 8; turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("kept stream, free card, filled: the device is given nothing while the stream is paused", ring_readable(stream->rb), sizeof(samples));
    check("kept stream, free card, filled: the device has not started", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_PREPARED);
    told = pa_stream_get_timing_info(stream);
    check("kept stream, free card, filled: the write position told is the count", told->write_index, sizeof(samples));
    check("kept stream, free card, filled: the read position told", told->read_index, 0);
    said_begin();
    told_to(stream, 0);
    said = said_end();
    check("kept stream, free card, told to play: no second open", lines_with(said, "pcm open"), 0);
    for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("kept stream, free card: the device took what was written", ring_readable(stream->rb), 0);
    check("kept stream, free card: the device runs", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_RUNNING);

    /* After the disconnect a flush opens nothing. */
    told_to(stream, 1);
    check("kept stream: disconnect", pa_stream_disconnect(stream), 0);
    closes_done();
    said_begin();
    flushed(stream);
    said = said_end();
    check("kept stream, disconnected: a flush opens no device", stream->pcm != NULL, 0);
    check("kept stream, disconnected: nothing is said of the card", lines_with(said, "pcm wait") + lines_with(said, "pcm open"), 0);
    pa_stream_unref(stream);
    closes_done();
    fd = open(busy, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("kept stream: another program holds the card at the end", fd >= 0, 1);
    if (fd >= 0)
        close(fd);

    /* No hand-over file is named, and the card is held. */
    unsetenv("APULSE_YIELD_PATH");
    stream = pa_stream_new(context, "held card, no file named", &spec, NULL);
    said_begin();
    check("no file named: connect, paused",
          pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    said = said_end();
    check("no file named: the connect does not try the card", lines_with(said, "pcm "), 0);
    check("no file named: the stream has no device", stream->pcm != NULL, 0);
    told_to(stream, 1);
    said_begin();
    flushed(stream);
    said = said_end();
    check("no file named: a flush does not try the card", lines_with(said, "pcm wait") + lines_with(said, "pcm open"), 0);
    check("no file named, flushed: the stream has no device", stream->pcm != NULL, 0);
    check("no file named: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    told = pa_stream_get_timing_info(stream);
    check("no file named, filled: the write position told is the count", told->write_index, sizeof(samples));
    check("no file named, filled: the read position told", told->read_index, 0);
    said_begin();
    told_to(stream, 0);
    said = said_end();
    check("no file named, told to play: the card is tried and held, said once", lines_starting(said, wait_line), 1);
    check("no file named, told to play: the stream has no device", stream->pcm != NULL, 0);
    check("no file named, told to play: the first wait is set", wait_set(stream), 50);
    told = pa_stream_get_timing_info(stream);
    check("no file named, told to play: the write position told is the count", told->write_index, sizeof(samples));
    check("no file named, told to play: the read position told", told->read_index, 0);
    check("no file named: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();

    check("card: the other program's file is removed at the end", unlink(busy), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/*
 * A device that is not opened is tried again after 50, 100, 200, 400 and
 * then every 800 ms: when ALSA does not know the name, and the same when
 * the device is opened and refuses the stream.
 */
static void
waits_grow(pa_context *context, const char *device, const char *name)
{
    static const int expected[] = {50, 100, 200, 400, 800, 800, 800};
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 1};
    pa_stream *stream = pa_stream_new(context, name, &spec, NULL);
    char what[96];
    unsigned k;

    setenv("APULSE_PLAYBACK_DEVICE", device, 1);
    said_begin();
    check("waits: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    for (k = 0; k < sizeof(expected) / sizeof(expected[0]); k++)
    {
        snprintf(what, sizeof(what), "%s: the wait before try %u", name, k + 2);
        check(what, wait_set(stream), expected[k]);
        timer_due(context, stream);
    }
    said_end();
    check("waits: the device is not open", stream->pcm != NULL, 0);
    check("waits: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/* The stream's device was opened this long ago. */
static void
opened_ago(pa_stream *stream, long ms)
{
    clock_gettime(CLOCK_MONOTONIC, &stream->opened_at);
    stream->opened_at.tv_sec -= ms / 1000;
    stream->opened_at.tv_nsec -= (ms % 1000) * 1000000L;
    if (stream->opened_at.tv_nsec < 0)
    {
        stream->opened_at.tv_sec -= 1;
        stream->opened_at.tv_nsec += 1000000000L;
    }
}

/*
 * A device that ALSA opens and that dies in its first moments, with ALSA
 * itself: the far end of the test device is gone for as long as a file is
 * there, and the device opens all the same. It is waited for as a device
 * is that is not opened: 50, 100, 200, 400 and then every 800 ms, and not
 * every 50 ms for as long as it stays that way. An open that is refused in
 * between is one more step of the same row. A device that dies within 800
 * ms of its open has died at once; one that stayed whole for longer starts
 * the row anew. The function that takes the dead device away is the one
 * the I/O path defers for it.
 */
static void
dies_at_once(pa_context *context)
{
    static const int expected[] = {50, 100, 200, 400, 800, 800, 800};
    char hang[] = "/tmp/shim-open-test-XXXXXX";
    char text[300];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream;
    char what[96];
    unsigned k;
    int fd = mkstemp(hang);

    check("dies at once: the file is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    snprintf(text, sizeof(text),
             "pcm.dies48 { type shim_fixed  rate 48000  period 1024  periods 8"
             "  hangs_up_when \"%s\" }\n", hang);
    check("dies at once: the device is added", add_config(text), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:dies48", 1);
    unsetenv("APULSE_YIELD_PATH");

    said_begin();
    stream = pa_stream_new(context, "dies at once", &spec, NULL);
    check("dies at once: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    check("dies at once: the device is open", stream->pcm != NULL, 1);
    for (k = 0; k < sizeof(expected) / sizeof(expected[0]); k++)
    {
        stream_reopen_pcm(stream);
        snprintf(what, sizeof(what), "dies at once: the wait after death %u", k + 1);
        check(what, wait_set(stream), expected[k]);
        timer_due(context, stream);
        snprintf(what, sizeof(what), "dies at once: the device is opened again after death %u", k + 1);
        check(what, stream->pcm != NULL, 1);
    }

    /* A device that dies 700 ms after its open has died at once, and the
     * row goes on. One that stayed whole for 900 ms starts the row anew. */
    opened_ago(stream, 700);
    stream_reopen_pcm(stream);
    check("dies at once: 700 ms after its open, the row goes on", wait_set(stream), 800);
    timer_due(context, stream);
    check("dies at once: opened again after 700 ms", stream->pcm != NULL, 1);
    opened_ago(stream, 900);
    stream_reopen_pcm(stream);
    check("dies at once: after 900 ms whole, the wait is the first of the row", wait_set(stream), 50);
    timer_due(context, stream);
    check("dies at once: opened again", stream->pcm != NULL, 1);

    /* It dies at once again, and the next open is refused: ALSA does not
     * know the name. The refused open is one more step of the row, and so
     * is the death of the device that is opened after it. */
    stream_reopen_pcm(stream);
    check("dies at once, then refused: the wait after the death", wait_set(stream), 100);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:no_device_of_this_name", 1);
    timer_due(context, stream);
    check("dies at once, then refused: the device is not open", stream->pcm != NULL, 0);
    check("dies at once, then refused: the wait after the refused open", wait_set(stream), 200);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:dies48", 1);
    timer_due(context, stream);
    check("dies at once, then refused: the device is open", stream->pcm != NULL, 1);
    stream_reopen_pcm(stream);
    check("dies at once, then refused: the wait after the next death", wait_set(stream), 400);
    timer_due(context, stream);
    said_end();

    check("dies at once: the file is removed", unlink(hang), 0);
    check("dies at once: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/*
 * A stream whose every flush replaces its device, as after a prepare that
 * once left a device dead on it, with ALSA itself and a device that is
 * whole. Flushed while it plays, five times in a row, each replacement is
 * waited for 50 ms: a device that is replaced without having failed has not
 * died at once, however lately it was opened. The call that takes the
 * device away is the one the loop's next turn makes. Paused and then
 * emptied, as Soloist changes a track, the device is replaced inside the
 * flush and no timer is left.
 */
static void
replaced_at_each_flush(pa_context *context)
{
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream;
    char what[96];
    unsigned k;

    check("replaced: the device is added",
          add_config("pcm.whole48 { type shim_fixed  rate 48000  period 1024  periods 8 }\n"), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:whole48", 1);
    unsetenv("APULSE_YIELD_PATH");
    said_begin();
    stream = pa_stream_new(context, "replaced at each flush", &spec, NULL);
    check("replaced: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    check("replaced: the device is open", stream->pcm != NULL, 1);
    stream->drop_unsafe = 1;
    for (k = 0; k < 5; k++)
    {
        flushed(stream);
        snprintf(what, sizeof(what), "replaced: flush %u asks for the device to be taken away", k + 1);
        check(what, stream->reopen_due, 1);
        stream->reopen_due = 0;
        stream_reopen_pcm(stream);
        snprintf(what, sizeof(what), "replaced: the wait after flush %u", k + 1);
        check(what, wait_set(stream), 50);
        timer_due(context, stream);
        snprintf(what, sizeof(what), "replaced: the device is open again after flush %u", k + 1);
        check(what, stream->pcm != NULL, 1);
    }
    told_to(stream, 1);
    for (k = 0; k < 5; k++)
    {
        flushed(stream);
        snprintf(what, sizeof(what), "replaced, paused: the device is open after flush %u", k + 1);
        check(what, stream->pcm != NULL, 1);
        snprintf(what, sizeof(what), "replaced, paused: no timer is left after flush %u", k + 1);
        check(what, wait_set(stream), -1);
    }
    said_end();
    check("replaced: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/*
 * The card is handed over in the moment the device is found dead, with
 * ALSA itself; the function is the one the I/O path defers for a dead
 * device. The device is given up as at every hand-over, and the library
 * says so in the words of a hand-over. The client writes when the library
 * tells it there is room, as Soloist does: while the file is there, and
 * the stream's timer opens the device once the file is gone; or only after
 * the file has gone, and the write itself opens it.
 */
static void
dead_device_handed_over(pa_context *context, int writes_late)
{
    static const int16_t samples[2 * 8192];
    char path[] = "/tmp/shim-open-test-XXXXXX";
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream = pa_stream_new(context, "dead device, handed over", &spec, NULL);
    const char *said;
    unsigned turn;
    size_t room;
    int fd = mkstemp(path);

    check("dead: the file is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    check("dead: the file is not there at the start", unlink(path), 0);
    setenv("APULSE_YIELD_PATH", path, 1);

    check("dead: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    check("dead: the device is open", stream->pcm != NULL, 1);
    check("dead: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("dead: the device plays", snd_pcm_state(stream->pcm), SND_PCM_STATE_RUNNING);

    /* The device takes no more, and the client fills the buffer. */
    while ((room = pa_stream_writable_size(stream)) > 0)
    {
        if (room > sizeof(samples))
            room = sizeof(samples);
        pa_stream_write(stream, samples, room, NULL, 0, PA_SEEK_RELATIVE);
    }
    check("dead: the buffer is full", pa_stream_writable_size(stream), 0);

    /* The file appears, and the device is found dead in the same turn. */
    fd = open(path, O_WRONLY | O_CREAT, 0600);
    check("dead: the file is made again", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
    said_begin();
    stream_reopen_pcm(stream);
    closes_done();
    said = said_end();
    check("dead: the device is closed", stream->pcm != NULL, 0);
    check("dead: said as a hand-over", lines_equal(said, "soloist-shim: pcm close handed off keep=1"), 1);
    check("dead: no reopen is said", lines_with(said, "pcm dead"), 0);
    check("dead: there is room for the client", pa_stream_writable_size(stream) > 0, 1);
    check("dead: no timer before the client writes", stream->acquire_ev != NULL, 0);

    said_begin();
    if (!writes_late)
    {
        /* The client goes on as before: it writes when there is room. */
        if (pa_stream_writable_size(stream) >= sizeof(samples))
            pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE);
        check("dead: the client's write sets the timer, 50 ms", wait_set(stream), 50);
        if (stream->acquire_ev)
            timer_due(context, stream);
        check("dead: while the file is there the device stays closed", stream->pcm != NULL, 0);
        check("dead: and the timer is set again, 50 ms", wait_set(stream), 50);
        /* The file goes. The stream's timer opens the device. */
        check("dead: the file is removed", unlink(path), 0);
        if (stream->acquire_ev)
            timer_due(context, stream);
    }
    else
    {
        /* The file goes before the client has written: its write opens
         * the device. */
        check("dead: the file is removed", unlink(path), 0);
        check("dead: nothing opens the device before the client writes", stream->pcm != NULL, 0);
        if (pa_stream_writable_size(stream) >= sizeof(samples))
            pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE);
    }
    check("dead: with the file gone the device is open again", stream->pcm != NULL, 1);
    for (turn = 0; turn < 10000 && stream->pcm && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("dead: the device took what the client wrote", ring_readable(stream->rb), 0);
    check("dead: the device plays again", stream->pcm && snd_pcm_state(stream->pcm) == SND_PCM_STATE_RUNNING, 1);
    said = said_end();
    check("dead: one open is said", lines_with(said, "pcm open plug:held48 period="), 1);
    check("dead: nothing failed", lines_with(said, "failed"), 0);

    unsetenv("APULSE_YIELD_PATH");
    check("dead: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
}

/*
 * A paused stream is flushed and its device is dead, with ALSA itself and
 * with no hand-over file named. The device is one on which a prepare once
 * left the far end dead; the library keeps that in mind for the stream, and
 * the test sets the mark such a prepare leaves. The flush closes the
 * device, waits for the close and opens the card before it returns: the
 * stream has a device again, not started, before the client fills it, and
 * no timer is left to try the card. Told to play, it plays what was filled.
 */
static void
dead_at_a_paused_flush(pa_context *context)
{
    static const int16_t samples[2 * 8192];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream = pa_stream_new(context, "dead at a paused flush", &spec, NULL);
    const pa_timing_info *told;
    const char *said;
    unsigned turn;

    unsetenv("APULSE_YIELD_PATH");
    check("dead at a flush: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    check("dead at a flush: the device is open", stream->pcm != NULL, 1);
    check("dead at a flush: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    for (turn = 0; turn < 10000 && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("dead at a flush: the device plays", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_RUNNING);

    told_to(stream, 1);
    stream->drop_unsafe = 1;
    said_begin();
    flushed(stream);
    said = said_end();
    check("dead at a flush: the dead device is said, once", lines_equal(said, "soloist-shim: pcm dead, reopen scheduled"), 1);
    check("dead at a flush: its close has returned when the flush returns", __sync_fetch_and_add(&pcm_closes_in_flight, 0), 0);
    check("dead at a flush: the stream has a device when the flush returns", stream->pcm != NULL, 1);
    check("dead at a flush: one open is said", lines_with(said, "pcm open plug:held48 period="), 1);
    check("dead at a flush: nothing failed", lines_with(said, "failed"), 0);
    check("dead at a flush: nothing is waited for", lines_with(said, "pcm wait"), 0);
    check("dead at a flush: no timer is left", wait_set(stream), -1);
    check("dead at a flush: no reopen is waited for", stream->reopen_wait, 0);
    check("dead at a flush: the device has not started", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_PREPARED);

    /* The fill, and the word to play. */
    check("dead at a flush: the fill", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    for (turn = 0; turn < 8; turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("dead at a flush, filled: the device is given nothing while the stream is paused", ring_readable(stream->rb), sizeof(samples));
    told = pa_stream_get_timing_info(stream);
    check("dead at a flush, filled: the write position told is the count", told->write_index, sizeof(samples));
    said_begin();
    told_to(stream, 0);
    said = said_end();
    check("dead at a flush, told to play: no second open", lines_with(said, "pcm open"), 0);
    for (turn = 0; turn < 10000 && stream->pcm && ring_readable(stream->rb); turn++)
        io_cb(context->api, NULL, -1, PA_IO_EVENT_OUTPUT, stream);
    check("dead at a flush, told to play: the device took what was filled", ring_readable(stream->rb), 0);
    check("dead at a flush, told to play: the device plays", stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_RUNNING);

    check("dead at a flush: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    closes_done();
}

/* No holder of a card is read from the system here, but the one file below,
 * which has the form of a card's status and names this very program. */
static const char *card_status;

static int
status_glob(const char *pattern, int flags, int (*failed)(const char *, int), glob_t *found)
{
    return (glob)(card_status ? card_status : pattern, flags, failed, found);
}

/*
 * A close that does not return. The library closes a device on a thread of
 * its own and opens none while such a close is on its way: on a card that
 * takes one client the open would find it busy. A close that is away for
 * three seconds is said, once, and is waited for no more: the next try opens
 * the device. The test device here does not return from its close for as long
 * as the file is there.
 */
static void
close_that_stays(pa_context *context)
{
    static const int expected[] = {50, 100, 200, 400, 800, 800, 800, 800, 800};
    const char *line = "soloist-shim: pcm wait plug:stays48: an earlier close of the device has not returned, the device is opened without it";
    const struct timespec nearly = {2, 0}, rest = {1, 200 * 1000000L};
    char path[] = "/tmp/shim-open-test-XXXXXX";
    char text[400];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *first, *second, *third;
    const char *said;
    unsigned k;
    int fd = mkstemp(path);

    check("stays: the file is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    snprintf(text, sizeof(text),
             "pcm.stays48 { type shim_fixed  rate 48000  period 1024  periods 8  close_waits_for \"%s\" }\n", path);
    check("stays: the device is added", add_config(text), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:stays48", 1);

    /* A stream has the device and lets it go: the close does not return. */
    first = pa_stream_new(context, "stays, first", &spec, NULL);
    check("stays: connect", pa_stream_connect_playback(first, NULL, NULL, 0, NULL, NULL), 0);
    check("stays: the device is open", first->pcm != NULL, 1);
    check("stays: disconnect", pa_stream_disconnect(first), 0);
    pa_stream_unref(first);
    check("stays: the close is on its way", __sync_fetch_and_add(&pcm_closes_in_flight, 0), 1);

    /* The next stream waits. It is the time that counts and not the tries:
     * ten of them, and two seconds, and the close is still waited for. */
    second = pa_stream_new(context, "stays, second", &spec, NULL);
    said_begin();
    check("stays: connect while the close is on its way", pa_stream_connect_playback(second, NULL, NULL, 0, NULL, NULL), 0);
    for (k = 0; k < 9; k++)
    {
        snprintf(text, sizeof(text), "stays: the wait before try %u", k + 2);
        check(text, wait_set(second), expected[k]);
        acquire_retry(context->api, second->acquire_ev, NULL, second);
    }
    nanosleep(&nearly, NULL);
    acquire_retry(context->api, second->acquire_ev, NULL, second);
    said = said_end();
    check("stays: the thread that closes has its name", thread_is_there("shim-close"), 1);
    check("stays: no device while the close is waited for", second->pcm != NULL, 0);
    check("stays: and nothing is said of it", lines_with(said, "has not returned"), 0);
    check("stays: nothing is called failed", lines_with(said, "failed"), 0);
    check("stays: the next try is set", wait_set(second), 800);

    /* While the hand-over file is there it is the file that keeps the
     * device closed, and that is what is said, however old the close. */
    nanosleep(&rest, NULL);
    setenv("APULSE_YIELD_PATH", "/dev/null", 1);
    said_begin();
    for (k = 0; k < 9; k++)
        shim_stream_acquire(second);
    said = said_end();
    unsetenv("APULSE_YIELD_PATH");
    check("stays: under a hand-over the file is what is said, once", lines_with(said, "the hand-over file /dev/null is there"), 1);
    check("stays: under a hand-over the close is not said", lines_with(said, "has not returned"), 0);

    /* Three seconds are over: said, and the stream has its device. */
    said_begin();
    acquire_retry(context->api, second->acquire_ev, NULL, second);
    said = said_end();
    check("stays: after three seconds it is said", lines_equal(said, line), 1);
    check("stays: and the device is open", second->pcm != NULL, 1);
    check("stays: the open is said", lines_starting(said, "soloist-shim: pcm open plug:stays48 period="), 1);
    check("stays: the close is still away", __sync_fetch_and_add(&pcm_closes_in_flight, 0), 1);

    /* Nor does it keep any later stream waiting, or is it said again. */
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
    said_begin();
    third = pa_stream_new(context, "stays, third", &spec, NULL);
    check("stays: a later stream connects", pa_stream_connect_playback(third, NULL, NULL, 0, NULL, NULL), 0);
    said = said_end();
    check("stays: the later stream has its device at once", third->pcm != NULL, 1);
    check("stays: it is not said again", lines_with(said, "has not returned"), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:stays48", 1);

    /* A close that begins later is waited for as the first one was. */
    stream_release(second, 0);
    check("stays: a second close is on its way", __sync_fetch_and_add(&pcm_closes_in_flight, 0), 2);
    check("stays: and it is waited for", shim_stream_acquire(second), -1);

    /* The closes return, and the next try opens the device. */
    check("stays: the file is removed", unlink(path), 0);
    closes_done();
    check("stays: with the closes returned the device is open", shim_stream_acquire(second), 0);

    check("stays: disconnect of the second", pa_stream_disconnect(second), 0);
    pa_stream_unref(second);
    check("stays: disconnect of the third", pa_stream_disconnect(third), 0);
    pa_stream_unref(third);
    closes_done();
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/* A card that this program itself still holds is said to be held by it. */
static void
held_by_itself(void)
{
    char path[] = "/tmp/shim-open-test-XXXXXX", note[256] = "", own[32];
    int fd = mkstemp(path);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;

    check("held by itself: the status is made", f != NULL, 1);
    if (!f)
        return;
    fprintf(f, "state: RUNNING\nowner_pid   : %ld\n", (long)getpid());
    fclose(f);
    card_status = path;
    pcm_holders_note(note, sizeof(note));
    card_status = NULL;
    snprintf(own, sizeof(own), "=%ld", (long)getpid());
    check("held by itself: the program is named", strstr(note, own) != NULL, 1);
    check("held by itself: the status is removed", unlink(path), 0);
}

static double
clock_ms(clockid_t clock)
{
    struct timespec ts;

    clock_gettime(clock, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/*
 * Paused on a device that has stopped: the stream was told to play, got
 * the card and was paused before anything was played, so there is nothing
 * to keep running with silence. Such a device is ready for as long as it
 * is polled, and the loop must not turn on it: the processor time the
 * process uses during the pause says so. The card is still given up when
 * the hand-over file appears, and it is back when the stream is told to
 * play. Called with the loop running and the hand-over path set.
 */
static void
paused_on_a_stopped_device(pa_threaded_mainloop *mainloop, pa_context *context, const char *path)
{
    const struct timespec pause = {0, 500 * 1000 * 1000};
    const struct timespec step = {0, 20 * 1000 * 1000};
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream;
    double wall, processor;
    int fd, is_open, is_paused, state, waited, look;

    pa_threaded_mainloop_lock(mainloop);
    stream = pa_stream_new(context, "paused, the device stopped", &spec, NULL);
    check("paused: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    is_open = stream->pcm != NULL;
    state = is_open ? (int)snd_pcm_state(stream->pcm) : -1;
    pa_operation_unref(pa_stream_cork(stream, 1, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    check("paused: the device is open", is_open, 1);
    check("paused: the device has not started", state, SND_PCM_STATE_PREPARED);
    for (waited = 0, is_paused = 0; !is_paused && waited < 3000; waited += 20)
    {
        nanosleep(&step, NULL);
        pa_threaded_mainloop_lock(mainloop);
        is_paused = stream->paused;
        pa_threaded_mainloop_unlock(mainloop);
    }
    check("paused: the pause is taken", is_paused, 1);

    wall = clock_ms(CLOCK_MONOTONIC);
    processor = clock_ms(CLOCK_PROCESS_CPUTIME_ID);
    nanosleep(&pause, NULL);
    wall = clock_ms(CLOCK_MONOTONIC) - wall;
    processor = clock_ms(CLOCK_PROCESS_CPUTIME_ID) - processor;
    check("paused, the device stopped: the loop does not turn on it", processor * 2 < wall, 1);
    if (processor * 2 >= wall)
        fprintf(stderr, "paused, the device stopped: %.0f ms of processor time in %.0f ms\n", processor, wall);
    pa_threaded_mainloop_lock(mainloop);
    is_open = stream->pcm != NULL;
    look = timer_set_ms(stream->yield_ev);
    pa_threaded_mainloop_unlock(mainloop);
    check("paused, the device stopped: the device is kept", is_open, 1);
    check("paused, the device stopped: the library's own look goes on, 50 ms ahead", look, 50);

    /* The file: the card is given up with no call of the client. */
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("paused: the file appears", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
    for (waited = 0; is_open && waited < 3000; waited += 20)
    {
        nanosleep(&step, NULL);
        pa_threaded_mainloop_lock(mainloop);
        is_open = stream->pcm != NULL;
        pa_threaded_mainloop_unlock(mainloop);
    }
    check("paused: the file is there, the client made no call, the device is closed", is_open, 0);

    /* The file goes, and the stream is told to play. */
    check("paused: the file is removed", unlink(path), 0);
    closes_done();
    pa_threaded_mainloop_lock(mainloop);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    for (waited = 0; !is_open && waited < 3000; waited += 20)
    {
        nanosleep(&step, NULL);
        pa_threaded_mainloop_lock(mainloop);
        is_open = stream->pcm != NULL;
        pa_threaded_mainloop_unlock(mainloop);
    }
    check("paused: with the file gone, told to play, the device is open", is_open, 1);

    pa_threaded_mainloop_lock(mainloop);
    check("paused: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);
    closes_done();
}

/* Waits until the device has taken all the library holds, three seconds
 * at most; what is left, and the state of the device, are handed back. */
static size_t
taken_by_the_device(pa_threaded_mainloop *mainloop, pa_stream *stream, int *state)
{
    const struct timespec step = {0, 20 * 1000 * 1000};
    size_t left = 1;
    int waited;

    for (waited = 0; left && waited < 3000; waited += 20)
    {
        nanosleep(&step, NULL);
        pa_threaded_mainloop_lock(mainloop);
        left = ring_readable(stream->rb);
        *state = stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1;
        pa_threaded_mainloop_unlock(mainloop);
    }
    return left;
}

/*
 * A device that does not say it is ready before it has been started: its
 * descriptor wakes the loop only while the device runs, as that of a device
 * does that tells of room by a clock it starts with the stream. Such a
 * device starts when it is written to, so the library has to write to it
 * without being woken by it. A library that waits to be woken waits for
 * good: the device stays prepared and nothing sounds. The first audio after
 * the open is given to it, written before the stream was told to play or
 * after, and what the library holds at a recovery that prepared it anew.
 * Called with the loop running.
 */
static void
first_write(pa_threaded_mainloop *mainloop, pa_context *context, const char *path)
{
    static const int16_t samples[2 * 8192];
    const struct timespec pause = {0, 100 * 1000 * 1000};
    const struct timespec step = {0, 20 * 1000 * 1000};
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream;
    size_t left;
    int state = -1, fd, is_open, waited;

    check("quiet: the device is added",
          add_config("pcm.quiet48 { type shim_fixed  rate 48000  period 1024  periods 8  quiet_until_started 1 }\n"), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:quiet48", 1);

    /* As Soloist starts: connected paused, written to, told to play. */
    pa_threaded_mainloop_lock(mainloop);
    stream = pa_stream_new(context, "first write", &spec, NULL);
    check("quiet: connect, corked",
          pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    check("quiet: write, corked", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    left = taken_by_the_device(mainloop, stream, &state);
    check("quiet: written, then told to play: the device took it", left, 0);
    check("quiet: written, then told to play: the device runs", state, SND_PCM_STATE_RUNNING);

    /* A recovery prepares the device anew: it has stopped, and is quiet
     * again. What the library held at that moment is given to it with no
     * further call of the client: Soloist writes when the library has room,
     * and a library that holds a full buffer is not written to. */
    pa_threaded_mainloop_lock(mainloop);
    check("quiet: write before the recovery", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    shim_stream_poll_error(stream);
    state = stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1;
    left = ring_readable(stream->rb);
    pa_threaded_mainloop_unlock(mainloop);
    check("quiet: after the recovery the device has not started", state, SND_PCM_STATE_PREPARED);
    check("quiet: at the recovery the library holds audio", left > 0, 1);
    left = taken_by_the_device(mainloop, stream, &state);
    check("quiet: after the recovery the device took what the library held", left, 0);
    check("quiet: after the recovery the device runs", state, SND_PCM_STATE_RUNNING);

    /* The card is handed over and comes back: the device is opened anew,
     * has not started, and is given what is written all the same. */
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("quiet: the hand-over file appears", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
    for (waited = 0, is_open = 1; is_open && waited < 3000; waited += 20)
    {
        nanosleep(&step, NULL);
        pa_threaded_mainloop_lock(mainloop);
        is_open = stream->pcm != NULL;
        pa_threaded_mainloop_unlock(mainloop);
    }
    check("quiet: handed over, the device is closed", is_open, 0);
    check("quiet: the file is removed", unlink(path), 0);
    closes_done();
    pa_threaded_mainloop_lock(mainloop);
    check("quiet: write with the card back", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    is_open = stream->pcm != NULL;
    state = is_open ? (int)snd_pcm_state(stream->pcm) : -1;
    pa_threaded_mainloop_unlock(mainloop);
    check("quiet: the write opens the device again, and it has not started", state, SND_PCM_STATE_PREPARED);
    left = taken_by_the_device(mainloop, stream, &state);
    check("quiet: opened again, the device took what was written", left, 0);
    check("quiet: opened again, the device runs", state, SND_PCM_STATE_RUNNING);

    /* A device that runs says when it has room: nothing is left for the
     * loop's next turn by a write. */
    pa_threaded_mainloop_lock(mainloop);
    check("quiet: write to the running device", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    check("quiet: a running device is waited for", stream->first_write_pending, 0);
    pa_threaded_mainloop_unlock(mainloop);
    left = taken_by_the_device(mainloop, stream, &state);
    check("quiet: the running device took what was written", left, 0);
    pa_threaded_mainloop_lock(mainloop);
    check("quiet: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);
    closes_done();

    /* Told to play while the card is handed over: the stream's timer opens
     * the device when the file has gone, and what was written before is
     * given to it. */
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("quiet, timer: the hand-over file appears", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
    pa_threaded_mainloop_lock(mainloop);
    stream = pa_stream_new(context, "first write, opened by the timer", &spec, NULL);
    check("quiet, timer: connect, corked",
          pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    check("quiet, timer: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    nanosleep(&pause, NULL);
    pa_threaded_mainloop_lock(mainloop);
    is_open = stream->pcm != NULL;
    pa_threaded_mainloop_unlock(mainloop);
    check("quiet, timer: while the file is there the device stays closed", is_open, 0);
    check("quiet, timer: the file is removed", unlink(path), 0);
    left = taken_by_the_device(mainloop, stream, &state);
    check("quiet, timer: the timer opened the device and it took what was written", left, 0);
    check("quiet, timer: the device runs", state, SND_PCM_STATE_RUNNING);
    pa_threaded_mainloop_lock(mainloop);
    check("quiet, timer: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);
    closes_done();

    /* Told to play with nothing written: the first audio comes later. */
    pa_threaded_mainloop_lock(mainloop);
    stream = pa_stream_new(context, "first write, late", &spec, NULL);
    check("quiet, late: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    pa_threaded_mainloop_unlock(mainloop);
    nanosleep(&pause, NULL);
    pa_threaded_mainloop_lock(mainloop);
    state = stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1;
    check("quiet, late: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    pa_threaded_mainloop_unlock(mainloop);
    check("quiet, late: the device is open and has not started", state, SND_PCM_STATE_PREPARED);
    left = taken_by_the_device(mainloop, stream, &state);
    check("quiet, late: the device took what was written", left, 0);
    check("quiet, late: the device runs", state, SND_PCM_STATE_RUNNING);
    pa_threaded_mainloop_lock(mainloop);
    check("quiet, late: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);
    closes_done();
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/* The bytes in a file; -1 when it is not there. */
static long
bytes_in(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

/*
 * A device whose descriptor hangs up while the device itself goes on: the
 * far end has gone, and the device says so through its descriptor alone.
 * Its prepare succeeds and recovers nothing, and the descriptor reports the
 * error at every look, whatever is polled for. The loop must not turn on
 * it with a prepare at every turn, and the stream has a device that works
 * once there is one again. Twice: with nothing to play, and with audio in
 * the library. Called with the loop running. With refused the device does
 * not say what its descriptor reports, and answers that question with an
 * error: that is no less an error of the device.
 */
static void
descriptor_hung_up(pa_threaded_mainloop *mainloop, pa_context *context, int refused)
{
    static const int16_t samples[2 * 8192];
    const struct timespec settle = {0, 100 * 1000 * 1000};
    const struct timespec watch = {0, 500 * 1000 * 1000};
    const struct timespec step = {0, 20 * 1000 * 1000};
    char hang[] = "/tmp/shim-open-test-XXXXXX";
    char count[] = "/tmp/shim-open-test-XXXXXX";
    char text[400];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream;
    const char *said;
    double wall, processor;
    size_t left;
    long before, prepares;
    int fd, playing, state = -1, healthy, waited, deaths;
    unsigned failed = failures;

    fd = mkstemp(hang);
    check("hung up: the name of the file is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    check("hung up: the file is not there at the start", unlink(hang), 0);
    fd = mkstemp(count);
    check("hung up: the file for the count is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    snprintf(text, sizeof(text),
             "pcm.hung48%s { type shim_fixed  rate 48000  period 1024  periods 8"
             "  hangs_up_when \"%s\"  prepares_counted_in \"%s\"  hang_up_refused %d }\n",
             refused ? "refused" : "", hang, count, refused);
    check("hung up: the device is added", add_config(text), 0);
    setenv("APULSE_PLAYBACK_DEVICE", refused ? "plug:hung48refused" : "plug:hung48", 1);

    for (playing = 0; playing < 2; playing++)
    {
        pa_threaded_mainloop_lock(mainloop);
        stream = pa_stream_new(context, playing ? "hung up, playing" : "hung up, idle", &spec, NULL);
        check("hung up: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
        check("hung up: the device is open", stream->pcm != NULL, 1);
        if (playing)
            check("hung up: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
        pa_threaded_mainloop_unlock(mainloop);
        nanosleep(&settle, NULL);

        before = bytes_in(count);
        said_begin();
        fd = open(hang, O_WRONLY | O_CREAT | O_EXCL, 0600);
        check("hung up: the file appears", fd >= 0, 1);
        if (fd >= 0)
            close(fd);
        wall = clock_ms(CLOCK_MONOTONIC);
        processor = clock_ms(CLOCK_PROCESS_CPUTIME_ID);
        nanosleep(&watch, NULL);
        wall = clock_ms(CLOCK_MONOTONIC) - wall;
        processor = clock_ms(CLOCK_PROCESS_CPUTIME_ID) - processor;
        prepares = bytes_in(count) - before;
        said = said_end();
        deaths = lines_with(said, "pcm dead, reopen scheduled");
        printf("%s: %ld prepares and %.0f ms of processor time in %.0f ms with the descriptor hung up\n",
               playing ? "hung up, playing" : "hung up, idle", prepares, processor, wall);
        printf("%s: %d devices found dead and taken away in that time\n",
               playing ? "hung up, playing" : "hung up, idle", deaths);
        check(playing ? "hung up, playing: the loop does not turn on it" : "hung up, idle: the loop does not turn on it",
              processor * 2 < wall, 1);
        check(playing ? "hung up, playing: the device is not prepared at every turn"
                      : "hung up, idle: the device is not prepared at every turn",
              prepares <= 60, 1);
        /* Every device opened in that time dies at once. With the waits
         * growing it is four of them in 500 ms, after 0, 50, 150 and 350
         * ms; at a wait of 50 ms each time it is ten. */
        check(playing ? "hung up, playing: the device that died is opened again and dies again"
                      : "hung up, idle: the device that died is opened again and dies again",
              deaths >= 2, 1);
        check(playing ? "hung up, playing: a device that dies at once is opened less and less often"
                      : "hung up, idle: a device that dies at once is opened less and less often",
              deaths <= 5, 1);

        /* The far end is back: a device opened from now on is whole. */
        check("hung up: the file is removed", unlink(hang), 0);
        for (waited = 0, healthy = 0; !healthy && waited < 3000; waited += 20)
        {
            nanosleep(&step, NULL);
            before = bytes_in(count);
            nanosleep(&step, NULL);
            pa_threaded_mainloop_lock(mainloop);
            healthy = stream->pcm != NULL && bytes_in(count) == before;
            pa_threaded_mainloop_unlock(mainloop);
        }
        check(playing ? "hung up, playing: with the far end back the stream has a device that is left in peace"
                      : "hung up, idle: with the far end back the stream has a device that is left in peace",
              healthy, 1);
        pa_threaded_mainloop_lock(mainloop);
        check("hung up: write with the far end back", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
        pa_threaded_mainloop_unlock(mainloop);
        left = taken_by_the_device(mainloop, stream, &state);
        check(playing ? "hung up, playing: with the far end back the device took what was written"
                      : "hung up, idle: with the far end back the device took what was written",
              left, 0);
        check(playing ? "hung up, playing: with the far end back the device runs"
                      : "hung up, idle: with the far end back the device runs",
              state, SND_PCM_STATE_RUNNING);

        pa_threaded_mainloop_lock(mainloop);
        check("hung up: disconnect", pa_stream_disconnect(stream), 0);
        pa_stream_unref(stream);
        pa_threaded_mainloop_unlock(mainloop);
        closes_done();
    }
    if (failures != failed)
        fprintf(stderr, "hung up: these were on a device that %s\n",
                refused ? "answers with an error" : "says so");
    unlink(count);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/*
 * A device with two descriptors. ALSA has a caller ask what the descriptors
 * of a device report with all of them at once, in the device's order, each
 * with what the device asked it to be polled for, and this device refuses
 * to be asked any other way. It plays, while it is polled for room and
 * after it has been polled for nothing; and when its second descriptor
 * hangs up, with nothing to play, it is found dead as a device is whose
 * only descriptor hangs up. Called with the loop running.
 */
static void
two_descriptors(pa_threaded_mainloop *mainloop, pa_context *context)
{
    static const int16_t samples[2 * 8192];
    const struct timespec settle = {0, 100 * 1000 * 1000};
    const struct timespec watch = {0, 500 * 1000 * 1000};
    const struct timespec step = {0, 20 * 1000 * 1000};
    char hang[] = "/tmp/shim-open-test-XXXXXX";
    char count[] = "/tmp/shim-open-test-XXXXXX";
    char refused[] = "/tmp/shim-open-test-XXXXXX";
    char text[600];
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream;
    const char *said;
    double wall, processor;
    size_t left;
    long before;
    int fd, state = -1, healthy, waited, deaths, written;

    fd = mkstemp(hang);
    check("two descriptors: the name of the file is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    check("two descriptors: the file is not there at the start", unlink(hang), 0);
    fd = mkstemp(count);
    check("two descriptors: the file for the count of prepares is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    fd = mkstemp(refused);
    check("two descriptors: the file for the count of refusals is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    snprintf(text, sizeof(text),
             "pcm.two48 { type shim_fixed  rate 48000  period 1024  periods 8  descriptors 2"
             "  hangs_up_when \"%s\"  prepares_counted_in \"%s\"  refusals_counted_in \"%s\" }\n",
             hang, count, refused);
    check("two descriptors: the device is added", add_config(text), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:two48", 1);

    pa_threaded_mainloop_lock(mainloop);
    stream = pa_stream_new(context, "two descriptors", &spec, NULL);
    check("two descriptors: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    check("two descriptors: the device is open", stream->pcm != NULL, 1);
    check("two descriptors: it has two", stream->pcm ? snd_pcm_poll_descriptors_count(stream->pcm) : -1, 2);
    pa_threaded_mainloop_unlock(mainloop);

    /* Twice: the device is polled for room from its open on, and after
     * the first lot it is polled for nothing until there is more. */
    for (written = 0; written < 2; written++)
    {
        pa_threaded_mainloop_lock(mainloop);
        check("two descriptors: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
        pa_threaded_mainloop_unlock(mainloop);
        left = taken_by_the_device(mainloop, stream, &state);
        check(written ? "two descriptors: polled for nothing and then for room again, the device took what was written"
                      : "two descriptors: the device took what was written",
              left, 0);
        check(written ? "two descriptors: the device still runs" : "two descriptors: the device runs",
              state, SND_PCM_STATE_RUNNING);
        nanosleep(&settle, NULL);
    }
    check("two descriptors: playing, the device was asked with both each time", bytes_in(refused), 0);

    /* The second descriptor hangs up. Nothing is there to play, so the
     * device is polled for nothing, where only an error is reported. */
    said_begin();
    fd = open(hang, O_WRONLY | O_CREAT | O_EXCL, 0600);
    check("two descriptors: the file appears", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
    wall = clock_ms(CLOCK_MONOTONIC);
    processor = clock_ms(CLOCK_PROCESS_CPUTIME_ID);
    nanosleep(&watch, NULL);
    wall = clock_ms(CLOCK_MONOTONIC) - wall;
    processor = clock_ms(CLOCK_PROCESS_CPUTIME_ID) - processor;
    said = said_end();
    deaths = lines_with(said, "pcm dead, reopen scheduled");
    printf("two descriptors: %d devices found dead and %.0f ms of processor time in %.0f ms with the second hung up\n",
           deaths, processor, wall);
    check("two descriptors: the second hung up, the loop does not turn on it", processor * 2 < wall, 1);
    check("two descriptors: the second hung up, the device is found dead, opened again and dies again", deaths >= 2, 1);
    check("two descriptors: the second hung up, a device that dies at once is opened less and less often", deaths <= 5, 1);
    check("two descriptors: the error was looked for after the prepare",
          lines_with(said, "descriptor still in error") >= 1, 1);

    /* The far end is back: a device opened from now on is whole. */
    check("two descriptors: the file is removed", unlink(hang), 0);
    for (waited = 0, healthy = 0; !healthy && waited < 3000; waited += 20)
    {
        nanosleep(&step, NULL);
        before = bytes_in(count);
        nanosleep(&step, NULL);
        pa_threaded_mainloop_lock(mainloop);
        healthy = stream->pcm != NULL && bytes_in(count) == before;
        pa_threaded_mainloop_unlock(mainloop);
    }
    check("two descriptors: with the far end back the stream has a device that is left in peace", healthy, 1);
    pa_threaded_mainloop_lock(mainloop);
    check("two descriptors: write with the far end back", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    pa_threaded_mainloop_unlock(mainloop);
    left = taken_by_the_device(mainloop, stream, &state);
    check("two descriptors: with the far end back the device took what was written", left, 0);
    check("two descriptors: with the far end back the device runs", state, SND_PCM_STATE_RUNNING);
    check("two descriptors: the device was asked with both each time, to the end", bytes_in(refused), 0);

    pa_threaded_mainloop_lock(mainloop);
    check("two descriptors: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);
    closes_done();
    unlink(count);
    unlink(refused);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
}

/*
 * The library holds the card and has nothing to do: the stream is told to
 * play and nothing is written, so the device does not wake the loop. The
 * hand-over file appears and the client makes no call. The library gives
 * the card up on its own, the first time and again after it has had the
 * card back. The loop runs here as it runs under Soloist. The library
 * looks every 50 ms; the test gives it three seconds on a loaded machine.
 */
static void
idle_hand_over(pa_threaded_mainloop *mainloop, pa_context *context)
{
    static const int16_t samples[2 * 8192];
    const struct timespec pause = {0, 300 * 1000 * 1000};
    const struct timespec step = {0, 20 * 1000 * 1000};
    char path[] = "/tmp/shim-open-test-XXXXXX";
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream;
    int fd = mkstemp(path), is_open, turn, waited, look;

    check("idle: the file is made", fd >= 0, 1);
    if (fd < 0)
        return;
    close(fd);
    check("idle: the file is not there at the start", unlink(path), 0);
    setenv("APULSE_YIELD_PATH", path, 1);

    check("idle: the loop starts", pa_threaded_mainloop_start(mainloop), 0);
    pa_threaded_mainloop_lock(mainloop);
    stream = pa_stream_new(context, "idle, handed over", &spec, NULL);
    check("idle: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    is_open = stream->pcm != NULL;
    look = timer_set_ms(stream->yield_ev);
    pa_threaded_mainloop_unlock(mainloop);
    check("idle: the device is open", is_open, 1);
    check("idle: with the device open the library's own look is set, 50 ms ahead", look, 50);

    for (turn = 0; turn < 2; turn++)
    {
        /* The loop has its turns with nothing to play: the look is made
         * and set again, each time 50 ms ahead. Then the file. */
        nanosleep(&pause, NULL);
        pa_threaded_mainloop_lock(mainloop);
        look = timer_set_ms(stream->yield_ev);
        pa_threaded_mainloop_unlock(mainloop);
        check("idle: after 300 ms the look is set again, 50 ms ahead", look, 50);
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        check("idle: the file appears", fd >= 0, 1);
        if (fd >= 0)
            close(fd);
        for (waited = 0, is_open = 1; is_open && waited < 3000; waited += 20)
        {
            nanosleep(&step, NULL);
            pa_threaded_mainloop_lock(mainloop);
            is_open = stream->pcm != NULL;
            pa_threaded_mainloop_unlock(mainloop);
        }
        check("idle: the file is there, the client made no call, the device is closed", is_open, 0);

        /* The file goes, and the client's write brings the device back. */
        check("idle: the file is removed", unlink(path), 0);
        closes_done();
        pa_threaded_mainloop_lock(mainloop);
        check("idle: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
        is_open = stream->pcm != NULL;
        pa_threaded_mainloop_unlock(mainloop);
        check("idle: with the file gone the write opens the device", is_open, 1);
    }

    pa_threaded_mainloop_lock(mainloop);
    check("idle: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);
    closes_done();

    paused_on_a_stopped_device(mainloop, context, path);
    first_write(mainloop, context, path);
    descriptor_hung_up(mainloop, context, 0);
    descriptor_hung_up(mainloop, context, 1);
    two_descriptors(mainloop, context);

    pa_threaded_mainloop_stop(mainloop);
    closes_done();
    unsetenv("APULSE_YIELD_PATH");
}

/*
 * A configuration with a hook that cannot run in this process, as
 * PulseAudio's cannot in Soloist's where its ALSA plug-ins are installed:
 * the module it names cannot be loaded. ALSA runs a hook at the first lookup
 * that is made in its configuration and takes it out, run or failed, so the
 * hook fails one lookup of the process and no more. The first open of a
 * device must not be that lookup. This is a process of its own for that
 * reason: nothing has been looked up before.
 */
static int
failing_hook(const char *module)
{
    static const char hook[] =
        "hook_func.shim_test_cannot_load {\n"
        "    lib \"/nonexistent/shim-test-hook.so\"\n"
        "    func \"shim_test_hook\"\n"
        "}\n"
        "@hooks [ { func shim_test_cannot_load } ]\n";
    pa_threaded_mainloop *mainloop;
    pa_context *context;
    snd_pcm_uframes_t period, buffer;
    const char *said;

    setenv("APULSE_DIAG", "1", 1);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:held48", 1);
    unsetenv("APULSE_YIELD_PATH");
    check("the hook is added", add_config(hook), 0);
    check("the test device is added", add_device(module), 0);
    mainloop = pa_threaded_mainloop_new();
    context = pa_context_new(pa_threaded_mainloop_get_api(mainloop), "open-test");

    said_begin();
    play_at(context, 48000, &period, &buffer);
    said = said_end();
    check("first open: the device's period", period, 1024);
    check("first open: no open failed", lines_with(said, " failed: "), 0);
    check("first open: the failed lookup is written once",
          lines_with(said, "a lookup in alsa's configuration failed before it"), 1);
    check("first open: with the lookup's error and what ALSA said of the hook",
          lines_with(said, "failed before it: No such file or directory"
                           " (ALSA: Cannot open shared library /nonexistent/shim-test-hook.so"), 1);

    said_begin();
    play_at(context, 48000, &period, &buffer);
    said = said_end();
    check("second open: the device's period", period, 1024);
    check("second open: no open failed", lines_with(said, " failed: "), 0);
    check("second open: nothing of the configuration", lines_with(said, "alsa's configuration"), 0);

    pa_context_unref(context);
    pa_threaded_mainloop_free(mainloop);
    snd_config_update_free_global();
    printf("open failing-hook: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

/*
 * A device whose open takes long, as that of a device may that waits for a
 * far end: a Bluetooth speaker, a player on the network, a USB device that
 * wakes up. The loop's lock is what every call of the client waits for, and
 * it is not held for as long as such an open takes. An open that is quick is
 * over when the call that makes it returns, and the client is told by it.
 */
#define SLOW_OPEN_MS 1500
/* No call waits longer than this for an open; the library's own limit is
 * half of it. */
#define SLOW_CALL_MS 1000

static char slow_hold[256], slow_busy[256], slow_lives[256], slow_yield[256];
static const int16_t slow_samples[2 * 8192];

/* The library is refused this many of its next threads. */
static int threads_refused;

int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start)(void *), void *arg);

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start)(void *), void *arg)
{
    if (threads_refused > 0)
    {
        threads_refused--;
        return EAGAIN;
    }
    return __real_pthread_create(thread, attr, start, arg);
}

static void
slow_sleep(long ms)
{
    const struct timespec step = {ms / 1000, (ms % 1000) * 1000000};

    nanosleep(&step, NULL);
}

static int64_t
slow_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
slow_file(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);

    check("slow open: a file of the test", fd >= 0, 1);
    if (fd >= 0)
        close(fd);
}

static void *
slow_let_go(void *ms)
{
    slow_sleep((long)(intptr_t)ms);
    unlink(slow_hold);
    return NULL;
}

/* The next open of the device takes this long. */
static pthread_t
slow_hold_open(long ms)
{
    pthread_t thread;

    slow_file(slow_hold);
    if (__real_pthread_create(&thread, NULL, slow_let_go, (void *)(intptr_t)ms) != 0)
        exit(2);
    return thread;
}

/* How many opens have begun ("o"), or devices were closed ("x"), since the
 * notes were last emptied. */
static int
slow_lived(char mark)
{
    char notes[256];
    FILE *f = fopen(slow_lives, "r");
    size_t n = f ? fread(notes, 1, sizeof(notes), f) : 0, k;
    int count = 0;

    for (k = 0; k < n; k++)
        count += notes[k] == mark;
    if (f)
        fclose(f);
    return count;
}

/* A stream as Soloist makes one: connected paused. */
static pa_stream *
slow_stream(pa_context *context, const char *name, int64_t *took)
{
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_stream *stream = pa_stream_new(context, name, &spec, NULL);
    int64_t from = slow_now();

    check(name, pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    *took = slow_now() - from;
    return stream;
}

static void
slow_write(pa_stream *stream, const char *name)
{
    check(name, pa_stream_write(stream, slow_samples, sizeof(slow_samples), NULL, 0, PA_SEEK_RELATIVE), 0);
}

/* Waits for the lock as any call of the client does. */
static int64_t
slow_lock(pa_threaded_mainloop *mainloop)
{
    int64_t from = slow_now();

    pa_threaded_mainloop_lock(mainloop);
    return slow_now() - from;
}

static void
slow_begin(void)
{
    closes_done();
    check("slow open: the notes are emptied", truncate(slow_lives, 0), 0);
}

static void
slow_end(pa_threaded_mainloop *mainloop, pa_stream *stream)
{
    pa_threaded_mainloop_lock(mainloop);
    check("slow open: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);
    closes_done();
}

/* Waits until the stream has a device, or has none, three seconds at most. */
static int
slow_device(pa_threaded_mainloop *mainloop, pa_stream *stream, int wanted)
{
    int waited, has = !wanted;

    for (waited = 0; has != wanted && waited < 3000; waited += 20)
    {
        slow_sleep(20);
        pa_threaded_mainloop_lock(mainloop);
        has = stream->pcm != NULL;
        pa_threaded_mainloop_unlock(mainloop);
    }
    return has;
}

static int
slow_open(const char *module)
{
    char dir[] = "/tmp/shim-slow-open-XXXXXX", text[1400];
    pa_threaded_mainloop *mainloop;
    pa_context *context;
    pa_stream *stream, *next;
    pthread_t holder;
    int64_t took;
    int state = -1, waited;
    unsigned nth;

    if (!mkdtemp(dir))
        return 2;
    snprintf(slow_hold, sizeof(slow_hold), "%s/hold", dir);
    snprintf(slow_busy, sizeof(slow_busy), "%s/busy", dir);
    snprintf(slow_lives, sizeof(slow_lives), "%s/lives", dir);
    snprintf(slow_yield, sizeof(slow_yield), "%s/yield", dir);
    slow_file(slow_lives);
    setenv("APULSE_DIAG", "1", 1);
    unsetenv("APULSE_YIELD_PATH");
    check("slow open: the test device is added", add_device(module), 0);
    snprintf(text, sizeof(text),
             "pcm.slow48 { type shim_fixed  rate 48000  period 1024  periods 8"
             "  open_waits_for \"%s\"  busy_while \"%s\"  lives_noted_in \"%s\" }\n",
             slow_hold, slow_busy, slow_lives);
    check("slow open: the device is added", add_config(text), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:slow48", 1);
    mainloop = pa_threaded_mainloop_new();
    context = pa_context_new(pa_threaded_mainloop_get_api(mainloop), "slow-open");
    check("slow open: the loop runs", pa_threaded_mainloop_start(mainloop), 0);

    /* An open of 200 ms is over when the connect returns. */
    setenv("APULSE_YIELD_PATH", slow_yield, 1);
    holder = slow_hold_open(200);
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "quick: connect", &took);
    check("quick: the connect gives the stream its device", stream->pcm != NULL, 1);
    pa_threaded_mainloop_unlock(mainloop);
    pthread_join(holder, NULL);
    slow_end(mainloop, stream);
    check("quick: opened once", slow_lived('o'), 1);
    check("quick: closed once", slow_lived('x'), 1);

    /* The card is tried at a connect, as it is with a hand-over file named,
     * and the stream is filled and told to play before the open is back. */
    slow_begin();
    holder = slow_hold_open(SLOW_OPEN_MS);
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "connect: connect", &took);
    check("connect: it does not wait for the open", took < SLOW_CALL_MS, 1);
    check("connect: no device yet", stream->pcm != NULL, 0);
    slow_write(stream, "connect: write");
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    check("connect: the device took what was written",
          taken_by_the_device(mainloop, stream, &state), 0);
    check("connect: the device runs", state, SND_PCM_STATE_RUNNING);
    pthread_join(holder, NULL);
    check("connect: opened once", slow_lived('o'), 1);
    slow_end(mainloop, stream);
    check("connect: closed once", slow_lived('x'), 1);

    /* The word to play is the try, on the loop's own thread. */
    slow_begin();
    unsetenv("APULSE_YIELD_PATH");
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "play: connect", &took);
    slow_write(stream, "play: write");
    holder = slow_hold_open(SLOW_OPEN_MS);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    slow_sleep(50);
    check("play: the open is on its way", slow_lived('o'), 1);
    check("play: the client has the lock meanwhile", slow_lock(mainloop) < SLOW_CALL_MS, 1);
    check("play: no device yet", stream->pcm != NULL, 0);
    pa_threaded_mainloop_unlock(mainloop);
    check("play: the thread that opens has its name", thread_is_there("shim-open"), 1);
    check("play: the device took what was written",
          taken_by_the_device(mainloop, stream, &state), 0);
    check("play: the device runs", state, SND_PCM_STATE_RUNNING);
    pthread_join(holder, NULL);
    check("play: opened once", slow_lived('o'), 1);
    slow_end(mainloop, stream);
    check("play: closed once", slow_lived('x'), 1);

    /* Paused before the open is back: the device is kept, not started, as
     * that of a paused stream is, and the word to play finds it open. */
    slow_begin();
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "paused: connect", &took);
    slow_write(stream, "paused: write");
    holder = slow_hold_open(SLOW_OPEN_MS);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    slow_sleep(50);
    pa_threaded_mainloop_lock(mainloop);
    pa_operation_unref(pa_stream_cork(stream, 1, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    check("paused: the device comes", slow_device(mainloop, stream, 1), 1);
    pthread_join(holder, NULL);
    slow_sleep(100);
    pa_threaded_mainloop_lock(mainloop);
    check("paused: the device is not started",
          stream->pcm ? (int)snd_pcm_state(stream->pcm) : -1, SND_PCM_STATE_PREPARED);
    check("paused: what was written is kept", ring_readable(stream->rb), sizeof(slow_samples));
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    check("paused: told to play, the device took it",
          taken_by_the_device(mainloop, stream, &state), 0);
    check("paused: opened once", slow_lived('o'), 1);
    slow_end(mainloop, stream);

    /* Disconnected before the open is back. The device goes as it comes,
     * and the next stream's open waits until it has gone. */
    slow_begin();
    setenv("APULSE_YIELD_PATH", slow_yield, 1);
    holder = slow_hold_open(SLOW_OPEN_MS);
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "gone: connect", &took);
    check("gone: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    next = slow_stream(context, "gone: the next stream connects", &took);
    check("gone: the next stream's connect does not wait either", took < SLOW_CALL_MS, 1);
    check("gone: and it has no device yet", next->pcm != NULL, 0);
    check("gone: no second open beside the first", slow_lived('o'), 1);
    slow_write(next, "gone: the next stream is written to");
    pa_operation_unref(pa_stream_cork(next, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    check("gone: the next stream's device took it",
          taken_by_the_device(mainloop, next, &state), 0);
    pthread_join(holder, NULL);
    check("gone: each stream's open was made", slow_lived('o'), 2);
    check("gone: the first device was closed", slow_lived('x'), 1);
    slow_end(mainloop, next);
    check("gone: and so was the second", slow_lived('x'), 2);

    /* The card is asked back before the open is back: it is not kept, and
     * the stream has it again when the file is gone. */
    slow_begin();
    holder = slow_hold_open(SLOW_OPEN_MS);
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "handed over: connect", &took);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    slow_file(slow_yield);
    pthread_join(holder, NULL);
    for (waited = 0; slow_lived('x') == 0 && waited < 3000; waited += 20)
        slow_sleep(20);
    check("handed over: the device is given back", slow_lived('x'), 1);
    pa_threaded_mainloop_lock(mainloop);
    check("handed over: the stream has none", stream->pcm != NULL, 0);
    pa_threaded_mainloop_unlock(mainloop);
    check("handed over: the file goes", unlink(slow_yield), 0);
    check("handed over: the stream has a device again", slow_device(mainloop, stream, 1), 1);
    pa_threaded_mainloop_lock(mainloop);
    slow_write(stream, "handed over: write");
    pa_threaded_mainloop_unlock(mainloop);
    check("handed over: the device took it", taken_by_the_device(mainloop, stream, &state), 0);
    check("handed over: opened twice", slow_lived('o'), 2);
    slow_end(mainloop, stream);

    /* The open takes long and then finds the card held: the stream waits for
     * it as for any card that is held. */
    slow_begin();
    unsetenv("APULSE_YIELD_PATH");
    slow_file(slow_busy);
    holder = slow_hold_open(SLOW_OPEN_MS);
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "held: connect", &took);
    slow_write(stream, "held: write");
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    pthread_join(holder, NULL);
    for (waited = 0; slow_lived('o') < 2 && waited < 3000; waited += 20)
        slow_sleep(20);
    pa_threaded_mainloop_lock(mainloop);
    check("held: the card is known to be held", stream->card_busy, 1);
    check("held: the stream has no device", stream->pcm != NULL, 0);
    pa_threaded_mainloop_unlock(mainloop);
    check("held: the card is let go", unlink(slow_busy), 0);
    check("held: the device took what was written",
          taken_by_the_device(mainloop, stream, &state), 0);
    slow_end(mainloop, stream);

    /* There is no memory for the timer that looks after the open, or for the
     * next one of the row: nobody would take the device when it comes, and
     * nobody would give it back when the card is asked for. It goes as it
     * comes, and the word to play opens it again. */
    for (nth = 1; nth <= 2; nth++)
    {
        slow_begin();
        setenv("APULSE_YIELD_PATH", slow_yield, 1);
        holder = slow_hold_open(SLOW_OPEN_MS);
        pa_threaded_mainloop_lock(mainloop);
        timer_refused = nth;
        stream = slow_stream(context, "no timer: connect", &took);
        check("no timer: no device yet", stream->pcm != NULL, 0);
        pa_threaded_mainloop_unlock(mainloop);
        pthread_join(holder, NULL);
        for (waited = 0; slow_lived('x') == 0 && waited < 1000; waited += 20)
            slow_sleep(20);
        check("no timer: the device is not left open", slow_lived('x'), 1);
        pa_threaded_mainloop_lock(mainloop);
        check("no timer: it was refused", timer_refused, 0);
        timer_refused = 0;
        slow_write(stream, "no timer: write");
        pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
        pa_threaded_mainloop_unlock(mainloop);
        check("no timer: told to play, the device took it",
              taken_by_the_device(mainloop, stream, &state), 0);
        slow_end(mainloop, stream);
    }

    /* With no thread to be had the open is made where it is asked for. */
    slow_begin();
    setenv("APULSE_YIELD_PATH", slow_yield, 1);
    pa_threaded_mainloop_lock(mainloop);
    threads_refused = 1;
    stream = slow_stream(context, "no thread: connect", &took);
    threads_refused = 0;
    check("no thread: the stream has its device", stream->pcm != NULL, 1);
    pa_threaded_mainloop_unlock(mainloop);
    slow_end(mainloop, stream);
    check("no thread: closed", slow_lived('x'), 1);

    /* And so is the close: a card that is not closed stays taken for as long
     * as the program runs. */
    slow_begin();
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "no thread to close: connect", &took);
    check("no thread to close: the stream has its device", stream->pcm != NULL, 1);
    threads_refused = 1;
    check("no thread to close: disconnect", pa_stream_disconnect(stream), 0);
    check("no thread to close: a thread was asked for", threads_refused, 0);
    threads_refused = 0;
    check("no thread to close: the device is closed", slow_lived('x'), 1);
    check("no thread to close: and no close is on its way",
          __sync_fetch_and_add(&pcm_closes_in_flight, 0), 0);
    pa_stream_unref(stream);
    pa_threaded_mainloop_unlock(mainloop);

    /* The client ends its audio while an open is on its way: the loop stops,
     * everything is let go of, and the device goes as it comes. */
    slow_begin();
    unsetenv("APULSE_YIELD_PATH");
    pa_threaded_mainloop_lock(mainloop);
    stream = slow_stream(context, "stopped: connect", &took);
    holder = slow_hold_open(3000);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    slow_sleep(50);
    took = slow_now();
    pa_threaded_mainloop_stop(mainloop);
    check("stopped: the loop stops meanwhile", slow_now() - took < SLOW_CALL_MS, 1);
    check("stopped: disconnect", pa_stream_disconnect(stream), 0);
    pa_stream_unref(stream);
    pa_context_unref(context);
    pa_threaded_mainloop_free(mainloop);
    check("stopped: the open is still on its way", slow_lived('x'), 0);
    pthread_join(holder, NULL);
    closes_done();
    check("stopped: the device was closed", slow_lived('x'), 1);

    snd_config_update_free_global();
    unlink(slow_lives);
    rmdir(dir);
    printf("open slow-open: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

/* What a device did while it failed, or while it did not. */
struct watched {
    long prepares;
    int opens;
    int lines;
    double audio_ms;     /* what it took of the stream's audio */
    double processor_ms; /* what the process used */
};

static char fail_write[256], fail_start[256], fail_prepares[256];

static double
taken_ms(pa_threaded_mainloop *mainloop, pa_stream *stream)
{
    double bytes;

    pa_threaded_mainloop_lock(mainloop);
    bytes = (double)stream->timing.write_index - (double)ring_readable(stream->rb);
    pa_threaded_mainloop_unlock(mainloop);
    return bytes / 192.0;
}

/* Watches the stream for so long, with the file of a fault there, if any. */
static struct watched
watch_for(pa_threaded_mainloop *mainloop, pa_stream *stream, const char *fault, long ms)
{
    struct watched w;
    double processor;
    const char *said, *line;

    if (fault)
        slow_file(fault);
    w.prepares = bytes_in(fail_prepares);
    w.opens = slow_lived('o');
    w.audio_ms = taken_ms(mainloop, stream);
    processor = clock_ms(CLOCK_PROCESS_CPUTIME_ID);
    said_begin();
    slow_sleep(ms);
    said = said_end();
    w.processor_ms = clock_ms(CLOCK_PROCESS_CPUTIME_ID) - processor;
    w.audio_ms = taken_ms(mainloop, stream) - w.audio_ms;
    w.prepares = bytes_in(fail_prepares) - w.prepares;
    w.opens = slow_lived('o') - w.opens;
    for (w.lines = 0, line = said; (line = strchr(line, '\n')); line++)
        w.lines++;
    if (fault)
        check("recoveries: the fault ends", unlink(fault), 0);
    return w;
}

static void
watched_say(const char *name, const struct watched *w, unsigned failed)
{
    if (failures > failed)
        fprintf(stderr, "%s: %ld prepares, %d opens, %d lines, %.0f ms of audio taken, %.0f ms of processor time\n",
                name, w->prepares, w->opens, w->lines, w->audio_ms, w->processor_ms);
}

/* The client is late, twelve times in a row: each time it writes as much as
 * the device holds, 85 ms of audio, and the next when they have long been
 * played. The device runs empty each time, and it is kept. */
static void
client_is_late(pa_threaded_mainloop *mainloop, pa_stream *stream, const char *name)
{
    static const int16_t samples[2 * 4096];
    char what[96];
    long prepares;
    int opens, k;

    pa_threaded_mainloop_lock(mainloop);
    pa_operation_unref(pa_stream_flush(stream, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    slow_sleep(300);
    opens = slow_lived('o');
    prepares = bytes_in(fail_prepares);
    for (k = 0; k < 12; k++)
    {
        pa_threaded_mainloop_lock(mainloop);
        check(name, pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
        pa_threaded_mainloop_unlock(mainloop);
        slow_sleep(150);
    }
    snprintf(what, sizeof(what), "%s: the device ran empty again and again", name);
    check(what, bytes_in(fail_prepares) - prepares >= 10, 1);
    snprintf(what, sizeof(what), "%s: the device is kept", name);
    check(what, slow_lived('o') - opens, 0);
}

/*
 * A device that fails again right after every recovery: one that answers
 * every write with an error, and one that takes what it is given and stops
 * as soon as it starts. Each is prepared without an error. Neither may turn
 * the loop, fill the log or use up the client's audio; each is closed and
 * opened again, less and less often, and plays on once the fault is over. A
 * device that runs empty again and again because the client is late is not
 * such a device: it plays all it is given, and it is kept. Nor is one that is
 * done with the audio in half the time it lasts.
 */
static int
recoveries(const char *module)
{
    static const int16_t samples[2 * 48000];
    char dir[] = "/tmp/shim-recoveries-XXXXXX", text[2400];
    const pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_threaded_mainloop *mainloop;
    pa_context *context;
    pa_stream *stream;
    struct watched w;
    unsigned failed;
    int k;

    if (!mkdtemp(dir))
        return 2;
    snprintf(fail_write, sizeof(fail_write), "%s/write", dir);
    snprintf(fail_start, sizeof(fail_start), "%s/start", dir);
    snprintf(fail_prepares, sizeof(fail_prepares), "%s/prepares", dir);
    snprintf(slow_lives, sizeof(slow_lives), "%s/lives", dir);
    slow_file(fail_prepares);
    slow_file(slow_lives);
    setenv("APULSE_DIAG", "1", 1);
    unsetenv("APULSE_YIELD_PATH");
    check("recoveries: the test device is added", add_device(module), 0);
    snprintf(text, sizeof(text),
             "pcm.fails48 { type shim_fixed  rate 48000  period 1024  periods 4  clocked 1"
             "  write_fails_while \"%s\"  stops_at_start_while \"%s\""
             "  prepares_counted_in \"%s\"  lives_noted_in \"%s\" }\n"
             "pcm.ahead48 { type shim_fixed  rate 48000  period 1024  periods 4  clocked 2"
             "  prepares_counted_in \"%s\"  lives_noted_in \"%s\" }\n",
             fail_write, fail_start, fail_prepares, slow_lives, fail_prepares, slow_lives);
    check("recoveries: the device is added", add_config(text), 0);
    setenv("APULSE_PLAYBACK_DEVICE", "plug:fails48", 1);
    mainloop = pa_threaded_mainloop_new();
    context = pa_context_new(pa_threaded_mainloop_get_api(mainloop), "recoveries");
    check("recoveries: the loop runs", pa_threaded_mainloop_start(mainloop), 0);

    /* Ten seconds of audio, all of it with the library. */
    pa_threaded_mainloop_lock(mainloop);
    stream = pa_stream_new(context, "recoveries", &spec, NULL);
    check("recoveries: connect", pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED, NULL, NULL), 0);
    for (k = 0; k < 10; k++)
        check("recoveries: write", pa_stream_write(stream, samples, sizeof(samples), NULL, 0, PA_SEEK_RELATIVE), 0);
    pa_operation_unref(pa_stream_cork(stream, 0, NULL, NULL));
    pa_threaded_mainloop_unlock(mainloop);
    slow_sleep(200);
    failed = failures;
    w = watch_for(mainloop, stream, NULL, 500);
    check("no fault: the device plays at its rate", w.audio_ms > 300 && w.audio_ms < 700, 1);
    check("no fault: it is not prepared again", w.prepares, 0);
    watched_say("no fault", &w, failed);

    failed = failures;
    w = watch_for(mainloop, stream, fail_write, 1000);
    check("every write fails: the loop does not turn on it", w.processor_ms < 300, 1);
    check("every write fails: a few prepares and no more", w.prepares <= 30, 1);
    check("every write fails: it is closed and opened again", w.opens >= 2, 1);
    check("every write fails: less and less often", w.opens <= 6, 1);
    check("every write fails: the log is not filled", w.lines <= 60, 1);
    check("every write fails: no audio is used up", w.audio_ms < 50, 1);
    watched_say("every write fails", &w, failed);
    slow_sleep(900);
    failed = failures;
    w = watch_for(mainloop, stream, NULL, 500);
    check("every write failed: then it plays again", w.audio_ms > 300 && w.audio_ms < 700, 1);
    watched_say("every write failed, then", &w, failed);

    failed = failures;
    w = watch_for(mainloop, stream, fail_start, 2000);
    check("stops at every start: the loop does not turn on it", w.processor_ms < 300, 1);
    check("stops at every start: a few prepares and no more", w.prepares <= 40, 1);
    check("stops at every start: it is closed and opened again", w.opens >= 2, 1);
    check("stops at every start: less and less often", w.opens <= 7, 1);
    check("stops at every start: the log is not filled", w.lines <= 90, 1);
    check("stops at every start: no more audio is used up than the time is long", w.audio_ms <= 2000, 1);
    watched_say("stops at every start", &w, failed);
    slow_sleep(900);
    failed = failures;
    w = watch_for(mainloop, stream, NULL, 500);
    check("stopped at every start: then it plays again", w.audio_ms > 300 && w.audio_ms < 700, 1);
    watched_say("stopped at every start, then", &w, failed);

    client_is_late(mainloop, stream, "the client is late");
    slow_end(mainloop, stream);

    /* The same with a device that is ahead of the sound. */
    setenv("APULSE_PLAYBACK_DEVICE", "plug:ahead48", 1);
    pa_threaded_mainloop_lock(mainloop);
    stream = pa_stream_new(context, "ahead", &spec, NULL);
    check("ahead: connect", pa_stream_connect_playback(stream, NULL, NULL, 0, NULL, NULL), 0);
    pa_threaded_mainloop_unlock(mainloop);
    client_is_late(mainloop, stream, "ahead, the client is late");
    slow_end(mainloop, stream);
    pa_threaded_mainloop_stop(mainloop);
    pa_context_unref(context);
    pa_threaded_mainloop_free(mainloop);
    snd_config_update_free_global();
    unlink(slow_lives);
    unlink(fail_prepares);
    rmdir(dir);
    printf("open recoveries: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    pa_threaded_mainloop *mainloop;
    pa_context *context;
    snd_pcm_uframes_t period, buffer;

    if (argc == 3 && !strcmp(argv[2], "failing-hook"))
        return failing_hook(argv[1]);
    if (argc == 3 && !strcmp(argv[2], "slow-open"))
        return slow_open(argv[1]);
    if (argc == 3 && !strcmp(argv[2], "recoveries"))
        return recoveries(argv[1]);
    if (argc != 2)
        return 2;
    /* The library writes its lines only with this set, and reads it once. */
    setenv("APULSE_DIAG", "1", 1);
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

    refused(context);
    handed_over(context);
    held_positions(context);
    held_card(context);
    not_said_again(context);
    alsa_explains(context);
    waits_grow(context, "plug:no_device_of_this_name", "unknown name");
    waits_grow(context, "held48", "refusing device");
    dies_at_once(context);
    replaced_at_each_flush(context);
    dead_device_handed_over(context, 0);
    dead_device_handed_over(context, 1);
    dead_at_a_paused_flush(context);
    close_that_stays(context);
    held_by_itself();
    idle_hand_over(mainloop, context);

    pa_context_unref(context);
    pa_threaded_mainloop_free(mainloop);
    snd_config_update_free_global();
    printf("open: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
