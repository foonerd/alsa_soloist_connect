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
 * hang_up_refused
 *          1: once its descriptor is hung up the device does not say what it
 *          reports, and answers that question with an error, as the plug-in
 *          of a sound service does whose service has gone
 * prepares_counted_in
 *          a path; one byte is added to the file of that name each time
 *          the device is prepared
 * descriptors
 *          2: the device has two descriptors where it has one otherwise.
 *          The first is the one it has otherwise, polled for room to write.
 *          The second tells nothing of room and is polled for input that
 *          never comes; with hangs_up_when it is the second that hangs up,
 *          and the first goes on. The device says what its descriptors
 *          report only when it is asked as ALSA has a caller ask: with
 *          both, in its order, each with what the device asked it to be
 *          polled for. Asked any other way it refuses and says nothing
 * refusals_counted_in
 *          a path; one byte is added to the file of that name each time
 *          the device refuses to say what its descriptors report
 * open_waits_for
 *          a path; the open of the device does not return for as long as a
 *          file of that name is there, as that of a device does that waits
 *          for a far end to answer
 * lives_noted_in
 *          a path; an "o" is added to the file of that name when an open of
 *          the device begins, and an "x" when the device has been closed
 * clocked  1: the device plays what it is given at its rate, tells of room
 *          once in a period, and stops when it has played all of it. It
 *          cannot be made to hang up. 2: it is done with it in half the
 *          time, as a plug-in is that hands the audio on to a program with
 *          a buffer of its own
 * write_fails_while
 *          a path; for as long as a file of that name is there the device
 *          takes nothing and answers a write with an error. Its prepare
 *          succeeds
 * stops_at_start_while
 *          a path; for as long as a file of that name is there a clocked
 *          device takes what it is given and stops as soon as it is started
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
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

struct fixed {
    snd_pcm_ioplug_t io;
    snd_pcm_uframes_t taken;
    char *close_waits_for;
    char *hangs_up_when;
    char *prepares_counted_in;
    char *refusals_counted_in;
    char *lives_noted_in;
    char *write_fails_while;
    char *stops_at_start_while;
    struct timespec started;
    int clocked;
    int far_end;
    int second;
    int quiet;
    int hang_up_refused;
};

/* What the device asks its two descriptors to be polled for. */
#define FIXED_FIRST_ASKS (POLLOUT | POLLERR | POLLNVAL)
#define FIXED_SECOND_ASKS (POLLIN | POLLERR | POLLNVAL)

static void
fixed_noted(const char *path, const char *mark)
{
    int fd;

    if (path && (fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC)) >= 0)
    {
        (void)!write(fd, mark, 1);
        close(fd);
    }
}

static void
fixed_counted(const char *path)
{
    fixed_noted(path, "c");
}

/* Waits for as long as a file of that name is there. */
static void
fixed_waits_for(const char *path)
{
    const struct timespec step = {0, 10 * 1000 * 1000};

    while (path && access(path, F_OK) == 0)
        nanosleep(&step, NULL);
}

/*
 * The descriptor of a device that can hang up is one end of a pipe, and the
 * device holds the other. The byte in the pipe keeps the descriptor ready;
 * with the far end closed it is hung up, and nothing brings it back. The
 * second descriptor of a device that has two is such a pipe with no byte in
 * it: never ready, and hung up once its far end is closed.
 */
static void
fixed_far_end(struct fixed *f)
{
    if (f->far_end < 0 || !f->hangs_up_when || access(f->hangs_up_when, F_OK) != 0)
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
    struct fixed *f = io->private_data;

    clock_gettime(CLOCK_MONOTONIC, &f->started);
    fixed_ready(f, 1);
    return 0;
}

/* The frames a clocked device has played since it was started. */
static snd_pcm_uframes_t
fixed_played(const struct fixed *f)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (snd_pcm_uframes_t)(((int64_t)(now.tv_sec - f->started.tv_sec) * 1000000000 +
                                (now.tv_nsec - f->started.tv_nsec)) *
                               f->io.rate * f->clocked / 1000000000);
}

static int
fixed_stop(snd_pcm_ioplug_t *io)
{
    fixed_ready(io->private_data, 0);
    return 0;
}

static int
fixed_two_count(snd_pcm_ioplug_t *io)
{
    (void)io;
    return 2;
}

static int
fixed_two_descriptors(snd_pcm_ioplug_t *io, struct pollfd *pfd, unsigned int space)
{
    struct fixed *f = io->private_data;

    if (space < 2)
        return -EINVAL;
    pfd[0].fd = io->poll_fd;
    pfd[0].events = FIXED_FIRST_ASKS;
    pfd[0].revents = 0;
    pfd[1].fd = f->second;
    pfd[1].events = FIXED_SECOND_ASKS;
    pfd[1].revents = 0;
    return 2;
}

/*
 * Both descriptors, in the device's order, each with what the device asked
 * for it: anything else is refused. Room is told by the first alone, and
 * only as room to write; an error is told from either.
 */
static int
fixed_two_revents(snd_pcm_ioplug_t *io, struct pollfd *pfd, unsigned int nfds,
                  unsigned short *revents)
{
    struct fixed *f = io->private_data;

    if (nfds != 2 || pfd[0].fd != io->poll_fd || pfd[0].events != FIXED_FIRST_ASKS ||
        pfd[1].fd != f->second || pfd[1].events != FIXED_SECOND_ASKS)
    {
        fixed_counted(f->refusals_counted_in);
        return -EINVAL;
    }
    *revents = (unsigned short)((pfd[0].revents & POLLOUT) |
                                ((pfd[0].revents | pfd[1].revents) &
                                 (POLLERR | POLLHUP | POLLNVAL)));
    fixed_far_end(f);
    return 0;
}

static int
fixed_poll_revents(snd_pcm_ioplug_t *io, struct pollfd *pfd, unsigned int nfds,
                   unsigned short *revents)
{
    struct fixed *f = io->private_data;

    if (nfds != 1)
        return -EINVAL;
    if (f->hang_up_refused && (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
        return -EIO;
    *revents = pfd[0].revents;
    if (f->clocked)
    {
        uint64_t ticks;

        *revents = (pfd[0].revents & POLLIN) ? POLLOUT : 0;
        (void)!read(io->poll_fd, &ticks, sizeof(ticks));
    }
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
    snd_pcm_uframes_t played;

    if (!f->clocked)
        return (snd_pcm_sframes_t)(f->taken % io->buffer_size);
    if (io->state != SND_PCM_STATE_RUNNING)
        return 0;
    played = fixed_played(f);
    if (played >= f->taken || (f->stops_at_start_while && access(f->stops_at_start_while, F_OK) == 0))
        return -EPIPE;
    return (snd_pcm_sframes_t)(played % io->buffer_size);
}

static snd_pcm_sframes_t
fixed_transfer(snd_pcm_ioplug_t *io, const snd_pcm_channel_area_t *areas,
               snd_pcm_uframes_t offset, snd_pcm_uframes_t size)
{
    struct fixed *f = io->private_data;

    if (f->write_fails_while && access(f->write_fails_while, F_OK) == 0)
        return -EIO;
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

    fixed_counted(f->prepares_counted_in);
    f->taken = 0;
    fixed_ready(f, 0);
    return 0;
}

static void
fixed_free(struct fixed *f)
{
    if (f->far_end >= 0)
        close(f->far_end);
    if (f->second >= 0)
        close(f->second);
    free(f->close_waits_for);
    free(f->hangs_up_when);
    free(f->prepares_counted_in);
    free(f->refusals_counted_in);
    free(f->lives_noted_in);
    free(f->write_fails_while);
    free(f->stops_at_start_while);
    free(f);
}

static int
fixed_close(snd_pcm_ioplug_t *io)
{
    struct fixed *f = io->private_data;

    fixed_waits_for(f->close_waits_for);
    if (io->poll_fd >= 0)
        close(io->poll_fd);
    fixed_noted(f->lives_noted_in, "x");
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

static const snd_pcm_ioplug_callback_t fixed_two_callback = {
    .start = fixed_start,
    .stop = fixed_stop,
    .pointer = fixed_pointer,
    .transfer = fixed_transfer,
    .prepare = fixed_prepare,
    .close = fixed_close,
    .poll_descriptors_count = fixed_two_count,
    .poll_descriptors = fixed_two_descriptors,
    .poll_revents = fixed_two_revents,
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
    long rate = 48000, period = 1024, periods = 8, quiet = 0, descriptors = 1, hang_up_refused = 0;
    long clocked = 0;
    const char *close_waits_for = NULL, *busy_while = NULL;
    const char *hangs_up_when = NULL, *prepares_counted_in = NULL;
    const char *refusals_counted_in = NULL;
    const char *open_waits_for = NULL, *lives_noted_in = NULL;
    const char *write_fails_while = NULL, *stops_at_start_while = NULL;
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
        if (!strcmp(id, "hang_up_refused") && snd_config_get_integer(n, &hang_up_refused) == 0)
            continue;
        if (!strcmp(id, "prepares_counted_in") && snd_config_get_string(n, &prepares_counted_in) == 0)
            continue;
        if (!strcmp(id, "descriptors") && snd_config_get_integer(n, &descriptors) == 0)
            continue;
        if (!strcmp(id, "refusals_counted_in") && snd_config_get_string(n, &refusals_counted_in) == 0)
            continue;
        if (!strcmp(id, "open_waits_for") && snd_config_get_string(n, &open_waits_for) == 0)
            continue;
        if (!strcmp(id, "lives_noted_in") && snd_config_get_string(n, &lives_noted_in) == 0)
            continue;
        if (!strcmp(id, "clocked") && snd_config_get_integer(n, &clocked) == 0)
            continue;
        if (!strcmp(id, "write_fails_while") && snd_config_get_string(n, &write_fails_while) == 0)
            continue;
        if (!strcmp(id, "stops_at_start_while") && snd_config_get_string(n, &stops_at_start_while) == 0)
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
    if (clocked < 0 || clocked > 2)
        return -EINVAL;
    if (clocked && (quiet || hangs_up_when || descriptors != 1))
        return -EINVAL;
    if (descriptors < 1 || descriptors > 2 || (descriptors == 2 && quiet))
        return -EINVAL;
    fixed_noted(lives_noted_in, "o");
    fixed_waits_for(open_waits_for);
    if (busy_while && access(busy_while, F_OK) == 0)
        return -EBUSY;

    f = calloc(1, sizeof(*f));
    if (!f)
        return -ENOMEM;
    f->far_end = -1;
    f->second = -1;
    if ((close_waits_for && !(f->close_waits_for = strdup(close_waits_for))) ||
        (hangs_up_when && !(f->hangs_up_when = strdup(hangs_up_when))) ||
        (prepares_counted_in && !(f->prepares_counted_in = strdup(prepares_counted_in))) ||
        (refusals_counted_in && !(f->refusals_counted_in = strdup(refusals_counted_in))) ||
        (lives_noted_in && !(f->lives_noted_in = strdup(lives_noted_in))) ||
        (write_fails_while && !(f->write_fails_while = strdup(write_fails_while))) ||
        (stops_at_start_while && !(f->stops_at_start_while = strdup(stops_at_start_while))))
    {
        fixed_free(f);
        return -ENOMEM;
    }
    f->io.version = SND_PCM_IOPLUG_VERSION;
    f->io.name = "Test device held at one rate and one period";
    f->io.callback = descriptors == 2 ? &fixed_two_callback : &fixed_callback;
    f->io.private_data = f;
    f->quiet = quiet != 0;
    f->hang_up_refused = hang_up_refused != 0;
    f->clocked = (int)clocked;
    /* Always ready to be written to, unless it is quiet until started. */
    if (f->quiet)
        f->io.poll_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    else if (f->clocked)
    {
        const long ns = (long)((int64_t)period * 1000000000 / rate / clocked);
        const struct itimerspec tick = {{ns / 1000000000, ns % 1000000000}, {ns / 1000000000, ns % 1000000000}};

        f->io.poll_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (f->io.poll_fd >= 0)
            timerfd_settime(f->io.poll_fd, 0, &tick, NULL);
    }
    else if (descriptors == 2)
    {
        f->io.poll_fd = -1;
        if (pipe(ends) == 0)
        {
            fcntl(ends[0], F_SETFD, FD_CLOEXEC);
            fcntl(ends[1], F_SETFD, FD_CLOEXEC);
            f->second = ends[0];
            f->far_end = ends[1];
            f->io.poll_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
        }
    }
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
    f->io.poll_events = (f->quiet || f->clocked || (f->hangs_up_when && descriptors == 1)) ? POLLIN : POLLOUT;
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
