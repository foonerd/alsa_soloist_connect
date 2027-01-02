#include "shim.h"

#include <errno.h>
#include <glob.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Soloist writes 8–32 KiB even when writable_size is smaller. The ring
 * must be larger than tlength or pa_stream_write drops the tail and
 * the track plays in shreds (fast + choppy). Default buffer_ms=500 is
 * exactly 0.5 s of FLOAT32, which was the old ring size. */
#define SHIM_WRITE_SLACK 65536

/* The most a PulseAudio server keeps of a stream, and so the library. */
#define SHIM_MAXLENGTH (4 * 1024 * 1024)

/*
 * A client reads pa_timing_info by its layout. The structure begins with a
 * time stamp, which takes sixteen bytes for a client built with a 64-bit
 * time, as Soloist is on every architecture it is made for. A library
 * built with a 32-bit time has every field behind the time stamp eight
 * bytes off for such a client (CMakeLists.txt sets _TIME_BITS=64).
 */
_Static_assert(sizeof(((pa_timing_info *)0)->timestamp) == 2 * sizeof(int64_t),
               "pa_timing_info must begin with a time stamp of sixteen bytes");

static volatile int pcm_closes_in_flight;
static volatile int pcm_opens_in_flight;

/* The two are counted on other threads than the one that asks. */
static int
in_flight(volatile int *count)
{
    return __atomic_load_n(count, __ATOMIC_ACQUIRE);
}

static void stream_release(pa_stream *s, int keep_position);
static void stream_clock_reset(pa_stream *s);
static void stream_clock_freeze(pa_stream *s);
static void stream_clock_last_look(pa_stream *s);
static void stream_clock_hold(pa_stream *s);
static void stream_clock_start(pa_stream *s);
static int64_t stream_played_bytes(pa_stream *s);
static void stream_set_state(pa_stream *s, pa_stream_state_t st);
static int stream_open_pcm(pa_stream *s);
static void stream_leave_opening(pa_stream *s);
static void stream_schedule_reopen(pa_stream *s);
static void stream_output_on(pa_stream *s);
static void stream_first_write(pa_stream *s);
static void stream_watch_yield(pa_stream *s);
static void stream_unwatch_yield(pa_stream *s);
static void stream_arm_underflow(pa_stream *s);
static void stream_cancel_underflow(pa_stream *s);

/*
 * A call to the device that a signal interrupts has done nothing, and the
 * device is as it was: the call is made again. Taken for a failure, it would
 * have a device prepared that plays, which throws away what it holds. The
 * loop's lock is held here, so a plug-in that answers so whatever it is asked
 * is asked a few times and no more, and then has failed.
 */
#define INTERRUPTED_TRIES 8

static snd_pcm_sframes_t
device_avail(snd_pcm_t *pcm)
{
    int tries = INTERRUPTED_TRIES;
    snd_pcm_sframes_t avail;

    do
        avail = snd_pcm_avail(pcm);
    while (avail == -EINTR && --tries > 0);
    return avail;
}

static int
device_delay(snd_pcm_t *pcm, snd_pcm_sframes_t *delay)
{
    int tries = INTERRUPTED_TRIES;
    int err;

    do
        err = snd_pcm_delay(pcm, delay);
    while (err == -EINTR && --tries > 0);
    return err;
}

static snd_pcm_sframes_t
device_writei(snd_pcm_t *pcm, const void *frames, snd_pcm_uframes_t count)
{
    int tries = INTERRUPTED_TRIES;
    snd_pcm_sframes_t wr;

    do
        wr = snd_pcm_writei(pcm, frames, count);
    while (wr == -EINTR && --tries > 0);
    return wr;
}

static int
device_prepare(snd_pcm_t *pcm)
{
    int tries = INTERRUPTED_TRIES;
    int err;

    do
        err = snd_pcm_prepare(pcm);
    while (err == -EINTR && --tries > 0);
    return err;
}

/*
 * The least a cap makes of the client's buffer, in milliseconds. The card's
 * buffer and period are made from it: with one of a few milliseconds no
 * machine writes in time. A cap of zero is none. The most is no limit to
 * anything, a cap never makes the buffer longer: it keeps the figure within
 * its type.
 */
#define CAP_LEAST_MS 20
#define CAP_MOST_MS 1e9

static int setting_cap_said;

static void
adjust_attr(pa_stream *s, const pa_buffer_attr *in)
{
    size_t fs = shim_frame_size(&s->ss);
    pa_buffer_attr *a = &s->attr;
    double ms;

    if (in)
        *a = *in;
    else
        memset(a, 0xff, sizeof(*a));
    if (a->maxlength == (uint32_t)-1)
        a->maxlength = SHIM_MAXLENGTH;
    if (a->tlength == (uint32_t)-1)
        a->tlength = (uint32_t)pa_usec_to_bytes(2 * 1000 * 1000, &s->ss);
    if (shim_setting("APULSE_MAX_TLENGTH_MS", CAP_LEAST_MS, CAP_MOST_MS, &ms,
                     &setting_cap_said) && ms > 0) {
        uint64_t cap = (uint64_t)(ms * s->ss.rate / 1000) * fs;

        if (cap >= fs && a->tlength > cap)
            a->tlength = (uint32_t)cap;
    }
    if (a->minreq == (uint32_t)-1)
        a->minreq = (uint32_t)pa_usec_to_bytes(20 * 1000, &s->ss);
    if (a->minreq > a->tlength / 4 && a->tlength / 4 >= fs)
        a->minreq = a->tlength / 4;
    if (a->prebuf == (uint32_t)-1)
        a->prebuf = a->tlength - a->minreq;
    {
        size_t need = (size_t)a->tlength + SHIM_WRITE_SLACK;

        if (need < 72 * 1024)
            need = 72 * 1024;
        if (!s->rb)
            s->rb = ring_new(need);
        else
            ring_grow(s->rb, need);
    }
}

/* The formats a stream is carried in: each is opened as the one of ALSA that
 * is the same, sample for sample. */
static snd_pcm_format_t
client_format(pa_sample_format_t f)
{
    switch (f) {
    case PA_SAMPLE_S16LE:
        return SND_PCM_FORMAT_S16_LE;
    case PA_SAMPLE_S16BE:
        return SND_PCM_FORMAT_S16_BE;
    case PA_SAMPLE_FLOAT32LE:
        return SND_PCM_FORMAT_FLOAT_LE;
    case PA_SAMPLE_FLOAT32BE:
        return SND_PCM_FORMAT_FLOAT_BE;
    case PA_SAMPLE_S32LE:
        return SND_PCM_FORMAT_S32_LE;
    case PA_SAMPLE_S24_32LE:
        return SND_PCM_FORMAT_S24_LE;
    default:
        return SND_PCM_FORMAT_UNKNOWN;
    }
}

/*
 * Application format is what we writei. That is the client spec, always.
 *
 * plug:volumio is a converter (or a converter in front of volumioswitch).
 * Setting S16/S32 here does not "help" a device without softvolume: on an
 * ioplug with format_append it becomes the format the USB/AML slave opens,
 * which is how 0.2.1 packed a 32-bit slot device as S16 and rushed.
 * Packed S24_3LE is never the client format, so it is never opened.
 */
static int
set_app_format(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
               pa_sample_format_t client, snd_pcm_format_t *out)
{
    snd_pcm_format_t fmt = client_format(client);

    if (snd_pcm_hw_params_set_format(pcm, hw, fmt) < 0)
        return -1;
    *out = fmt;
    return 0;
}

static int
pick_period(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw, snd_pcm_uframes_t want,
            snd_pcm_uframes_t *out)
{
    snd_pcm_hw_params_t *tmp;
    snd_pcm_uframes_t p = want;
    int dir = 0;
    int err;

    if (snd_pcm_hw_params_malloc(&tmp) < 0)
        return -1;
    snd_pcm_hw_params_copy(tmp, hw);
    if (p > 0)
        err = snd_pcm_hw_params_set_period_size_near(pcm, tmp, &p, &dir);
    else
        err = snd_pcm_hw_params_set_period_size_first(pcm, tmp, &p, &dir);
    if (err < 0 || p == 0) {
        snd_pcm_hw_params_copy(tmp, hw);
        p = 0;
        dir = 0;
        err = snd_pcm_hw_params_set_period_size_first(pcm, tmp, &p, &dir);
    }
    snd_pcm_hw_params_free(tmp);
    if (err < 0 || p == 0)
        return -1;
    *out = p;
    return 0;
}

static int
pick_buffer(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw, snd_pcm_uframes_t period,
            snd_pcm_uframes_t want, snd_pcm_uframes_t *out)
{
    snd_pcm_uframes_t n, k;

    if (period == 0)
        return -1;
    n = want / period;
    if (n < 4)
        n = 4;
    if (snd_pcm_hw_params_test_buffer_size(pcm, hw, n * period) == 0) {
        *out = n * period;
        return 0;
    }
    if (snd_pcm_hw_params_test_buffer_size(pcm, hw, 4 * period) == 0) {
        *out = 4 * period;
        return 0;
    }
    for (k = 16; k >= 2; k--) {
        if (snd_pcm_hw_params_test_buffer_size(pcm, hw, k * period) == 0) {
            *out = k * period;
            return 0;
        }
    }
    return -1;
}

void
shim_stream_set_output(pa_stream *s, int enable)
{
    if (!s || !s->ioe || s->out_enabled == enable)
        return;
    /*
     * Off is every event off. A playback PCM may poll its descriptor for
     * input (dmix polls a timer), and such a descriptor stays ready for as
     * long as nothing is written: left in the poll set it turns the loop
     * without a pause.
     */
    s->c->api->io_enable(s->ioe, enable ? s->ioe_events : PA_IO_EVENT_NULL);
    s->out_enabled = enable;
}

/*
 * Whether a descriptor of the device reports an error now. Each is polled
 * for nothing, where only an error is reported, and the device says what
 * that means as the loop asks it: of all its descriptors at once, in its
 * order, each with what the device asked it to be polled for. A device that
 * answers that question with an error is in error.
 */
static int
stream_descriptor_error(pa_stream *s)
{
    struct pollfd *asks, *looks;
    unsigned short revents = 0;
    int nfds, k, bad = 0;

    nfds = snd_pcm_poll_descriptors_count(s->pcm);
    if (nfds <= 0)
        return 0;
    asks = calloc((size_t)nfds * 2, sizeof(*asks));
    if (!asks)
        return 0;
    looks = asks + nfds;
    if (snd_pcm_poll_descriptors(s->pcm, asks, (unsigned int)nfds) == nfds) {
        for (k = 0; k < nfds; k++)
            looks[k].fd = asks[k].fd;
        if (poll(looks, (nfds_t)nfds, 0) >= 0) {
            for (k = 0; k < nfds; k++)
                asks[k].revents = looks[k].revents;
            if (snd_pcm_poll_descriptors_revents(s->pcm, asks,
                                                 (unsigned int)nfds,
                                                 &revents) < 0 ||
                (revents & ~(POLLOUT | POLLIN)))
                bad = 1;
        }
    }
    free(asks);
    return bad;
}

/*
 * Why a device was last left with nothing more to play (s->unfed). A device
 * runs empty for one of three reasons, and only the last is the library's
 * lateness. The stream was paused and flushed: nothing more was owed to the
 * device, it played out what it held and stopped. The client had written
 * nothing more: the library gave the device the last of what it held. Or
 * the device was being given audio, or the silence of a paused stream, and
 * ran empty all the same: an underrun.
 *
 * The reason stands from the moment the library stops giving until the
 * device takes frames again, or until the feeding begins again while the
 * device still plays (stream_output_on), and not for as long as the stream
 * is in the state that made it. A device may be found empty only when it
 * is next asked for room, and by then the stream plays again and holds
 * audio.
 */
#define UNFED_PAUSED 1
#define UNFED_CLIENT 2

/* The line for a device that is found to have run empty, where it is
 * recovered: every way of finding it comes through there. */
static void
stream_say_ran_empty(pa_stream *s)
{
    if (s->unfed == UNFED_PAUSED)
        shim_log("pcm ran empty: the stream was paused and flushed, the device was given nothing more\n");
    else if (s->unfed == UNFED_CLIENT)
        shim_log("pcm ran empty: the client had written nothing more for it\n");
    else
        shim_log("pcm underrun: the device ran empty while the library was feeding it (ring=%zu bytes, paused=%d)\n",
                 s->rb ? ring_readable(s->rb) : (size_t)0, (int)s->paused);
}

/* The clock that is never set, in microseconds and in milliseconds. */
static int64_t
now_us(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static int64_t
now_ms(void)
{
    return now_us() / 1000;
}

/* The device took so many frames. */
static void
stream_given(pa_stream *s, snd_pcm_sframes_t frames)
{
    if (!s->given)
        s->given_at = now_us();
    s->given += frames;
}

/*
 * A recovery is worth something when the device plays after it. One that
 * answers the next write with an error again, or takes audio and stops as
 * soon as it starts, is prepared without an error all the same, and would be
 * prepared again at every turn of the loop, each time with audio that nobody
 * hears. So a device that stops again, this many times in a row, before it
 * can have played a third of what it was given is dead: it is closed and
 * opened again with the growing waits of every device that dies at once.
 *
 * A device that runs empty because the audio came late has played all it was
 * given, and that takes as long as the audio lasts. It is never counted,
 * however often it happens. Nor is a plug-in that hands the audio on to
 * another program and is at first ahead of the sound: those known to do so
 * hand it on no faster than in half the time it lasts.
 */
#define RECOVERIES_IN_VAIN 3

static int
stream_recovers_in_vain(pa_stream *s)
{
    if (s->given && s->ss.rate &&
        (now_us() - s->given_at) * 3 >= s->given * 1000000 / s->ss.rate)
        s->in_vain = 0;
    else
        s->in_vain++;
    s->given = 0;
    return s->in_vain >= RECOVERIES_IN_VAIN;
}

static int
stream_prepare(pa_stream *s)
{
    snd_pcm_sframes_t avail;
    int ran_empty;
    int told;

    if (!s->pcm)
        return -1;
    ran_empty = snd_pcm_state(s->pcm) == SND_PCM_STATE_XRUN;
    if (ran_empty)
        stream_say_ran_empty(s);
    if (ran_empty && s->clock_running && !s->paused)
        stream_played_bytes(s);
    stream_clock_freeze(s);
    if (stream_recovers_in_vain(s)) {
        shim_log("pcm stopped %u times in a row without playing what it was given\n",
                 s->in_vain);
        shim_stream_set_output(s, 0);
        return -1;
    }
    if (device_prepare(s->pcm) < 0) {
        shim_log("pcm prepare failed\n");
        shim_stream_set_output(s, 0);
        return -1;
    }
    s->pcm_started = 0;
    avail = device_avail(s->pcm);
    if (avail < 0) {
        /* prepare on the switcher leaves volumioOutput dead (Motivo).
         * This is the one underflow of the spell: the latch is taken so a
         * dry-ring check already armed does not report a second, and a
         * spell that the client knows of is not told again. */
        s->drop_unsafe = 1;
        shim_stream_set_output(s, 0);
        stream_cancel_underflow(s);
        told = s->underflow_sent;
        s->underflow_sent = 1;
        if (!told && s->underflow_cb)
            s->underflow_cb(s, s->underflow_cb_userdata);
        return -1;
    }
    /*
     * A prepare recovers a device that ran and stopped, and its descriptor
     * is in order after it. One that reports an error all the same is not
     * the descriptor of such a device: the far end has gone, and the loop
     * would be woken by it at every turn, with a prepare each time that
     * recovers nothing. The device is dead.
     */
    if (stream_descriptor_error(s)) {
        shim_log("pcm prepared, its descriptor still in error\n");
        shim_stream_set_output(s, 0);
        return -1;
    }
    /*
     * The device is prepared and has not started. What the library holds
     * is for it all the same, and the client may make no call that says
     * so: it writes when the library has room.
     */
    stream_first_write(s);
    return 0;
}

static void
stream_feed(pa_stream *s, pa_io_event_flags_t events)
{
    snd_pcm_sframes_t avail, wr;
    size_t fs, got, nbytes;
    int paused;

    shim_stream_maybe_yield(s);
    /*
     * A device that was found dead is taken away on the loop's next turn,
     * and the loop may call here once more in the turn that found it: a
     * device can report room beside its error. Nothing is written to it;
     * what the library holds is for the device that follows.
     */
    if (!s->pcm || s->reopen_due)
        return;
    if (!(events & (PA_IO_EVENT_INPUT | PA_IO_EVENT_OUTPUT)))
        return;

    fs = shim_frame_size(&s->ss);
    if (fs == 0 || !s->io_buf || !s->alsa_fs)
        return;
    avail = device_avail(s->pcm);
    if (avail < 0) {
        if (avail == -EBADFD || avail == -EAGAIN)
            return;
        shim_log("avail %s\n", snd_strerror((int)avail));
        if (stream_prepare(s) < 0)
            stream_schedule_reopen(s);
        return;
    }
    if (avail <= 0) {
        if (s->paused || ring_readable(s->rb) < fs)
            return;
        if (snd_pcm_state(s->pcm) != SND_PCM_STATE_PREPARED)
            return;
        avail = (snd_pcm_sframes_t)(s->io_buf_bytes / fs);
        if (avail <= 0)
            return;
    }
    /*
     * volumioswitch avail is local + target and can be a second or more.
     * Writing that in one wakeup is a USB/AML fill, not the DAC clock.
     * Cap to two periods. That is ALSA I/O, not pace matching.
     */
    if (snd_pcm_state(s->pcm) == SND_PCM_STATE_RUNNING && s->period &&
        avail > (snd_pcm_sframes_t)(s->period * 2))
        avail = (snd_pcm_sframes_t)(s->period * 2);
    nbytes = (size_t)avail * fs;
    if (nbytes > s->io_buf_bytes)
        nbytes = s->io_buf_bytes;
    avail = (snd_pcm_sframes_t)(nbytes / fs);
    if (avail <= 0)
        return;

    paused = s->paused;
    if (!(events & PA_IO_EVENT_OUTPUT))
        return;

    if (paused) {
        /*
         * A paused stream keeps a running device fed with silence. A device
         * that has stopped is given nothing, and it is ready for as long as
         * it is polled: it is left alone until the stream is told to play.
         */
        if (snd_pcm_state(s->pcm) != SND_PCM_STATE_RUNNING) {
            shim_stream_set_output(s, 0);
            return;
        }
        memset(s->io_buf, 0, (size_t)avail * s->alsa_fs);
        wr = device_writei(s->pcm, s->io_buf, (snd_pcm_uframes_t)avail);
        if (wr > 0) {
            s->unfed = 0;
            stream_given(s, wr);
        }
        if (wr < 0 && wr != -EAGAIN && stream_prepare(s) < 0)
            stream_schedule_reopen(s);
        return;
    }

    got = ring_peek(s->rb, s->io_buf, (size_t)avail * fs);
    if (got < fs) {
        shim_stream_set_output(s, 0);
        stream_arm_underflow(s);
        s->unfed = UNFED_CLIENT;
        return;
    }
    got = (got / fs) * fs;
    shim_apply_gain(s->io_buf, got, s->volume, &s->ss);
    shim_convert_to_alsa(s->io_buf, got / fs, s->ss.channels, s->ss.format,
                         s->alsa_fmt);
    wr = device_writei(s->pcm, s->io_buf, got / fs);
    if (wr < 0 && wr != -EAGAIN) {
        shim_log("writei %s, avail=%ld\n", snd_strerror((int)wr), (long)avail);
        if (stream_prepare(s) < 0)
            stream_schedule_reopen(s);
        return;
    }
    if (wr > 0) {
        s->unfed = 0;
        stream_given(s, wr);
        if (!s->pcm_started && snd_pcm_state(s->pcm) == SND_PCM_STATE_RUNNING)
            s->pcm_started = 1;
        ring_drop(s->rb, (size_t)wr * fs);
        if (ring_readable(s->rb) < fs) {
            shim_stream_set_output(s, 0);
            stream_arm_underflow(s);
            s->unfed = UNFED_CLIENT;
        }
        stream_clock_start(s);
        if (s->started_cb)
            s->started_cb(s, s->started_cb_userdata);
        s->started_cb = NULL;
    }
}

/*
 * The client may let go of its stream in any call that is made to it, and
 * such a call is made in the middle of the work on the stream: the stream is
 * held until the work is done.
 */
static void
io_cb(pa_mainloop_api *a, pa_io_event *e, int fd, pa_io_event_flags_t events,
      void *userdata)
{
    pa_stream *s = userdata;

    (void)a;
    (void)e;
    (void)fd;
    s->ref++;
    stream_feed(s, events);
    shim_stream_unref(s);
}

/*
 * The poll reported the PCM in error: an underrun on a hardware device,
 * a hangup, a dead descriptor. The mainloop hands it here before the I/O
 * callback runs, so the recovery is the one stream_prepare does, with the
 * position sampled, the clock frozen and the line in the diag, instead of
 * a bare prepare nobody sees. The I/O callback follows with the PREPARED
 * device: it writes if the ring has anything, otherwise it parks the
 * output and arms the underflow.
 */
void
shim_stream_poll_error(pa_stream *s)
{
    if (!s || !s->pcm)
        return;
    shim_log("poll error, pcm %s\n",
             snd_pcm_state_name(snd_pcm_state(s->pcm)));
    s->ref++; /* as in io_cb */
    if (stream_prepare(s) < 0)
        stream_schedule_reopen(s);
    shim_stream_unref(s);
}

/*
 * Underflow, as a Pulse server reports it: once per dry spell, after
 * ALSA has played out what it held when the ring ran dry.
 *
 * Each wait is what the PCM says it still holds, plus a margin; zero is
 * the PCM saying it is empty and gets the margin alone; a PCM that will
 * not say gets the whole buffer. At the check, a PCM that has stopped,
 * or reports nothing left, is dry. A PCM that is still running with a
 * delay that has moved since the last look is playing: down as it
 * consumes, up by a frame or two when a hardware pointer estimate steps
 * back; the new figure is waited out and the look repeated. One whose
 * delay is exactly where it was is a software plugin with a stuck figure,
 * and it is dry. Twice the configured buffer is the cap: no wait goes past
 * it, and what the PCM says there is believed only if it has gone down as
 * the time went by, as it does where the chain behind the PCM really holds
 * that much. Re-armed by the next write that queues data, and by flush.
 * Never without a PCM.
 */
static unsigned
stream_delay_ms(pa_stream *s, snd_pcm_sframes_t delay)
{
    if (delay <= 0 || !s->ss.rate)
        return 0;
    return (unsigned)((uint64_t)delay * 1000 / s->ss.rate);
}

static unsigned
stream_dry_cap_ms(pa_stream *s)
{
    return (unsigned)(2 * (s->configured_sink_usec / 1000)) + SHIM_UNDERFLOW_MARGIN_MS;
}

static long
stream_dry_elapsed_ms(pa_stream *s)
{
    return (long)(now_ms() - s->dry_since);
}

/* How long the PCM is given before it is looked at. */
static unsigned
stream_dry_wait(pa_stream *s, snd_pcm_sframes_t delay)
{
    unsigned wait = stream_delay_ms(s, delay) + SHIM_UNDERFLOW_MARGIN_MS;
    long left = (long)stream_dry_cap_ms(s) - stream_dry_elapsed_ms(s);

    return left > 0 && wait > (unsigned long)left ? (unsigned)left : wait;
}

/* Whether the delay has gone down since the ring ran dry, by half the time
 * that has passed or more. */
static int
stream_delay_goes_down(pa_stream *s, snd_pcm_sframes_t delay)
{
    return s->dry_first_delay > delay &&
           2 * (int64_t)stream_delay_ms(s, s->dry_first_delay - delay) >= stream_dry_elapsed_ms(s);
}

/* The client is told that its stream has run dry, once in a dry spell. */
static void
stream_tell_underflow(pa_stream *s, snd_pcm_sframes_t delay)
{
    s->underflow_sent = 1;
    shim_log("underflow after %ld ms, pcm %s delay=%ld\n", stream_dry_elapsed_ms(s),
             snd_pcm_state_name(snd_pcm_state(s->pcm)), (long)delay);
    if (s->underflow_cb)
        s->underflow_cb(s, s->underflow_cb_userdata);
}

static void
underflow_check(pa_mainloop_api *a, pa_time_event *e, const struct timeval *tv,
                void *userdata)
{
    pa_stream *s = userdata;
    snd_pcm_sframes_t delay = 0;
    size_t fs;
    int dry;

    (void)tv;
    if (a && a->time_free)
        a->time_free(e);
    if (s->underflow_ev == e)
        s->underflow_ev = NULL;
    if (s->underflow_sent || s->paused || !s->pcm || !s->rb)
        return;
    fs = shim_frame_size(&s->ss);
    if (!fs || ring_readable(s->rb) >= fs)
        return;
    if (snd_pcm_state(s->pcm) != SND_PCM_STATE_RUNNING)
        dry = 1;
    else if (device_delay(s->pcm, &delay) != 0 || delay <= 0)
        dry = 1;
    else if (stream_dry_elapsed_ms(s) >= (long)stream_dry_cap_ms(s) &&
             !stream_delay_goes_down(s, delay))
        dry = 1;
    else if (s->dry_last_delay < 0 || delay != s->dry_last_delay)
        dry = 0;
    else
        dry = 1;
    if (!dry) {
        s->dry_last_delay = delay;
        s->dry_wait_ms = stream_dry_wait(s, delay);
        s->underflow_ev = shim_after_ms(s->c->api, s->dry_wait_ms, underflow_check, s);
        if (s->underflow_ev)
            return;
    }
    stream_tell_underflow(s, delay);
}

static void
stream_arm_underflow(pa_stream *s)
{
    snd_pcm_sframes_t delay = 0;

    if (s->underflow_sent || s->underflow_ev || s->paused || !s->pcm)
        return;
    s->dry_since = now_ms();
    if (device_delay(s->pcm, &delay) == 0) {
        s->dry_last_delay = delay > 0 ? delay : 0;
        s->dry_wait_ms = stream_dry_wait(s, delay);
    } else {
        delay = -1;
        s->dry_last_delay = -1;
        s->dry_wait_ms = (unsigned)(s->configured_sink_usec / 1000) + SHIM_UNDERFLOW_MARGIN_MS;
    }
    s->dry_first_delay = s->dry_last_delay;
    shim_log("ring dry, pcm %s delay=%ld wait=%ums\n",
             snd_pcm_state_name(snd_pcm_state(s->pcm)), (long)delay,
             s->dry_wait_ms);
    s->underflow_ev = shim_after_ms(s->c->api, s->dry_wait_ms, underflow_check, s);
    /* No memory for the wait: told early, for never told the client would
     * wait for it for good. */
    if (!s->underflow_ev)
        stream_tell_underflow(s, delay);
}

static void
stream_cancel_underflow(pa_stream *s)
{
    if (s->underflow_ev && s->c->api->time_free)
        s->c->api->time_free(s->underflow_ev);
    s->underflow_ev = NULL;
}

/*
 * The closes that are on their way. A close is made on a thread of its own
 * because it may not return: it waits for the driver, or for the plug-ins in
 * front of the card. It is waited for because the card may be taken until it
 * returns, and for so long only: a close that does not return in this time
 * may never do so, and the card may be there all the same, as one is that
 * was pulled out and put in again.
 */
#define CLOSE_WAIT_MS 3000

struct closing {
    struct closing *next;
    snd_pcm_t *pcm;
    int64_t since; /* when it began, in ms */
    int late;      /* it has been found to take longer than is waited for */
};

/* The device is being opened yet and is closed when it comes. */
#define CLOSE_NOT_BEGUN INT64_MAX

static pthread_mutex_t closes_lock = PTHREAD_MUTEX_INITIALIZER;
static struct closing *closes;

static void
closing_enter(struct closing *c, int64_t since)
{
    c->since = since;
    pthread_mutex_lock(&closes_lock);
    c->next = closes;
    closes = c;
    pthread_mutex_unlock(&closes_lock);
    __sync_fetch_and_add(&pcm_closes_in_flight, 1);
}

/* The device has come, and its close begins now. */
static void
closing_begins(struct closing *c)
{
    pthread_mutex_lock(&closes_lock);
    c->since = now_ms();
    pthread_mutex_unlock(&closes_lock);
}

/* It has returned. What held it is freed before it is counted out. */
static void
closing_leave(struct closing *c)
{
    struct closing **at = &closes;

    pthread_mutex_lock(&closes_lock);
    while (*at != c)
        at = &(*at)->next;
    *at = c->next;
    pthread_mutex_unlock(&closes_lock);
}

/* Whether a close is on its way that is still waited for. When late is
 * given it is set to 1 if one was found that is not, and was before. */
static int
closes_awaited(int *late)
{
    struct closing *c;
    int64_t now;
    int awaited = 0;

    if (!in_flight(&pcm_closes_in_flight))
        return 0;
    now = now_ms();
    pthread_mutex_lock(&closes_lock);
    for (c = closes; c; c = c->next) {
        if (c->since == CLOSE_NOT_BEGUN || now - c->since < CLOSE_WAIT_MS) {
            awaited = 1;
        } else if (late && !c->late) {
            c->late = 1;
            *late = 1;
        }
    }
    pthread_mutex_unlock(&closes_lock);
    return awaited;
}

static void
close_device(snd_pcm_t *pcm)
{
    snd_pcm_nonblock(pcm, 1);
    snd_pcm_drop(pcm);
    snd_pcm_close(pcm);
}

static void *
pcm_close_worker(void *arg)
{
    struct closing *c = arg;

    shim_thread_name("shim-close");
    close_device(c->pcm);
    closing_leave(c);
    free(c);
    __sync_fetch_and_sub(&pcm_closes_in_flight, 1);
    return NULL;
}

/*
 * Gives the device to a thread that closes it. Where no thread is to be had
 * it is closed here: a device that is not closed stays taken, by this very
 * program, for as long as it runs.
 */
static void
stream_abandon_pcm(snd_pcm_t *pcm)
{
    struct closing *c;
    pthread_t t;
    pthread_attr_t attr;
    int err = ENOMEM;

    if (!pcm)
        return;
    c = calloc(1, sizeof(*c));
    if (c) {
        c->pcm = pcm;
        closing_enter(c, now_ms());
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        err = pthread_create(&t, &attr, pcm_close_worker, c);
        pthread_attr_destroy(&attr);
    }
    if (err == 0)
        return;
    shim_log("pcm close: no thread for it (%s), closed in place\n", strerror(err));
    close_device(pcm);
    if (c) {
        closing_leave(c);
        free(c);
        __sync_fetch_and_sub(&pcm_closes_in_flight, 1);
    }
}

/*
 * What ALSA says while it opens the device. ALSA's own handler writes to
 * stderr, at every try and whether or not the library's lines are asked
 * for; this one keeps the first thing said in an open and writes nothing.
 * The first is the cause ("Unknown parameter dmix:CARD"); what follows it
 * says what came of it. It goes on the line about the failed open.
 * The handler is one for the whole process, so what is kept is kept for
 * each thread: a device being closed on another thread may speak too.
 */
static __thread char alsa_said[160];

static void
keep_alsa(const char *file, int line, const char *fn, int err, const char *fmt,
          ...)
{
    va_list ap;

    (void)file;
    (void)line;
    (void)fn;
    (void)err;
    if (alsa_said[0] || !fmt)
        return;
    va_start(ap, fmt);
    vsnprintf(alsa_said, sizeof(alsa_said), fmt, ap);
    va_end(ap);
}

/*
 * A device that dies within this long of its open was not whole. It is the
 * longest wait of the row, so a device that keeps dying is opened no more
 * often than that wait allows, however long each one lasts.
 */
#define PCM_WHOLE_MS 800

/* The device was opened now, at this step of the row of waits. */
static void
stream_opened_now(pa_stream *s)
{
    s->opened_attempts = s->acquire_attempts;
    if (clock_gettime(CLOCK_MONOTONIC, &s->opened_at) != 0)
        memset(&s->opened_at, 0, sizeof(s->opened_at));
}

/* 1 when the device the stream has was opened less than PCM_WHOLE_MS ago. */
static int
stream_opened_just_now(const pa_stream *s)
{
    struct timespec now;
    int64_t ms;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    ms = ((int64_t)now.tv_sec - (int64_t)s->opened_at.tv_sec) * 1000 +
         ((int64_t)now.tv_nsec - (int64_t)s->opened_at.tv_nsec) / 1000000;
    return ms < PCM_WHOLE_MS;
}

static void
stream_reset_acquire(pa_stream *s)
{
    s->acquire_attempts = 0;
    s->busy_waits = 0;
    s->busy_wait_logged = 0;
    s->busy_fail_logged = 0;
    s->yield_wait_logged = 0;
}

/*
 * The hand-over file keeps the device closed for as long as it is there.
 * A stream that wants to play and is kept waiting says so, once for each
 * wait: without the line a stream that stays silent for this reason looks
 * the same in the log as one that was never started.
 */
static int
stream_yield_holds(pa_stream *s)
{
    if (!shim_yield_requested())
        return 0;
    if (!s->yield_wait_logged) {
        s->yield_wait_logged = 1;
        shim_log("pcm wait %s: the hand-over file %s is there\n",
                 shim_playback_device(), getenv("APULSE_YIELD_PATH"));
    }
    return 1;
}

/*
 * No device is opened while the close of an earlier one is still on its
 * way: on a card that takes one client the open would find it busy. Nor is
 * one opened beside an open that is on its way, whichever stream it is for.
 * A close returns within the first waits. One that stays away longer than it
 * is waited for is said, once: the open that follows may find the card held
 * by it. An open that takes long has its own line (stream_open_pcm).
 */
static int
close_holds(void)
{
    int late = 0;

    if (closes_awaited(&late))
        return 1;
    if (late)
        shim_log("pcm wait %s: an earlier close of the device has not returned,"
                 " the device is opened without it\n", shim_playback_device());
    return in_flight(&pcm_opens_in_flight) != 0;
}

/*
 * Waits until no close is on its way that an open waits for, for at most ms
 * milliseconds, and says whether that came. A close that returns does so
 * within a few milliseconds. The wait is the time that has passed, not the
 * number of its sleeps: a signal cuts a sleep short.
 */
static int
stream_closes_returned(unsigned ms)
{
    const struct timespec step = {0, 1000 * 1000};
    struct timespec from, now;
    int64_t waited;

    if (clock_gettime(CLOCK_MONOTONIC, &from) != 0)
        return !closes_awaited(NULL);
    while (closes_awaited(NULL)) {
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return 0;
        /* In nanoseconds: counted in whole milliseconds, a wait that
         * began before the clock's second turned came out one too many. */
        waited = ((int64_t)now.tv_sec - (int64_t)from.tv_sec) * 1000000000LL +
                 ((int64_t)now.tv_nsec - (int64_t)from.tv_nsec);
        if (waited >= (int64_t)ms * 1000000LL)
            return 0;
        nanosleep(&step, NULL);
    }
    return 1;
}

/*
 * A failed open is said once. The open is tried again for as long as the
 * stream wants to play, and it fails each time for the same reason: said
 * at every try, the line fills the log of a player that is left on.
 * It is said again when the reason is another, and when the device has
 * been open in between. The reason is ALSA's error of the open, which is
 * negative, or one of the numbers below for an opened device that refuses
 * the stream.
 */
enum {
    REFUSED_RATE_NEAR = 1, /* the device offers another rate */
    REFUSED_PARAMS,        /* any other part of the stream */
};

static int
open_fail_is_new(pa_stream *s, int reason)
{
    if (s->open_fail_said == reason)
        return 0;
    s->open_fail_said = reason;
    return 1;
}

/* The playback nodes that are held, and by whom: another program, or this
 * one, with a stream of its own or a close that has not returned. Used only
 * to name a waiter or a single hard fail, not to decide whether to open:
 * plug:volumio's EBUSY is the truth. */
static void
pcm_holders_note(char *buf, size_t buflen)
{
    glob_t g;
    size_t used = 0;
    size_t i;

    if (!buf || buflen < 2)
        return;
    buf[0] = '\0';
    if (glob("/proc/asound/card*/pcm*p/sub*/status", 0, NULL, &g) != 0)
        return;
    for (i = 0; i < g.gl_pathc; i++) {
        FILE *f = fopen(g.gl_pathv[i], "r");
        char line[128];
        pid_t pid = 0;

        if (!f)
            continue;
        while (fgets(line, sizeof(line), f)) {
            char *p = strstr(line, "owner_pid");

            if (!p)
                continue;
            p = strchr(p, ':');
            if (!p)
                continue;
            pid = (pid_t)strtoul(p + 1, NULL, 10);
            break;
        }
        fclose(f);
        if (pid <= 0)
            continue;
        {
            char commpath[64];
            char comm[32];
            FILE *cf;
            size_t n;

            comm[0] = '?';
            comm[1] = '\0';
            snprintf(commpath, sizeof(commpath), "/proc/%ld/comm", (long)pid);
            cf = fopen(commpath, "r");
            if (cf) {
                if (fgets(comm, sizeof(comm), cf)) {
                    n = strlen(comm);
                    if (n && comm[n - 1] == '\n')
                        comm[n - 1] = '\0';
                }
                fclose(cf);
            }
            n = (size_t)snprintf(buf + used, buflen - used, "%s%s=%ld",
                                 used ? " " : "", comm, (long)pid);
            if (n >= buflen - used)
                break;
            used += n;
        }
    }
    globfree(&g);
}

/*
 * ALSA runs the hooks of its configuration at the first lookup that is made
 * in it, and takes them out of it whether they ran or failed. A hook that
 * cannot run in this process therefore fails one lookup, the first, and no
 * later one. PulseAudio's hook is such a one wherever its ALSA plug-ins are
 * installed: its module asks libpulse for names this library does not have.
 * The first lookup of a process was the first open of the card, and that
 * open failed for it.
 *
 * So the device is looked up here before it is opened, as the open itself
 * looks it up. A hook that cannot run fails this lookup and is gone; the
 * open that follows does not meet it. The lookup's error and what ALSA said
 * of it are given back for the line that is written when the open then
 * succeeds. A lookup that fails for the device's own sake is followed by an
 * open that fails and says why, so nothing is said of it here.
 *
 * An update of ALSA's configuration may free the tree it replaces, and any
 * thread of the process may make one. So the lookup searches a tree it
 * holds: alsa-lib 1.1.2 and later hand the configuration out held, and it
 * stays whole until it is let go. An older alsa-lib does not have the two
 * calls. They are asked for weakly: where they are absent the library
 * loads all the same, the two names are null, and the lookup goes by the
 * global tree after an update.
 */
extern int snd_config_update_ref(snd_config_t **top) __attribute__((weak));
extern void snd_config_unref(snd_config_t *top) __attribute__((weak));

static int
stream_look_up_device(const char *dev, char *said, size_t saidlen)
{
    snd_config_t *top = NULL, *found = NULL;
    int held = snd_config_update_ref && snd_config_unref;
    int err;

    said[0] = '\0';
    alsa_said[0] = '\0';
    snd_lib_error_set_handler(keep_alsa);
    if (held) {
        err = snd_config_update_ref(&top);
        if (err < 0)
            top = NULL;
    } else {
        err = snd_config_update();
        top = snd_config;
    }
    if (err >= 0)
        err = snd_config_search_definition(top, "pcm", dev, &found);
    snd_lib_error_set_handler(NULL);
    if (err >= 0 && found)
        snd_config_delete(found);
    if (held && top)
        snd_config_unref(top);
    if (err >= 0)
        return 0;
    snprintf(said, saidlen, "%s", alsa_said);
    return err;
}

/*
 * An open of the device, made on a thread of its own: what is asked for and
 * what came of it. Nothing of the stream is touched there. Whoever finds it
 * ended has the handle and frees the rest; an open the stream has left is
 * closed and freed by its own thread.
 */
struct opening {
    pthread_mutex_t lock;
    pthread_cond_t ended;
    int done;
    int left;
    struct closing closing; /* its place among the closes once it is left */

    char *dev;
    pa_sample_spec ss;
    snd_pcm_uframes_t want_period;
    snd_pcm_uframes_t want_buffer;

    snd_pcm_t *pcm;
    int err;             /* ALSA's error of the open itself */
    const char *refused; /* the part of the stream the opened device refuses */
    unsigned near;       /* the rate it offers in place of the stream's, or 0 */
    snd_pcm_format_t alsa_fmt;
    size_t alsa_fs;
    unsigned rate;
    snd_pcm_uframes_t period;
    snd_pcm_uframes_t buffer;
    char said[sizeof(alsa_said)];
    int looked;
    char looked_said[sizeof(alsa_said)];
    char holders[256];
};

static void
open_device(struct opening *o)
{
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    unsigned rate = o->ss.rate;
    int dir = 0;
    int err;

    o->looked = stream_look_up_device(o->dev, o->looked_said, sizeof(o->looked_said));
    alsa_said[0] = '\0';
    snd_lib_error_set_handler(keep_alsa);
    o->err = snd_pcm_open(&o->pcm, o->dev, SND_PCM_STREAM_PLAYBACK, 0);
    snd_lib_error_set_handler(NULL);
    snprintf(o->said, sizeof(o->said), "%s", alsa_said);
    if (o->err < 0) {
        o->pcm = NULL;
        if (o->err == -EBUSY)
            pcm_holders_note(o->holders, sizeof(o->holders));
        return;
    }

    o->refused = "out of memory";
    if (snd_pcm_hw_params_malloc(&hw) < 0)
        return;
    o->refused = "the device offers nothing";
    if (snd_pcm_hw_params_any(o->pcm, hw) < 0)
        goto out;
    o->refused = "interleaved samples are refused";
    if (snd_pcm_hw_params_set_access(o->pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0)
        goto out;
    o->refused = "the sample format is refused";
    if (set_app_format(o->pcm, hw, o->ss.format, &o->alsa_fmt) < 0)
        goto out;
    o->alsa_fs = shim_alsa_frame_size(o->alsa_fmt, o->ss.channels);
    if (o->alsa_fs == 0)
        goto out;
    /* Application rate is the client's. The outer plug resamples to the slave.
     * set_rate_near on an ioplug can snap 44.1 to 48 or 88.2 and play fast.
     * If the exact rate is refused, fail: do not write 44.1 frames at 48 k. */
    o->refused = "the rate is refused";
    snd_pcm_hw_params_set_rate_resample(o->pcm, hw, 1);
    if (snd_pcm_hw_params_set_rate(o->pcm, hw, rate, 0) < 0) {
        if (snd_pcm_hw_params_set_rate_near(o->pcm, hw, &rate, &dir) < 0)
            goto out;
        if (rate != o->ss.rate) {
            o->near = rate;
            goto out;
        }
    }
    o->rate = rate;
    o->refused = "the channels are refused";
    if (snd_pcm_hw_params_set_channels(o->pcm, hw, o->ss.channels) < 0)
        goto out;
    o->refused = "no period is accepted";
    if (pick_period(o->pcm, hw, o->want_period, &o->period) < 0)
        goto out;
    /*
     * The period of a device need not be a whole number of frames at the
     * client's rate: 1024 frames of a device held at 48 kHz are 940.8 at
     * 44.1 kHz behind plug. There the exact figure is refused, and so is
     * every whole number of periods as the buffer. The nearest the device
     * offers is taken then.
     */
    if (snd_pcm_hw_params_set_period_size(o->pcm, hw, o->period, 0) < 0) {
        dir = 0;
        if (snd_pcm_hw_params_set_period_size_near(o->pcm, hw, &o->period, &dir) < 0)
            goto out;
    }
    o->refused = "no buffer is accepted";
    if (pick_buffer(o->pcm, hw, o->period, o->want_buffer, &o->buffer) == 0) {
        if (snd_pcm_hw_params_set_buffer_size(o->pcm, hw, o->buffer) < 0)
            goto out;
    } else {
        o->buffer = o->want_buffer > 4 * o->period ? o->want_buffer : 4 * o->period;
        if (snd_pcm_hw_params_set_buffer_size_near(o->pcm, hw, &o->buffer) < 0)
            goto out;
    }
    o->refused = "the parameters are refused";
    if (snd_pcm_hw_params(o->pcm, hw) < 0)
        goto out;
    snd_pcm_hw_params_get_period_size(hw, &o->period, &dir);
    snd_pcm_hw_params_get_buffer_size(hw, &o->buffer);

    /* How much room the device is to have before it says so. Without it the
     * device goes by what it is set to itself, and plays. */
    err = snd_pcm_sw_params_malloc(&sw);
    if (err >= 0) {
        err = snd_pcm_sw_params_current(o->pcm, sw);
        if (err >= 0)
            err = snd_pcm_sw_params_set_avail_min(o->pcm, sw, o->period);
        if (err >= 0)
            err = snd_pcm_sw_params(o->pcm, sw);
        snd_pcm_sw_params_free(sw);
    }
    if (err < 0)
        shim_log("pcm open %s: the device keeps its own wake-up: %s\n", o->dev,
                 snd_strerror(err));
    o->refused = "the device is not prepared";
    if (device_prepare(o->pcm) < 0)
        goto out;
    o->refused = NULL;
out:
    snd_pcm_hw_params_free(hw);
}

static void
opening_free(struct opening *o)
{
    pthread_cond_destroy(&o->ended);
    pthread_mutex_destroy(&o->lock);
    free(o->dev);
    free(o);
}

static void *
opening_worker(void *arg)
{
    struct opening *o = arg;
    int left;

    shim_thread_name("shim-open");
    open_device(o);
    pthread_mutex_lock(&o->lock);
    left = o->left;
    /* Counted as a close from the moment it was left. */
    if (left)
        closing_begins(&o->closing);
    __sync_fetch_and_sub(&pcm_opens_in_flight, 1);
    o->done = 1;
    pthread_cond_signal(&o->ended);
    pthread_mutex_unlock(&o->lock);
    if (left) {
        if (o->pcm)
            close_device(o->pcm);
        closing_leave(&o->closing);
        opening_free(o);
        __sync_fetch_and_sub(&pcm_closes_in_flight, 1);
    }
    return NULL;
}

/*
 * Begins the open the stream asks for. Where no thread is to be had it is
 * made here, and has ended when this returns.
 */
static struct opening *
opening_begin(pa_stream *s)
{
    struct opening *o = calloc(1, sizeof(*o));
    size_t fs = shim_frame_size(&s->ss);
    pthread_condattr_t clock;
    pthread_attr_t detached;
    pthread_t t;
    int err;

    if (!o)
        return NULL;
    o->dev = strdup(shim_playback_device());
    if (!o->dev) {
        free(o);
        return NULL;
    }
    o->ss = s->ss;
    if (fs) {
        o->want_period = s->attr.minreq / fs;
        o->want_buffer = s->attr.tlength / fs;
    }
    pthread_mutex_init(&o->lock, NULL);
    pthread_condattr_init(&clock);
    pthread_condattr_setclock(&clock, CLOCK_MONOTONIC);
    pthread_cond_init(&o->ended, &clock);
    pthread_condattr_destroy(&clock);

    pthread_attr_init(&detached);
    pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
    __sync_fetch_and_add(&pcm_opens_in_flight, 1);
    err = pthread_create(&t, &detached, opening_worker, o);
    pthread_attr_destroy(&detached);
    if (err != 0) {
        open_device(o);
        o->done = 1;
        __sync_fetch_and_sub(&pcm_opens_in_flight, 1);
    }
    return o;
}

/* Waits until the open has ended, for at most ms milliseconds, and says
 * whether it has. */
static int
opening_ended(struct opening *o, unsigned ms)
{
    struct timespec until;
    int done, err = 0;

    if (clock_gettime(CLOCK_MONOTONIC, &until) != 0)
        ms = 0;
    until.tv_sec += ms / 1000;
    until.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&o->lock);
    while (!o->done && ms && err == 0)
        err = pthread_cond_timedwait(&o->ended, &o->lock, &until);
    done = o->done;
    pthread_mutex_unlock(&o->lock);
    return done;
}

/* What the stream waited for is there: it is the stream's no more. */
static struct opening *
stream_end_opening(pa_stream *s)
{
    struct opening *o = s->opening;

    s->opening = NULL;
    if (s->opening_ev && s->c->api->time_free)
        s->c->api->time_free(s->opening_ev);
    s->opening_ev = NULL;
    return o;
}

/*
 * The stream does not want the device any more that is being opened for it.
 * A device that is there is closed as any other. An open that is still on
 * its way closes its device itself when it ends, and counts as a close that
 * has not returned until then: no other open is made beside it.
 */
static void
stream_leave_opening(pa_stream *s)
{
    struct opening *o;
    int done;

    if (!s->opening)
        return;
    o = stream_end_opening(s);
    pthread_mutex_lock(&o->lock);
    done = o->done;
    if (!done) {
        closing_enter(&o->closing, CLOSE_NOT_BEGUN);
        o->left = 1;
    }
    pthread_mutex_unlock(&o->lock);
    if (!done)
        return;
    stream_abandon_pcm(o->pcm);
    opening_free(o);
}

/* The open has ended, and the stream is given what came of it. */
static int
stream_take_opening(pa_stream *s)
{
    struct opening *o = stream_end_opening(s);
    size_t fs = shim_frame_size(&s->ss);
    const char *why;
    struct pollfd *fds;
    int nfds, k;

    s->card_busy = o->err == -EBUSY;
    if (o->err == -EBUSY) {
        s->busy_waits++;
        if (!s->busy_wait_logged) {
            s->busy_wait_logged = 1;
            shim_log("pcm wait %s%s%s\n", o->dev,
                     o->holders[0] ? " holder=" : "", o->holders);
        }
        if (s->busy_waits >= 7 && !s->busy_fail_logged) {
            s->busy_fail_logged = 1;
            shim_log("pcm open %s failed: Device or resource busy%s%s\n",
                     o->dev, o->holders[0] ? " holder=" : "", o->holders);
        }
        opening_free(o);
        return -1;
    }
    if (o->err < 0) {
        if (open_fail_is_new(s, o->err))
            shim_log("pcm open %s failed: %s%s%s%s\n", o->dev,
                     snd_strerror(o->err), o->said[0] ? " (ALSA: " : "",
                     o->said, o->said[0] ? ")" : "");
        opening_free(o);
        return -1;
    }
    if (o->looked < 0)
        shim_log("pcm open %s: a lookup in alsa's configuration failed before it: %s%s%s%s\n",
                 o->dev, snd_strerror(o->looked),
                 o->looked_said[0] ? " (ALSA: " : "", o->looked_said,
                 o->looked_said[0] ? ")" : "");

    why = o->refused;
    if (o->near) {
        if (open_fail_is_new(s, REFUSED_RATE_NEAR))
            shim_log("pcm rate %u refused (near=%u)\n", s->ss.rate, o->near);
        why = NULL;
        goto fail;
    }
    if (why)
        goto fail;

    s->pcm = o->pcm;
    s->alsa_fmt = o->alsa_fmt;
    s->alsa_fs = o->alsa_fs;
    s->period = o->period;
    s->io_buf_bytes = (size_t)o->period * 4 * fs;
    if (s->io_buf_bytes < fs)
        s->io_buf_bytes = fs * 4;
    free(s->io_buf);
    s->io_buf = malloc(s->io_buf_bytes);
    why = "out of memory";
    if (!s->io_buf)
        goto fail;

    /*
     * The descriptors of the device, all of them and in its order, are one
     * event of the loop: what they report is asked of the device for all
     * of them at once. Output on is the events they ask for between them.
     */
    nfds = snd_pcm_poll_descriptors_count(s->pcm);
    if (nfds < 0)
        nfds = 0;
    fds = calloc((size_t)nfds + 1, sizeof(*fds));
    if (!fds)
        goto fail;
    nfds = snd_pcm_poll_descriptors(s->pcm, fds, (unsigned int)nfds);
    /* Without a descriptor nothing ever says that the device has room. */
    if (nfds <= 0) {
        free(fds);
        why = "it has no descriptor to wait for";
        goto fail;
    }
    s->ioe_events = PA_IO_EVENT_NULL;
    for (k = 0; k < nfds; k++) {
        if (fds[k].events & POLLIN)
            s->ioe_events |= PA_IO_EVENT_INPUT;
        if (fds[k].events & POLLOUT)
            s->ioe_events |= PA_IO_EVENT_OUTPUT;
    }
    s->ioe = shim_io_new_pcm(s->c->api, s->pcm, fds, nfds, s->ioe_events,
                             io_cb, s);
    free(fds);
    if (!s->ioe)
        goto fail;
    s->out_enabled = 1;
    s->pcm_started = 0;
    s->given = 0;
    s->in_vain = 0;
    if (s->ss.rate)
        s->configured_sink_usec =
            (pa_usec_t)((uint64_t)o->buffer * 1000000ULL / s->ss.rate);
    /*
     * The wait is over here and not before: a device that ALSA opens and
     * that then refuses the stream is still waited for, with the growing
     * times between the tries. Where the row of waits stood is kept with
     * the time of the open, for a device that dies at once.
     */
    stream_opened_now(s);
    stream_reset_acquire(s);
    s->open_fail_said = 0;
    stream_watch_yield(s);
    shim_log("pcm open %s period=%lu buffer=%lu rate=%u client_fmt=%d alsa=%s\n",
             o->dev, (unsigned long)o->period, (unsigned long)o->buffer, o->rate,
             (int)s->ss.format, shim_alsa_format_name(s->alsa_fmt));
    opening_free(o);
    return 0;

fail:
    if (why && open_fail_is_new(s, REFUSED_PARAMS))
        shim_log("pcm open %s failed: %s (rate=%u channels=%u client_fmt=%d)\n",
                 o->dev, why, s->ss.rate, (unsigned)s->ss.channels,
                 (int)s->ss.format);
    s->alsa_fs = 0;
    s->pcm = NULL;
    stream_abandon_pcm(o->pcm);
    opening_free(o);
    return -1;
}

/*
 * How long a call waits for an open it makes. An open is over in well under
 * a tenth of a second on a sound card, and the client is then told by it, as
 * by every open that is quick: a stream that is filled next goes by whether
 * another program holds the card. The loop's lock is held for that time and
 * no longer. An open that takes more, as one may that waits for a far end to
 * answer, is looked after by a timer.
 */
#define OPEN_WAIT_MS 500
#define OPENING_LOOK_MS 20

static void opening_look(pa_mainloop_api *a, pa_time_event *e,
                         const struct timeval *tv, void *userdata);

/* Takes the next try of the device away. */
static void
stream_stop_acquire(pa_stream *s)
{
    if (s->acquire_ev && s->c->api->time_free)
        s->c->api->time_free(s->acquire_ev);
    s->acquire_ev = NULL;
    s->acquire_due = 0;
}

/* Whether the device is tried again without a call of the client. */
static int
stream_has_a_try(const pa_stream *s)
{
    return s->acquire_ev || s->acquire_due;
}

/* No memory for the timer: nobody would take the device when it comes, or
 * give it up when the card is asked back. It goes as it comes then, and the
 * stream's next try opens it again. */
static void
stream_look_later(pa_stream *s)
{
    s->opening_ev = shim_after_ms(s->c->api, OPENING_LOOK_MS, opening_look, s);
    if (s->opening_ev)
        return;
    shim_log("pcm open %s given up, no memory to wait for it\n", s->opening->dev);
    stream_leave_opening(s);
}

/*
 * An open that took long is looked after until it ends. The stream is then
 * given the device as by the try that began it: one that is to play plays,
 * and a paused one keeps it, not started. When the card is asked back before
 * that, the device goes as it comes, and the stream is one that waits for
 * the card.
 */
static void
opening_look(pa_mainloop_api *a, pa_time_event *e, const struct timeval *tv,
             void *userdata)
{
    pa_stream *s = userdata;

    (void)tv;
    s->opening_ev = NULL;
    if (a && a->time_free)
        a->time_free(e);
    if (!s->opening)
        return;
    if (shim_yield_requested()) {
        shim_log("pcm open %s given up, the card is asked back\n", s->opening->dev);
        stream_leave_opening(s);
        return;
    }
    if (!opening_ended(s->opening, 0)) {
        stream_look_later(s);
        return;
    }
    if (stream_take_opening(s) < 0)
        return; /* a stream that is to play has its timer for the next try */
    shim_stream_set_output(s, 0);
    stream_stop_acquire(s);
    if (s->want_running) {
        s->paused = 0;
        stream_clock_start(s);
        stream_output_on(s);
    }
}

static int
stream_open_pcm(pa_stream *s)
{
    if (s->pcm)
        return 0;
    if (stream_yield_holds(s))
        return -1;
    if (close_holds())
        return -1;
    if (s->opening)
        return opening_ended(s->opening, 0) ? stream_take_opening(s) : -1;
    s->opening = opening_begin(s);
    if (!s->opening)
        return -1;
    if (opening_ended(s->opening, OPEN_WAIT_MS))
        return stream_take_opening(s);
    shim_log("pcm open %s takes long, the client is not kept waiting for it\n",
             s->opening->dev);
    stream_look_later(s);
    return -1;
}

static void
stream_detach_io(pa_stream *s)
{
    if (!s->ioe)
        return;
    s->c->api->io_free(s->ioe);
    s->ioe = NULL;
    s->out_enabled = 0;
}

static void
stream_close_pcm(pa_stream *s, int keep_position)
{
    s->reopen_due = 0;
    stream_unwatch_yield(s);
    stream_cancel_underflow(s);
    s->underflow_sent = 0;
    if (s->pcm) {
        stream_abandon_pcm(s->pcm);
        s->pcm = NULL;
        shim_log("pcm close handed off keep=%d\n", keep_position);
    }
    free(s->io_buf);
    s->io_buf = NULL;
    s->io_buf_bytes = 0;
    if (s->rb)
        ring_drop(s->rb, ring_readable(s->rb));
    if (keep_position)
        stream_clock_hold(s);
    else {
        s->timing.write_index = 0;
        s->timing.read_index = 0;
        stream_clock_reset(s);
    }
}

static void
stream_release(pa_stream *s, int keep_position)
{
    if (!s || !s->pcm)
        return;
    stream_detach_io(s);
    stream_close_pcm(s, keep_position);
}

/*
 * Opens the device for the stream. Only a connected stream has a device:
 * an uncork or a write that comes after the disconnect opens none.
 */
int
shim_stream_acquire(pa_stream *s)
{
    if (s->pcm)
        return 0;
    if (s->state != PA_STREAM_READY)
        return -1;
    if (s->reopen_wait)
        return -1;
    if (stream_yield_holds(s))
        return -1;
    if (close_holds())
        return -1;
    if (stream_open_pcm(s) < 0)
        return -1;
    shim_stream_set_output(s, 0);
    return 0;
}

/* The wait for the next try is over, and this is the try. */
static void
stream_acquire_again(pa_stream *s)
{
    int waiting = s->reopen_wait;

    s->reopen_wait = 0;
    if (!s->want_running && !waiting)
        return;
    if (shim_stream_acquire(s) == 0) {
        if (s->want_running) {
            s->paused = 0;
            stream_clock_start(s);
            stream_output_on(s);
        }
        return;
    }
    if (s->want_running || waiting)
        shim_stream_schedule_acquire(s);
}

static void
acquire_retry(pa_mainloop_api *a, pa_time_event *e, const struct timeval *tv,
              void *userdata)
{
    pa_stream *s = userdata;

    (void)tv;
    s->acquire_ev = NULL;
    if (a && a->time_free)
        a->time_free(e);
    stream_acquire_again(s);
}

/* The next try of the device, so long from now. Without memory for its timer
 * the loop looks at the time itself: a client whose buffer is full has
 * nothing to write and no call to make, and nobody else would try. */
static void
stream_acquire_after(pa_stream *s, unsigned ms)
{
    s->acquire_ev = shim_after_ms(s->c->api, ms, acquire_retry, s);
    if (s->acquire_ev)
        return;
    s->acquire_due = now_us() + (int64_t)ms * 1000;
    shim_loop_owes(s);
}

void
shim_stream_schedule_acquire(pa_stream *s)
{
    static const unsigned back[] = {50, 100, 200, 400, 800};
    unsigned i, ms;

    stream_stop_acquire(s);
    if (s->state != PA_STREAM_READY)
        return;
    if (shim_yield_requested()) {
        stream_acquire_after(s, 50);
        return;
    }
    i = (unsigned)s->acquire_attempts;
    if (i >= 5)
        i = 4;
    ms = back[i];
    if (s->acquire_attempts < 5)
        s->acquire_attempts++;
    stream_acquire_after(s, ms);
}

/*
 * The card is given up: the device is closed, what the library held is
 * dropped, and the position is held where it stood.
 */
static void
stream_hand_over(pa_stream *s)
{
    stream_stop_acquire(s);
    stream_reset_acquire(s);
    stream_clock_last_look(s);
    stream_clock_freeze(s);
    stream_release(s, 1);
}

/*
 * The device is dead: it is closed, and the stream's timer opens it again.
 *
 * When the hand-over file is there the dead device is given up as every
 * device is at a hand-over: what the library held is dropped and the
 * position is held. The stream is then a stream whose card was taken, and
 * it gets the card back as every such stream does: at the client's next
 * write, for which there is room again, or when the client next tells it
 * to play. Kept apart from that, with its buffer full, it had no timer and
 * no room for the write that sets one, and stayed closed after the file
 * was gone.
 *
 * The file is looked at once. Whatever it does after that look, the stream
 * is left in one of the two states and never between them.
 *
 * The first try comes after the first wait of the row when the device had
 * stayed whole. A device that died at once was not whole, and the row it
 * was opened in goes on from where it stood: a card that opens and dies is
 * tried less and less often, as a card that refuses the open is, and not
 * at the first wait for as long as it does so.
 */
static void
stream_reopen_pcm(pa_stream *s)
{
    int step = 0;

    if (shim_yield_requested()) {
        if (s->pcm)
            stream_hand_over(s);
        return;
    }
    stream_unwatch_yield(s);
    stream_detach_io(s);
    if (s->pcm) {
        if (stream_opened_just_now(s))
            step = s->opened_attempts;
        stream_abandon_pcm(s->pcm);
        s->pcm = NULL;
    }
    shim_stream_set_output(s, 0);
    s->reopen_wait = 1;
    stream_reset_acquire(s);
    s->acquire_attempts = step;
    shim_log("pcm dead, reopen scheduled\n");
    shim_stream_schedule_acquire(s);
}

static void
reopen_defer(pa_mainloop_api *a, pa_defer_event *e, void *userdata)
{
    pa_stream *s = userdata;
    int due = s->reopen_due;

    a->defer_free(e);
    s->reopen_pending = 0;
    s->reopen_due = 0;
    if (due && s->ref > 1 && s->state == PA_STREAM_READY)
        stream_reopen_pcm(s);
    shim_stream_unref(s);
}

/*
 * The loop was freed before it made the call: the stream is let go of, and
 * if the client has let go of it too, its dead device is closed with it.
 */
static void
reopen_never_ran(void *userdata)
{
    pa_stream *s = userdata;

    s->reopen_pending = 0;
    s->reopen_due = 0;
    shim_stream_unref(s);
}

/*
 * The device is dead, and the loop's next turn takes it away. That call is
 * for the device the stream has now. When this device leaves the stream
 * another way before the call comes, at a hand-over or a disconnect, the
 * call has nothing left to do: it sets no timer for a stream the hand-over
 * left without one, and it does not close a device the stream was given
 * since. A device that dies while a call is on its way is taken by that
 * call; no second one is asked for.
 */
static void
stream_schedule_reopen(pa_stream *s)
{
    if (!s || !s->c || !s->c->api || !s->c->api->defer_new)
        return;
    if (s->state != PA_STREAM_READY)
        return;
    s->reopen_due = 1;
    if (s->reopen_pending)
        return;
    s->reopen_pending = 1;
    s->ref++;
    if (shim_defer_held(s->c->api, reopen_defer, s, reopen_never_ran))
        return;
    /* No memory for the call: the loop finds it due. */
    s->reopen_pending = 0;
    shim_loop_owes(s);
    s->ref--;
}

/*
 * The try a paused stream without a device makes when it is emptied.
 *
 * The stream is filled next, and what the client is told while it fills
 * goes by what the last try found: a card that another program holds is
 * told as 0 for both positions, and a client that is told the count first
 * and 0 later does not take it for a hand-over. So the try is made before
 * the flush returns, and a dead device that is being replaced does not put
 * it off. The close of that device is waited for, for the moment a close
 * takes, because no card is opened while one is on its way; with the close
 * back, the wait for the timer that was to open the card again is over and
 * the try is made here. A close that stays away longer is not waited for:
 * the try is refused as every try is in that time. A timer that is set
 * stands and makes one more try when it comes due; no timer tries the card
 * for a paused stream after that one, and the stream is given the card when
 * it is told to play.
 */
static void
stream_try_at_flush(pa_stream *s)
{
    if (stream_closes_returned(50) && s->reopen_wait) {
        stream_stop_acquire(s);
        s->reopen_wait = 0;
        stream_reset_acquire(s);
    }
    (void)shim_stream_acquire(s);
}

/*
 * A device that has not started is taken as ready once, on the loop's next
 * turn, whether or not it has said so.
 *
 * A device says it is ready through its descriptor, and the loop writes
 * when it does. A device is free to say so only once it runs, and it runs
 * once it has been written to: one that tells of room by a clock it starts
 * with the stream is such a device. Left to its descriptor it stays prepared
 * and nothing sounds. ALSA's own example of a player that polls writes
 * first and polls once the device runs, for this reason.
 *
 * That turn is asked for wherever a stream that plays comes to face a
 * device that has not started: when its output is turned on, and when a
 * recovery has prepared the device under it.
 *
 * What is done is what the I/O path does for a device that is ready: it
 * writes what the library holds, and with nothing to write it finds the
 * stream dry. A device that is ready before it starts is served a turn of
 * the loop earlier than its descriptor would have had it, and otherwise as
 * before. A stream that was flushed, or paused, before that turn is not
 * waiting to hear from the device any more, and is left alone; so is one
 * the client has let go of.
 */
static void
stream_first_write_now(pa_stream *s)
{
    if (s->pcm && s->out_enabled && !s->pcm_started)
        io_cb(s->c->api, NULL, -1, PA_IO_EVENT_OUTPUT, s);
}

static void
first_write_defer(pa_mainloop_api *a, pa_defer_event *e, void *userdata)
{
    pa_stream *s = userdata;

    a->defer_free(e);
    s->first_write_pending = 0;
    if (s->ref > 1)
        stream_first_write_now(s);
    shim_stream_unref(s);
}

/* The loop was freed before it made the write: the stream is let go of. */
static void
first_write_never_ran(void *userdata)
{
    pa_stream *s = userdata;

    s->first_write_pending = 0;
    shim_stream_unref(s);
}

static void
stream_first_write(pa_stream *s)
{
    if (!s->pcm || s->pcm_started || s->first_write_pending)
        return;
    if (!s->c || !s->c->api || !s->c->api->defer_new)
        return;
    s->first_write_pending = 1;
    s->ref++;
    if (shim_defer_held(s->c->api, first_write_defer, s, first_write_never_ran))
        return;
    /* No memory for the call: the loop finds it due. */
    s->first_write_pending = 0;
    s->first_write_due = 1;
    shim_loop_owes(s);
    s->ref--;
}

/*
 * What the loop could not be asked for because there was no memory for the
 * call, or for the timer. It comes here on a turn of its own, for every
 * stream it owes something (shim_loop_owes): neither a device that has not
 * started nor a dead one need say anything through its descriptor, a device
 * that is to be tried again has none, and nobody else comes back to them.
 */
void
shim_stream_owed(pa_stream *s)
{
    s->ref++;
    if (s->reopen_due && !s->reopen_pending) {
        s->reopen_due = 0;
        if (s->state == PA_STREAM_READY)
            stream_reopen_pcm(s);
    } else if (s->first_write_due) {
        s->first_write_due = 0;
        stream_first_write_now(s);
    } else if (s->acquire_due && now_us() >= s->acquire_due) {
        s->acquire_due = 0;
        stream_acquire_again(s);
    }
    if (s->first_write_due || s->acquire_due || (s->reopen_due && !s->reopen_pending))
        shim_loop_owes(s);
    shim_stream_unref(s);
}

/*
 * The stream plays and may have audio for the device: the device is asked
 * to say when it has room, and one that has not started is not waited for.
 *
 * A reason why the device was left with nothing more to play ends here
 * when the feeding begins again in time: the library holds audio for the
 * device, and the device, asked, still plays what it has. Empty after
 * that, it is the library that came late. A device that has run empty by
 * now, or does not say, keeps the reason: the client's write, or the word
 * to play, came too late for it.
 */
static void
stream_output_on(pa_stream *s)
{
    size_t fs = shim_frame_size(&s->ss);

    if (s->unfed && s->pcm && s->rb && fs && ring_readable(s->rb) >= fs &&
        device_avail(s->pcm) >= 0 &&
        snd_pcm_state(s->pcm) == SND_PCM_STATE_RUNNING)
        s->unfed = 0;
    shim_stream_set_output(s, 1);
    stream_first_write(s);
}

void
shim_stream_maybe_yield(pa_stream *s)
{
    if (!s || !s->pcm)
        return;
    if (shim_yield_requested())
        stream_hand_over(s);
    else
        stream_watch_yield(s); /* set already, unless there was no memory */
}

/*
 * While the library holds the card it looks for the hand-over file every
 * 50 ms on its own. The device wakes the loop only while there is something
 * to give it, and the client calls when it has a reason to: with the ring
 * dry, or paused on a device that has stopped, neither comes, and the file
 * would wait for the client's next call with the card still held.
 */
static void
yield_watch(pa_mainloop_api *a, pa_time_event *e, const struct timeval *tv,
            void *userdata)
{
    pa_stream *s = userdata;

    (void)tv;
    s->yield_ev = NULL;
    if (a && a->time_free)
        a->time_free(e);
    shim_stream_maybe_yield(s);
    stream_watch_yield(s);
}

static void
stream_watch_yield(pa_stream *s)
{
    if (s->yield_ev || !s->pcm || !shim_yield_path_set())
        return;
    s->yield_ev = shim_after_ms(s->c->api, 50, yield_watch, s);
}

static void
stream_unwatch_yield(pa_stream *s)
{
    if (s->yield_ev && s->c->api->time_free)
        s->c->api->time_free(s->yield_ev);
    s->yield_ev = NULL;
}

static void
stream_clock_reset(pa_stream *s)
{
    s->clock_frozen_bytes = 0;
    s->clock_last_played_bytes = 0;
    s->clock_running = 0;
}

static void
stream_clock_start(pa_stream *s)
{
    s->clock_running = 1;
}

static void
stream_clock_freeze(pa_stream *s)
{
    if (!s->clock_running)
        return;
    s->clock_frozen_bytes = s->clock_last_played_bytes;
    s->clock_running = 0;
}

static void
stream_clock_hold(pa_stream *s)
{
    int64_t held = s->clock_frozen_bytes ? s->clock_frozen_bytes
                                          : s->clock_last_played_bytes;

    stream_clock_reset(s);
    s->clock_frozen_bytes = held;
    s->clock_last_played_bytes = held;
    s->timing.write_index = held;
    s->timing.read_index = held;
}

/*
 * The device did not say what it holds. 1 when it is not counted and the
 * position it last told stands, 0 when it is taken to hold nothing.
 *
 * A device that has run dry holds nothing. Whether it has is read here,
 * after the question and not before it: a device can read as running until
 * it is asked, as dmix does, and the question that finds it dry says Broken
 * pipe. A device that is gone, or suspended, holds what it held when it
 * last said and has not played it. Of any other nothing is known. Where
 * the count is about to be stopped (must_tell) it is not counted. At a
 * question of the client it is taken to hold nothing: it may be a device
 * that plays and cannot say, and its position would stand for as long as
 * it played.
 */
static int
stream_silent_device_stands(pa_stream *s, int must_tell)
{
    snd_pcm_state_t state;

    if (!s->pcm)
        return must_tell;
    state = snd_pcm_state(s->pcm);
    if (state == SND_PCM_STATE_XRUN)
        return 0;
    return must_tell || state == SND_PCM_STATE_DISCONNECTED ||
           state == SND_PCM_STATE_SUSPENDED;
}

/*
 * What the stream has played: what the client wrote, less what the library
 * still holds and what the device says it still holds. A device that does
 * not say either leaves the position it last told or is taken to hold
 * nothing, by what it is.
 */
static int64_t
stream_sample_played(pa_stream *s, int must_tell)
{
    snd_pcm_sframes_t delay = 0;
    size_t fs, queued;
    int64_t played;

    if (!s->clock_running)
        return s->clock_frozen_bytes;
    fs = shim_frame_size(&s->ss);
    if (!fs || !s->ss.rate)
        return s->clock_last_played_bytes;

    queued = ring_readable(s->rb);
    if (s->pcm && device_delay(s->pcm, &delay) == 0) {
        if (delay > 0)
            queued += (size_t)delay * fs;
    } else if (stream_silent_device_stands(s, must_tell)) {
        return s->clock_last_played_bytes;
    }

    played = s->timing.write_index - (int64_t)queued;
    if (played < 0)
        played = 0;
    if (played < s->clock_last_played_bytes)
        played = s->clock_last_played_bytes;
    s->clock_last_played_bytes = played;
    return played;
}

static int64_t
stream_played_bytes(pa_stream *s)
{
    return stream_sample_played(s, 0);
}

/*
 * The clock is about to be stopped while the stream plays: the device is
 * given up at a hand-over, or the stream is paused. The position is read
 * from the device once more, so that what is held is where the stream
 * stood then and not where the client last asked.
 *
 * A device is read when it can say: it tells what it still holds, or it has
 * run dry and holds nothing. One that does neither, as a device that died
 * and has not been found dead yet, is not read: all it was given would
 * count as played. A stream that does not play has its position already,
 * from the pause or the recovery that stopped it.
 */
static void
stream_clock_last_look(pa_stream *s)
{
    if (!s->clock_running || !s->pcm)
        return;
    stream_sample_played(s, 1);
}

void
shim_stream_update_timing(pa_stream *s)
{
    int64_t played;
    size_t fs = shim_frame_size(&s->ss);

    shim_stream_maybe_yield(s);
    gettimeofday(&s->timing.timestamp, NULL);
    played = stream_played_bytes(s);
    if (fs)
        played -= played % (int64_t)fs;
    if (s->timing.write_index > 0 && played < s->timing.read_index)
        played = s->timing.read_index;
    if (played > s->timing.write_index)
        played = s->timing.write_index;
    if (played < 0)
        played = 0;
    s->timing.read_index = played;
    s->timing.read_index_corrupt = 0;
    s->timing.write_index_corrupt = 0;
    s->timing.playing = !s->paused;
    s->timing.sink_usec = 0;
    s->timing.transport_usec = 0;
    s->timing.configured_sink_usec = s->configured_sink_usec;
}

static void
stream_set_state(pa_stream *s, pa_stream_state_t st)
{
    if (s->state == st)
        return;
    s->state = st;
    if (s->state_cb)
        s->state_cb(s, s->state_cb_userdata);
}

static pa_stream *
stream_alloc(pa_context *c, const pa_sample_spec *ss)
{
    pa_stream *s = calloc(1, sizeof(*s));
    unsigned i;

    if (!s) {
        c->error = PA_ERR_INTERNAL;
        return NULL;
    }
    s->ref = 1;
    s->c = c;
    s->idx = (uint32_t)c->next_idx++;
    s->state = PA_STREAM_UNCONNECTED;
    s->ss = *ss;
    s->paused = 1;
    s->alsa_fmt = client_format(ss->format);
    s->alsa_fs = shim_alsa_frame_size(s->alsa_fmt, ss->channels);
    for (i = 0; i < PA_CHANNELS_MAX; i++)
        s->volume[i] = PA_VOLUME_NORM;
    stream_clock_reset(s);
    adjust_attr(s, NULL);
    if (!s->rb || !shim_context_add_stream(c, s)) {
        ring_free(s->rb);
        free(s);
        c->error = PA_ERR_INTERNAL;
        return NULL;
    }
    c->ref++;
    return s;
}

/* The fastest stream PulseAudio takes since its version 17: 768 kHz and a
 * hundredth. PA_RATE_MAX in the headers here is that of an older one. The
 * lengths in bytes that a client is told have 32 bits. */
#define RATE_MOST (768000U * 101 / 100)

SHIM_EXPORT
pa_stream *
pa_stream_new(pa_context *c, const char *name, const pa_sample_spec *ss,
              const pa_channel_map *map)
{
    int err = PA_OK;

    (void)name;
    (void)map;
    shim_api("pa_stream_new");
    if (!c)
        return NULL;
    if (!ss || !ss->rate || ss->rate > RATE_MOST ||
        !ss->channels || ss->channels > PA_CHANNELS_MAX ||
        (unsigned)ss->format >= PA_SAMPLE_MAX)
        err = PA_ERR_INVALID;
    else if (client_format(ss->format) == SND_PCM_FORMAT_UNKNOWN)
        err = PA_ERR_NOTSUPPORTED;
    if (err != PA_OK) {
        c->error = err;
        shim_log("stream refused: it cannot be carried (rate=%u channels=%u client_fmt=%d)\n",
                 ss ? ss->rate : 0, ss ? (unsigned)ss->channels : 0,
                 ss ? (int)ss->format : PA_SAMPLE_INVALID);
        return NULL;
    }
    return stream_alloc(c, ss);
}

SHIM_EXPORT
pa_stream *
pa_stream_new_with_proplist(pa_context *c, const char *name,
                            const pa_sample_spec *ss, const pa_channel_map *map,
                            pa_proplist *p)
{
    (void)p;
    shim_api("pa_stream_new_with_proplist");
    return pa_stream_new(c, name, ss, map);
}

SHIM_EXPORT
int
pa_stream_connect_playback(pa_stream *s, const char *dev,
                           const pa_buffer_attr *attr, pa_stream_flags_t flags,
                           const pa_cvolume *volume, pa_stream *sync)
{
    int corked = !!(flags & PA_STREAM_START_CORKED);

    shim_api("pa_stream_connect_playback");
    (void)dev;
    (void)volume;
    (void)sync;
    if (shim_forked(s->c->api)) {
        s->c->error = PA_ERR_FORKED;
        return -PA_ERR_FORKED;
    }
    adjust_attr(s, attr);
    s->paused = corked;
    s->want_running = !corked;
    shim_log("connect corked=%d yield=%d tlength=%u minreq=%u rate=%u\n",
             corked, shim_yield_requested(), s->attr.tlength, s->attr.minreq,
             s->ss.rate);
    /*
     * Without a hand-over file named a corked connect does not open. First
     * play uncorks; that open is the first snd_pcm_open. Opening here is
     * what logged EBUSY while Spotify was still corked (BR8MhQz).
     *
     * With a hand-over file named, and not there, the card is tried here,
     * once. Soloist fills a stream before it tells it to play and goes by
     * the positions it is told while it fills it (pa_stream_get_timing_info):
     * whether another program holds the card has to be known before the
     * fill, and only a try of the card says so. A card that is free is
     * kept, open and not started, as a paused stream keeps its device: it
     * is given nothing until the stream is told to play, and it is given
     * up when the file appears. A card that is held, or a device that does
     * not open, leaves the stream without a device as before; nothing is
     * tried again until the stream is told to play.
     */
    if (corked) {
        if (shim_yield_path_set() && !shim_yield_requested() &&
            stream_open_pcm(s) == 0)
            shim_stream_set_output(s, 0);
        stream_set_state(s, PA_STREAM_READY);
        return 0;
    }
    if (stream_yield_holds(s) || stream_open_pcm(s) < 0) {
        s->ref++; /* the client may let go of it when it is told */
        stream_set_state(s, PA_STREAM_READY);
        shim_stream_schedule_acquire(s);
        shim_stream_unref(s);
        return 0;
    }
    stream_set_state(s, PA_STREAM_READY);
    return 0;
}

static void
cork_run(pa_operation *op)
{
    pa_stream *s = op->s;

    shim_log("cork %d pcm=%d\n", (int)op->idx, s->pcm != NULL);
    if (op->idx) {
        /*
         * A pause takes the timer away, and the wait the timer was to end
         * goes with it. After a device died the stream waits for its timer
         * to open the device again, and until that timer nothing else is a
         * try. Paused in that wait, the stream waits for nothing: it is a
         * paused stream without a device, and the word to play is its try,
         * as after any pause; so is the flush before the next fill when a
         * hand-over file is named. Left waiting with no timer to end the
         * wait, it refused both.
         */
        stream_stop_acquire(s);
        s->reopen_wait = 0;
        stream_reset_acquire(s);
        s->want_running = 0;
        /*
         * The position a paused stream is told is where it stood when it
         * was paused. A stream that is paused already, or has no device,
         * is not read.
         */
        stream_clock_last_look(s);
        stream_clock_freeze(s);
        stream_cancel_underflow(s);
        s->paused = 1;
        if (!shim_yield_requested() && s->pcm)
            shim_stream_set_output(s, 1);
        else
            shim_stream_maybe_yield(s);
    } else {
        /*
         * Told to play. Without a device this is the try that opens it
         * only when no timer is set for that: a pause takes the timer
         * away, so the resume after it opens at once. A stream that waits
         * to play already has its timer, which does the trying, and a
         * client that tells it to play again, as Soloist does at the start
         * and at the end of a track, leaves the wait as it is set.
         */
        s->want_running = 1;
        if (s->pcm) {
            stream_clock_start(s);
            s->paused = 0;
            stream_output_on(s);
        } else if (!stream_has_a_try(s)) {
            if (shim_stream_acquire(s) == 0) {
                s->paused = 0;
                stream_clock_start(s);
                stream_output_on(s);
            } else {
                shim_stream_schedule_acquire(s);
            }
        }
    }
    if (op->cb)
        ((pa_stream_success_cb_t)op->cb)(s, 1, op->userdata);
    shim_op_done(op);
}

SHIM_EXPORT
pa_operation *
pa_stream_cork(pa_stream *s, int b, pa_stream_success_cb_t cb, void *userdata)
{
    pa_operation *op = shim_op_new(s->c, cork_run);

    shim_api("pa_stream_cork");
    if (!op)
        return NULL;
    op->s = s;
    op->idx = (uint32_t)b;
    op->cb = (void *)cb;
    op->userdata = userdata;
    return shim_op_launch(op);
}

static void
flush_run(pa_operation *op)
{
    pa_stream *s = op->s;
    snd_pcm_sframes_t av = 0;
    int dead = 0, failed;

    if (s->rb)
        ring_drop(s->rb, ring_readable(s->rb));
    s->timing.write_index = 0;
    s->timing.read_index = 0;
    stream_clock_reset(s);
    stream_cancel_underflow(s);
    s->underflow_sent = 0;
    /*
     * Ring only. snd_pcm_drop/prepare on a "healthy" Motivo MultiRoom
     * handle still kills volumioOutput on a second seek. Committed
     * ALSA audio plays out to the buffer bound.
     */
    /*
     * A device is dead that answers with an error, that a prepare once
     * left dead on this stream, or that the I/O path found dead and whose
     * call to take it away is still on its way.
     *
     * The second of these has not failed: it is replaced because of what a
     * prepare once did, and however lately it was opened it has not died at
     * once. The wait for its replacement is the first of the row.
     */
    if (s->pcm) {
        av = device_avail(s->pcm);
        failed = s->reopen_due || (av < 0 && av != -EAGAIN && av != -EBADFD);
        dead = failed || s->drop_unsafe;
        if (dead && !failed)
            s->opened_attempts = 0;
    }
    shim_log("flush ring pcm=%d drop_unsafe=%d avail=%ld\n",
             s->pcm != NULL, s->drop_unsafe, (long)av);
    if (s->want_running) {
        /*
         * A stream that plays: the loop's next turn takes a dead device
         * away, and the stream's timer does the trying.
         */
        if (dead)
            stream_schedule_reopen(s);
    } else {
        /*
         * A paused stream that is flushed is filled again next: it is how
         * a client starts the next track on a stream it keeps. A dead
         * device is taken away here and not on the loop's next turn; a
         * call for it that is on its way has nothing left to do. Without
         * a device the card is tried here, once, as at the corked connect
         * and for the same reason: what the client is told while it fills
         * the stream goes by whether another program holds the card, and
         * the last try can be as old as the stream. It is tried when a
         * hand-over file is named, which is when the telling goes by it,
         * and when a dead device is being replaced. A card that is free
         * is kept, open and not started, until the stream is told to
         * play. While the hand-over file is there nothing is tried, and
         * a stream that is no longer connected is given no card and
         * waits for none.
         */
        if (dead) {
            s->reopen_due = 0;
            stream_reopen_pcm(s);
        }
        if (s->state == PA_STREAM_READY && !s->pcm &&
            !shim_yield_requested() &&
            (s->reopen_wait || shim_yield_path_set()))
            stream_try_at_flush(s);
    }
    shim_stream_set_output(s, 0);
    /* The device is given nothing more: for a paused stream until it is
     * told to play, for one that plays until the client writes. */
    s->unfed = s->paused ? UNFED_PAUSED : UNFED_CLIENT;
    if (op->cb)
        ((pa_stream_success_cb_t)op->cb)(s, 1, op->userdata);
    shim_op_done(op);
}

SHIM_EXPORT
pa_operation *
pa_stream_flush(pa_stream *s, pa_stream_success_cb_t cb, void *userdata)
{
    pa_operation *op = shim_op_new(s->c, flush_run);

    shim_api("pa_stream_flush");
    if (!op)
        return NULL;
    op->s = s;
    op->cb = (void *)cb;
    op->userdata = userdata;
    return shim_op_launch(op);
}

SHIM_EXPORT
int
pa_stream_disconnect(pa_stream *s)
{
    shim_api("pa_stream_disconnect");
    if (s->state != PA_STREAM_READY)
        return PA_ERR_BADSTATE;
    shim_log("stream disconnect\n");
    stream_stop_acquire(s);
    stream_cancel_underflow(s);
    stream_leave_opening(s);
    stream_release(s, 0);
    stream_set_state(s, PA_STREAM_TERMINATED);
    return 0;
}

SHIM_EXPORT
uint32_t
pa_stream_get_index(pa_stream *s)
{
    shim_api_hot("pa_stream_get_index");
    return s->idx;
}

SHIM_EXPORT
pa_stream_state_t
pa_stream_get_state(pa_stream *s)
{
    shim_api_hot("pa_stream_get_state");
    return s->state;
}

SHIM_EXPORT
const pa_timing_info *
pa_stream_get_timing_info(pa_stream *s)
{
    shim_api_hot("pa_stream_get_timing_info");
    shim_stream_update_timing(s);
    /*
     * While the card is another's and a connected stream has no device,
     * corked or told to play, the client is told 0 for the write position
     * and 0 for the read position. Soloist fills a stream before it tells
     * it to play. Told the count of what it has written while no device
     * plays it, Soloist stays at "buffering"; told 0 for both from the
     * fill on, it reports "playing". Told the count while it fills the
     * stream and 0 only once it has told it to play, it stays at
     * "buffering" as well. A player that gives the card back when Soloist
     * reports "playing", as the Volumio plugin does, depends on that
     * report.
     *
     * The card is another's while the hand-over file is there. With a
     * hand-over file named it is another's also while the last try of the
     * card found it held by another program: the player that owns the file
     * need not have written it, as after its own start while another
     * source plays. The corked connect is such a try, and so is the flush
     * of a paused stream, so this is known before each fill. With no
     * hand-over file named nobody has said that
     * the card comes back, and a held card is told with the count.
     *
     * Nothing else is changed: the count itself stands, what was written is
     * kept, and the playing field is as it is. With the card the stream's
     * to take, or the device open, the client is told the positions as
     * they are counted.
     */
    if (s->state == PA_STREAM_READY && !s->pcm &&
        (shim_yield_requested() || (shim_yield_path_set() && s->card_busy))) {
        s->timing_held = s->timing;
        s->timing_held.write_index = 0;
        s->timing_held.read_index = 0;
        return &s->timing_held;
    }
    return &s->timing;
}

static void
update_timing_run(pa_operation *op)
{
    shim_stream_update_timing(op->s);
    if (op->cb)
        ((pa_stream_success_cb_t)op->cb)(op->s, 1, op->userdata);
    shim_op_done(op);
}

SHIM_EXPORT
pa_operation *
pa_stream_update_timing_info(pa_stream *s, pa_stream_success_cb_t cb,
                             void *userdata)
{
    pa_operation *op = shim_op_new(s->c, update_timing_run);

    shim_api_hot("pa_stream_update_timing_info");
    if (!op)
        return NULL;
    op->s = s;
    op->cb = (void *)cb;
    op->userdata = userdata;
    return shim_op_launch(op);
}

SHIM_EXPORT
int
pa_stream_is_corked(pa_stream *s)
{
    shim_api_hot("pa_stream_is_corked");
    return s->paused;
}

SHIM_EXPORT
void
pa_stream_set_state_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *u)
{
    shim_api("pa_stream_set_state_callback");
    s->state_cb = cb;
    s->state_cb_userdata = u;
}

SHIM_EXPORT
void
pa_stream_set_started_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *u)
{
    shim_api("pa_stream_set_started_callback");
    s->started_cb = cb;
    s->started_cb_userdata = u;
}

SHIM_EXPORT
void
pa_stream_set_underflow_callback(pa_stream *s, pa_stream_notify_cb_t cb, void *u)
{
    shim_api("pa_stream_set_underflow_callback");
    s->underflow_cb = cb;
    s->underflow_cb_userdata = u;
}

static size_t
stream_writable_bytes(pa_stream *s)
{
    size_t room_ring, fs;
    int64_t fill, room;

    if (!s || !s->rb)
        return 0;
    room_ring = ring_writable(s->rb);
    fs = shim_frame_size(&s->ss);
    fill = (int64_t)ring_readable(s->rb);
    room = (int64_t)s->attr.tlength - fill;
    if (room < 0)
        room = 0;
    if ((size_t)room < room_ring)
        room_ring = (size_t)room;
    if (fs)
        room_ring -= room_ring % fs;
    return room_ring;
}

SHIM_EXPORT
size_t
pa_stream_writable_size(pa_stream *s)
{
    shim_api_hot("pa_stream_writable_size");
    return stream_writable_bytes(s);
}

/*
 * A client may write more than it was told there is room for, and a server
 * keeps it. The ring is made longer for that, twice as long at the least and
 * no longer than a server's. What does not fit then is not taken: the whole
 * frames that fit are, and no others are counted.
 */
static size_t
stream_take_write(pa_stream *s, const void *data, size_t nbytes)
{
    const size_t fs = shim_frame_size(&s->ss), capacity = ring_capacity(s->rb);
    size_t most = s->attr.maxlength, wanted = ring_readable(s->rb) + nbytes, room;

    if (most > SHIM_MAXLENGTH)
        most = SHIM_MAXLENGTH;
    if (wanted > capacity) {
        if (wanted < 2 * capacity)
            wanted = 2 * capacity;
        ring_grow(s->rb, wanted < most ? wanted : most);
    }
    room = ring_writable(s->rb);
    return ring_write(s->rb, data, nbytes <= room ? nbytes : room - room % fs);
}

SHIM_EXPORT
int
pa_stream_write(pa_stream *s, const void *data, size_t nbytes,
                pa_free_cb_t free_cb, int64_t offset, pa_seek_mode_t seek)
{
    size_t n;
    int err = PA_OK;

    shim_api_hot("pa_stream_write");
    /* Refused as a PulseAudio library refuses it. A part of a frame would
     * leave every frame after it out of step. */
    if (s->state != PA_STREAM_READY)
        err = PA_ERR_BADSTATE;
    else if (!s->rb || !data || nbytes % shim_frame_size(&s->ss))
        err = PA_ERR_INVALID;
    if (err != PA_OK) {
        static int refused;

        if (refused < 8) {
            refused++;
            shim_log("write %zu refused: %s\n", nbytes,
                     err == PA_ERR_INVALID ? "not whole frames" : "the stream is not connected");
        }
        s->c->error = err;
        return -err;
    }
    if (offset != 0 || seek != PA_SEEK_RELATIVE) {
        static int seeks;

        if (seeks < 8) {
            seeks++;
            shim_log("write %zu asks for another place (offset=%lld seek=%d), appended\n",
                     nbytes, (long long)offset, (int)seek);
        }
    }
    n = stream_take_write(s, data, nbytes);
    s->timing.write_index += (int64_t)n;
    {
        static int writes, shorts;

        if (n != nbytes && shorts < 8) {
            shim_log("write %zu -> %zu queued=%zu paused=%d pcm=%d\n", nbytes, n,
                     ring_readable(s->rb), s->paused, s->pcm != NULL);
            shorts++;
        } else if (writes < 8) {
            shim_log("write %zu -> %zu queued=%zu paused=%d pcm=%d\n", nbytes, n,
                     ring_readable(s->rb), s->paused, s->pcm != NULL);
            writes++;
        }
    }
    shim_stream_maybe_yield(s);
    if (n > 0) {
        stream_cancel_underflow(s);
        s->underflow_sent = 0;
        /*
         * Without a device, a write is the try that opens it only when no
         * timer is set for that. While a timer waits it does the trying: a
         * write is kept, opens nothing and leaves the wait as it is set.
         */
        if (s->pcm && !s->paused)
            stream_output_on(s);
        else if (!s->pcm && s->want_running && !stream_has_a_try(s)) {
            if (shim_stream_acquire(s) == 0) {
                s->paused = 0;
                stream_output_on(s);
            } else {
                shim_stream_schedule_acquire(s);
            }
        }
    }
    if (free_cb)
        free_cb((void *)data);
    return 0;
}

void
shim_stream_unref(pa_stream *s)
{
    if (s->pcm && s->ref == 1)
        stream_release(s, 0);
    if (--s->ref > 0)
        return;
    stream_leave_opening(s);
    stream_stop_acquire(s);
    shim_loop_owes_not(s);
    stream_unwatch_yield(s);
    stream_cancel_underflow(s);
    shim_context_remove_stream(s->c, s);
    shim_context_unref(s->c);
    ring_free(s->rb);
    free(s->io_buf);
    free(s);
}

SHIM_EXPORT
void
pa_stream_unref(pa_stream *s)
{
    if (!s)
        return;
    shim_api_hot("pa_stream_unref");
    shim_stream_unref(s);
}
