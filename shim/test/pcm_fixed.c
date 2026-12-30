/*
 * A playback device for the tests, with no sound card behind it: an ALSA
 * external plugin held at one rate and one period. What it is given is
 * taken at once, as ALSA's null device does. dmix holds its clients to its
 * slave's rate and period in the same way, so behind plug this device gives
 * a client of another rate what dmix gives it: a period that is not a whole
 * number of frames.
 *
 *   pcm_type.shim_fixed { lib "/path/to/this/module.so" }
 *   pcm.held48 { type shim_fixed  rate 48000  period 1024  periods 8 }
 *
 * rate     the one rate, in Hz
 * period   the one period, in frames
 * periods  the largest buffer, in periods; the smallest is two
 * close_waits_for
 *          a path; the close of the device does not return for as long
 *          as a file of that name is there
 * quiet_until_started
 *          1: the device's descriptor is ready only while the device runs.
 *          Before it has been started it does not say that there is room,
 *          as a device does that tells of room by a clock it starts with
 *          the stream
 * busy_while
 *          a path; the device is not opened for as long as a file of that
 *          name is there: the open finds it busy, as the open of a card
 *          does that another program holds
 * hangs_up_when
 *          a path; once a file of that name is there the device's
 *          descriptor is hung up, for good: it reports an error whatever
 *          is polled for, as the descriptor of a device does whose far end
 *          has gone. The device itself goes on as before, and its prepare
 *          succeeds
 * prepares_counted_in
 *          a path; one byte is added to the file of that name each time
 *          the device is prepared
 *
 * Two channels of S16.
 */
#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

struct fixed {
    snd_pcm_ioplug_t io;
    snd_pcm_uframes_t taken;
    char *close_waits_for;
    char *hangs_up_when;
    char *prepares_counted_in;
    int far_end;
    int quiet;
};

/*
 * The descriptor of a device that can hang up is one end of a pipe, and the
 * device holds the other. The byte in the pipe keeps the descriptor ready;
 * with the far end closed it is hung up, and nothing brings it back.
 */
static void
fixed_far_end(struct fixed *f)
{
    if (f->far_end < 0 || access(f->hangs_up_when, F_OK) != 0)
        return;
    close(f->far_end);
    f->far_end = -1;
}

/* The descriptor of a quiet device is ready from its start to its stop. */
static void
fixed_ready(struct fixed *f, int ready)
{
    eventfd_t count;

    if (!f->quiet)
        return;
    if (ready)
        (void)!eventfd_write(f->io.poll_fd, 1);
    else
        (void)!eventfd_read(f->io.poll_fd, &count);
}

static int
fixed_start(snd_pcm_ioplug_t *io)
{
    fixed_ready(io->private_data, 1);
    return 0;
}

static int
fixed_stop(snd_pcm_ioplug_t *io)
{
    fixed_ready(io->private_data, 0);
    return 0;
}

static int
fixed_poll_revents(snd_pcm_ioplug_t *io, struct pollfd *pfd, unsigned int nfds,
                   unsigned short *revents)
{
    struct fixed *f = io->private_data;

    if (nfds != 1)
        return -EINVAL;
    *revents = pfd[0].revents;
    if (f->quiet)
        *revents = (pfd[0].revents & POLLIN) ? POLLOUT : 0;
    if (f->hangs_up_when)
    {
        *revents = (unsigned short)(((pfd[0].revents & POLLIN) ? POLLOUT : 0) |
                                    (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)));
        fixed_far_end(f);
    }
    return 0;
}

static snd_pcm_sframes_t
fixed_pointer(snd_pcm_ioplug_t *io)
{
    struct fixed *f = io->private_data;

    return (snd_pcm_sframes_t)(f->taken % io->buffer_size);
}

static snd_pcm_sframes_t
fixed_transfer(snd_pcm_ioplug_t *io, const snd_pcm_channel_area_t *areas,
               snd_pcm_uframes_t offset, snd_pcm_uframes_t size)
{
    struct fixed *f = io->private_data;

    /* The pointer is told modulo the buffer, so a whole buffer taken in
     * one piece would read as nothing taken. */
    if (size >= io->buffer_size)
        size = io->buffer_size - 1;
    f->taken += size;
    return (snd_pcm_sframes_t)size;
}

static int
fixed_prepare(snd_pcm_ioplug_t *io)
{
    struct fixed *f = io->private_data;
    int fd;

    if (f->prepares_counted_in &&
        (fd = open(f->prepares_counted_in, O_WRONLY | O_APPEND | O_CLOEXEC)) >= 0)
    {
        (void)!write(fd, "p", 1);
        close(fd);
    }
    f->taken = 0;
    fixed_ready(f, 0);
    return 0;
}

static void
fixed_free(struct fixed *f)
{
    if (f->far_end >= 0)
        close(f->far_end);
    free(f->close_waits_for);
    free(f->hangs_up_when);
    free(f->prepares_counted_in);
    free(f);
}

static int
fixed_close(snd_pcm_ioplug_t *io)
{
    struct fixed *f = io->private_data;
    const struct timespec step = {0, 10 * 1000 * 1000};

    while (f->close_waits_for && access(f->close_waits_for, F_OK) == 0)
        nanosleep(&step, NULL);
    if (io->poll_fd >= 0)
        close(io->poll_fd);
    fixed_free(f);
    return 0;
}

static const snd_pcm_ioplug_callback_t fixed_callback = {
    .start = fixed_start,
    .stop = fixed_stop,
    .pointer = fixed_pointer,
    .transfer = fixed_transfer,
    .prepare = fixed_prepare,
    .close = fixed_close,
    .poll_revents = fixed_poll_revents,
};

static int
fixed_constrain(struct fixed *f, unsigned int rate, unsigned int period,
                unsigned int periods)
{
    static const unsigned int access[] = {SND_PCM_ACCESS_MMAP_INTERLEAVED,
                                          SND_PCM_ACCESS_RW_INTERLEAVED};
    static const unsigned int format[] = {SND_PCM_FORMAT_S16};
    const unsigned int bytes = period * 4;
    int err;

    err = snd_pcm_ioplug_set_param_list(&f->io, SND_PCM_IOPLUG_HW_ACCESS, 2, access);
    if (err < 0)
        return err;
    err = snd_pcm_ioplug_set_param_list(&f->io, SND_PCM_IOPLUG_HW_FORMAT, 1, format);
    if (err < 0)
        return err;
    err = snd_pcm_ioplug_set_param_minmax(&f->io, SND_PCM_IOPLUG_HW_CHANNELS, 2, 2);
    if (err < 0)
        return err;
    err = snd_pcm_ioplug_set_param_minmax(&f->io, SND_PCM_IOPLUG_HW_RATE, rate, rate);
    if (err < 0)
        return err;
    err = snd_pcm_ioplug_set_param_minmax(&f->io, SND_PCM_IOPLUG_HW_PERIOD_BYTES, bytes, bytes);
    if (err < 0)
        return err;
    return snd_pcm_ioplug_set_param_minmax(&f->io, SND_PCM_IOPLUG_HW_PERIODS, 2, periods);
}

SND_PCM_PLUGIN_DEFINE_FUNC(shim_fixed)
{
    snd_config_iterator_t i, next;
    long rate = 48000, period = 1024, periods = 8, quiet = 0;
    const char *close_waits_for = NULL, *busy_while = NULL;
    const char *hangs_up_when = NULL, *prepares_counted_in = NULL;
    struct fixed *f;
    int ends[2];
    int err;

    snd_config_for_each(i, next, conf)
    {
        snd_config_t *n = snd_config_iterator_entry(i);
        const char *id;

        if (snd_config_get_id(n, &id) < 0)
            continue;
        if (!strcmp(id, "comment") || !strcmp(id, "type") || !strcmp(id, "hint"))
            continue;
        if (!strcmp(id, "rate") && snd_config_get_integer(n, &rate) == 0)
            continue;
        if (!strcmp(id, "period") && snd_config_get_integer(n, &period) == 0)
            continue;
        if (!strcmp(id, "periods") && snd_config_get_integer(n, &periods) == 0)
            continue;
        if (!strcmp(id, "close_waits_for") && snd_config_get_string(n, &close_waits_for) == 0)
            continue;
        if (!strcmp(id, "quiet_until_started") && snd_config_get_integer(n, &quiet) == 0)
            continue;
        if (!strcmp(id, "busy_while") && snd_config_get_string(n, &busy_while) == 0)
            continue;
        if (!strcmp(id, "hangs_up_when") && snd_config_get_string(n, &hangs_up_when) == 0)
            continue;
        if (!strcmp(id, "prepares_counted_in") && snd_config_get_string(n, &prepares_counted_in) == 0)
            continue;
        SNDERR("shim_fixed: unknown or malformed field %s", id);
        return -EINVAL;
    }
    if (stream != SND_PCM_STREAM_PLAYBACK)
        return -EINVAL;
    if (rate < 1 || rate > 768000 || period < 1 || period > 65536 || periods < 2 || periods > 64)
        return -EINVAL;
    if (quiet && hangs_up_when)
        return -EINVAL;
    if (busy_while && access(busy_while, F_OK) == 0)
        return -EBUSY;

    f = calloc(1, sizeof(*f));
    if (!f)
        return -ENOMEM;
    f->far_end = -1;
    if ((close_waits_for && !(f->close_waits_for = strdup(close_waits_for))) ||
        (hangs_up_when && !(f->hangs_up_when = strdup(hangs_up_when))) ||
        (prepares_counted_in && !(f->prepares_counted_in = strdup(prepares_counted_in))))
    {
        fixed_free(f);
        return -ENOMEM;
    }
    f->io.version = SND_PCM_IOPLUG_VERSION;
    f->io.name = "Test device held at one rate and one period";
    f->io.callback = &fixed_callback;
    f->io.private_data = f;
    f->quiet = quiet != 0;
    /* Always ready to be written to, unless it is quiet until started. */
    if (f->quiet)
        f->io.poll_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    else if (f->hangs_up_when)
    {
        f->io.poll_fd = -1;
        if (pipe(ends) == 0)
        {
            fcntl(ends[0], F_SETFD, FD_CLOEXEC);
            fcntl(ends[1], F_SETFD, FD_CLOEXEC);
            f->io.poll_fd = ends[0];
            f->far_end = ends[1];
            (void)!write(f->far_end, "r", 1);
        }
    }
    else
        f->io.poll_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    f->io.poll_events = (f->quiet || f->hangs_up_when) ? POLLIN : POLLOUT;
    if (f->io.poll_fd < 0)
    {
        err = -errno;
        fixed_free(f);
        return err;
    }
    err = snd_pcm_ioplug_create(&f->io, name, stream, mode);
    if (err < 0)
    {
        close(f->io.poll_fd);
        fixed_free(f);
        return err;
    }
    err = fixed_constrain(f, (unsigned int)rate, (unsigned int)period, (unsigned int)periods);
    if (err < 0)
    {
        snd_pcm_ioplug_delete(&f->io);
        return err;
    }
    *pcmp = f->io.pcm;
    return 0;
}

SND_PCM_PLUGIN_SYMBOL(shim_fixed);
