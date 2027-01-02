#define _GNU_SOURCE
#include "shim.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Microseconds by the clock that is never set. */
static int64_t
now_us(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

void
shim_wakeup(pa_mainloop *m)
{
    char x = 1;
    ssize_t n;

    if (!m || m->wakeup[1] < 0)
        return;
    /*
     * The pipe does not block. A byte written is a wake-up; a full pipe
     * already holds one. Only an interrupted write is made again.
     */
    do
        n = write(m->wakeup[1], &x, 1);
    while (n < 0 && errno == EINTR);
}

/*
 * Makes room for so many in an array that has room for *room of them, and
 * gives it back, or NULL where the memory is not to be had: the array is as
 * it was then.
 */
static void *
with_room(void *array, int *room, int wanted, size_t size)
{
    void *more;

    if (wanted <= *room)
        return array;
    more = realloc(array, (size_t)wanted * size);
    if (more)
        *room = wanted;
    return more;
}

static pa_io_event *
api_io_new(pa_mainloop_api *a, int fd, pa_io_event_flags_t events,
           pa_io_event_cb_t cb, void *userdata)
{
    pa_mainloop *m = a->userdata;
    pa_io_event *e = calloc(1, sizeof(*e));
    pa_io_event **io = e ? with_room(m->io, &m->io_room, m->nio + 1, sizeof(*io)) : NULL;

    if (!io) {
        free(e);
        return NULL;
    }
    e->m = m;
    e->fd = fd;
    e->events = events;
    e->cb = cb;
    e->userdata = userdata;
    m->io = io;
    m->io[m->nio++] = e;
    shim_wakeup(m);
    return e;
}

/*
 * The event of a device: one for all its descriptors, which are kept as
 * the device gave them. No event when there is no memory for it.
 */
pa_io_event *
shim_io_new_pcm(pa_mainloop_api *a, snd_pcm_t *pcm, const struct pollfd *asks,
                int nasks, pa_io_event_flags_t events, pa_io_event_cb_t cb,
                void *userdata)
{
    pa_mainloop *m = a->userdata;
    pa_io_event *e = calloc(1, sizeof(*e));
    pa_io_event **io;

    if (!e)
        return NULL;
    if (nasks < 0)
        nasks = 0;
    e->asks = calloc((size_t)nasks + 1, sizeof(*e->asks));
    io = e->asks ? with_room(m->io, &m->io_room, m->nio + 1, sizeof(*io)) : NULL;
    if (!io) {
        free(e->asks);
        free(e);
        return NULL;
    }
    if (nasks)
        memcpy(e->asks, asks, (size_t)nasks * sizeof(*e->asks));
    e->nasks = nasks;
    e->m = m;
    e->fd = nasks ? asks[0].fd : -1;
    e->events = events;
    e->cb = cb;
    e->userdata = userdata;
    e->pcm = pcm;
    m->io = io;
    m->io[m->nio++] = e;
    shim_wakeup(m);
    return e;
}

static void
api_io_enable(pa_io_event *e, pa_io_event_flags_t events)
{
    e->events = events;
    shim_wakeup(e->m);
}

static void
io_release(pa_io_event *e)
{
    free(e->asks);
    free(e);
}

/*
 * The loop tells its events from a list it made before. A call from there
 * may free any of them, the one that is told included, and may make another
 * that would have the same address: an event that is freed meanwhile is
 * marked, and released when the list is done with.
 */
static void
dispatch_ends(pa_mainloop *m)
{
    pa_io_event *e;

    m->in_dispatch = 0;
    while ((e = m->io_gone) != NULL) {
        m->io_gone = e->next_gone;
        io_release(e);
    }
}

static void
api_io_free(pa_io_event *e)
{
    pa_mainloop *m = e->m;
    int i;

    for (i = 0; i < m->nio; i++) {
        if (m->io[i] == e) {
            memmove(&m->io[i], &m->io[i + 1],
                    (size_t)(m->nio - i - 1) * sizeof(*m->io));
            m->nio--;
            break;
        }
    }
    if (m->in_dispatch) {
        e->gone = 1;
        e->next_gone = m->io_gone;
        m->io_gone = e;
    } else {
        io_release(e);
    }
    shim_wakeup(m);
}

static void
api_io_set_destroy(pa_io_event *e, pa_io_event_destroy_cb_t cb)
{
    (void)e;
    (void)cb;
}

/*
 * A timer fires once for each time it is given; given none, it waits. The
 * time is one of the system's clock. That clock may be set while the timer
 * waits, by network time above all, so the timer goes by how far ahead its
 * time is now. Thirty years are as far as any.
 */
#define FARTHEST_S 1000000000LL

static void
time_set(pa_time_event *e, const struct timeval *tv)
{
    struct timeval now;
    int64_t ahead;

    e->armed = tv != NULL;
    if (!tv)
        return;
    gettimeofday(&now, NULL);
    ahead = (int64_t)tv->tv_sec - (int64_t)now.tv_sec;
    if (ahead > FARTHEST_S)
        ahead = FARTHEST_S;
    if (ahead < -FARTHEST_S)
        ahead = -FARTHEST_S;
    e->when = *tv;
    e->due = now_us() + ahead * 1000000 + ((int64_t)tv->tv_usec - (int64_t)now.tv_usec);
}

static pa_time_event *
api_time_new(pa_mainloop_api *a, const struct timeval *tv,
             pa_time_event_cb_t cb, void *userdata)
{
    pa_mainloop *m = a->userdata;
    pa_time_event *e = calloc(1, sizeof(*e));
    pa_time_event **te = e ? with_room(m->te, &m->te_room, m->nte + 1, sizeof(*te)) : NULL;

    if (!te) {
        free(e);
        return NULL;
    }
    e->m = m;
    time_set(e, tv);
    e->cb = cb;
    e->userdata = userdata;
    m->te = te;
    m->te[m->nte++] = e;
    shim_wakeup(m);
    return e;
}

static void
api_time_restart(pa_time_event *e, const struct timeval *tv)
{
    time_set(e, tv);
    shim_wakeup(e->m);
}

static void
api_time_free(pa_time_event *e)
{
    e->dead = 1;
    shim_wakeup(e->m);
}

static void
api_time_set_destroy(pa_time_event *e, pa_time_event_destroy_cb_t cb)
{
    (void)e;
    (void)cb;
}

static pa_defer_event *
api_defer_new(pa_mainloop_api *a, pa_defer_event_cb_t cb, void *userdata)
{
    pa_mainloop *m = a->userdata;
    pa_defer_event *e = calloc(1, sizeof(*e));
    pa_defer_event **de = e ? with_room(m->de, &m->de_room, m->nde + 1, sizeof(*de)) : NULL;

    if (!de) {
        free(e);
        return NULL;
    }
    e->m = m;
    e->cb = cb;
    e->userdata = userdata;
    e->enabled = 1;
    m->de = de;
    m->de[m->nde++] = e;
    shim_wakeup(m);
    return e;
}

static void
api_defer_enable(pa_defer_event *e, int b)
{
    e->enabled = b;
    shim_wakeup(e->m);
}

static void
api_defer_free(pa_defer_event *e)
{
    pa_mainloop *m = e->m;
    int i;

    for (i = 0; i < m->nde; i++) {
        if (m->de[i] == e) {
            memmove(&m->de[i], &m->de[i + 1],
                    (size_t)(m->nde - i - 1) * sizeof(*m->de));
            m->nde--;
            break;
        }
    }
    free(e);
}

static void
api_defer_set_destroy(pa_defer_event *e, pa_defer_event_destroy_cb_t cb)
{
    (void)e;
    (void)cb;
}

static void
api_quit(pa_mainloop_api *a, int retval)
{
    pa_mainloop *m = a->userdata;

    m->quit = 1;
    m->retval = retval;
    shim_wakeup(m);
}

static int
from_pa(pa_io_event_flags_t f)
{
    int e = 0;

    if (f & PA_IO_EVENT_INPUT)
        e |= POLLIN;
    if (f & PA_IO_EVENT_OUTPUT)
        e |= POLLOUT;
    return e;
}

static pa_io_event_flags_t
to_pa(int e)
{
    pa_io_event_flags_t f = 0;

    if (e & POLLIN)
        f |= PA_IO_EVENT_INPUT;
    if (e & POLLOUT)
        f |= PA_IO_EVENT_OUTPUT;
    if (e & (POLLERR | POLLHUP | POLLNVAL))
        f |= PA_IO_EVENT_ERROR;
    return f;
}

static void
collect_dead_times(pa_mainloop *m)
{
    int i = 0;

    while (i < m->nte) {
        if (m->te[i]->dead) {
            free(m->te[i]);
            memmove(&m->te[i], &m->te[i + 1],
                    (size_t)(m->nte - i - 1) * sizeof(*m->te));
            m->nte--;
        } else {
            i++;
        }
    }
}

static int
defer_registered(pa_mainloop *m, pa_defer_event *e)
{
    int i;

    for (i = 0; i < m->nde; i++)
        if (m->de[i] == e)
            return 1;
    return 0;
}

static void
dispatch_defers(pa_mainloop *m)
{
    const int nde = m->nde;
    pa_defer_event **turn;
    int i;

    if (nde == 0)
        return;
    turn = with_room(m->de_turn, &m->de_turn_room, nde, sizeof(*turn));
    if (!turn)
        return; /* they are called on a later turn */
    m->de_turn = turn;
    memcpy(turn, m->de, (size_t)nde * sizeof(*turn));
    m->in_dispatch = 1;
    for (i = 0; i < nde; i++) {
        pa_defer_event *e = turn[i];

        if (defer_registered(m, e) && e->enabled && e->cb)
            e->cb(&m->api, e, e->userdata);
    }
    dispatch_ends(m);
}

/* The loop cannot do its turn now, and does not try at once again. Others
 * can have the lock meanwhile. */
static void
loop_rests(pa_mainloop *m)
{
    const struct timespec rest = {0, 25 * 1000000L};

    if (m->poll_lock)
        pthread_mutex_unlock(m->poll_lock);
    nanosleep(&rest, NULL);
    if (m->poll_lock)
        pthread_mutex_lock(m->poll_lock);
}

/* The stream is looked at on the loop's next turn. */
void
shim_loop_owes(pa_stream *s)
{
    pa_mainloop *m = s->c->api->userdata;
    pa_stream **at = &m->owed;

    if (s->owed)
        return;
    while (*at)
        at = &(*at)->owed_next;
    *at = s;
    s->owed = 1;
    s->owed_next = NULL;
}

void
shim_loop_owes_not(pa_stream *s)
{
    pa_stream **at;

    if (!s->owed)
        return;
    at = &((pa_mainloop *)s->c->api->userdata)->owed;
    while (*at && *at != s)
        at = &(*at)->owed_next;
    if (*at)
        *at = s->owed_next;
    s->owed = 0;
}

/* Each stream that is there now is looked at once. In that call it may take
 * its place again, and the client may let go of any of them. */
static void
loop_pays(pa_mainloop *m)
{
    pa_stream *s;
    int n = 0;

    for (s = m->owed; s; s = s->owed_next)
        n++;
    while (n-- > 0 && (s = m->owed) != NULL) {
        m->owed = s->owed_next;
        s->owed = 0;
        shim_stream_owed(s);
    }
}

static int
mainloop_iterate(pa_mainloop *m, int block)
{
    struct pollfd *fds;
    pa_io_event **turn;
    int nfds, i, k, timeout, n, nio, err;
    int64_t now;
    int nte;

    collect_dead_times(m);
    dispatch_defers(m);

    if (m->quit)
        return -2;

    /*
     * A place for the loop's own pipe, one for each event of a single
     * descriptor, and for the event of a device one for each descriptor
     * of the device, together and in the device's order.
     */
    nfds = 1;
    for (i = 0; i < m->nio; i++)
        nfds += m->io[i]->pcm ? m->io[i]->nasks : 1;
    fds = with_room(m->fds, &m->fds_room, nfds, sizeof(*fds));
    if (fds)
        m->fds = fds;
    turn = with_room(m->io_turn, &m->io_turn_room, m->nio, sizeof(*turn));
    if (turn)
        m->io_turn = turn;
    if (!fds || (!turn && m->nio > 0)) {
        loop_rests(m);
        return 0;
    }
    memset(fds, 0, (size_t)nfds * sizeof(*fds));
    fds[0].fd = m->wakeup[0];
    fds[0].events = POLLIN;
    nfds = 1;
    for (i = 0; i < m->nio; i++) {
        pa_io_event *e = m->io[i];

        e->pollfd = &fds[nfds];
        if (!e->pcm) {
            fds[nfds].fd = e->fd;
            fds[nfds].events = from_pa(e->events);
            nfds++;
            continue;
        }
        for (k = 0; k < e->nasks; k++) {
            fds[nfds].fd = e->asks[k].fd;
            fds[nfds].events = e->events ? e->asks[k].events : 0;
            nfds++;
        }
    }

    /*
     * The loop sleeps until its next timer is due, and no longer than
     * 25 ms. poll() takes whole milliseconds, so the time that is left is
     * rounded up: cut down, the last part of a millisecond before every
     * timer was a wait of none, and the loop turned without a pause until
     * the timer was due.
     */
    timeout = block ? 25 : 0;
    now = now_us();
    for (i = 0; i < m->nte; i++) {
        pa_time_event *e = m->te[i];
        int64_t us;

        if (e->dead || !e->armed)
            continue;
        us = e->due - now;
        if (us < 0)
            us = 0;
        if (us < (int64_t)timeout * 1000)
            timeout = (int)((us + 999) / 1000);
    }

    if (m->poll_lock)
        pthread_mutex_unlock(m->poll_lock);
    n = poll(fds, (nfds_t)nfds, timeout);
    err = n < 0 ? errno : 0;
    if (m->poll_lock)
        pthread_mutex_lock(m->poll_lock);

    /* A poll that fails has said nothing of the descriptors. The timers and
     * the calls that wait for the loop do not wait for it to succeed. */
    if (err != 0) {
        for (i = 0; i < nfds; i++)
            fds[i].revents = 0;
        if (err != EINTR) {
            if (!m->poll_failed)
                shim_log("mainloop poll of %d failed: %s\n", nfds, strerror(err));
            m->poll_failed = 1;
            loop_rests(m);
        }
    } else {
        m->poll_failed = 0;
    }

    if (fds[0].revents & POLLIN) {
        char buf[64];

        while (read(m->wakeup[0], buf, sizeof(buf)) > 0) {
        }
    }

    dispatch_defers(m);
    if (m->quit)
        return -2;

    /* A timer that is made meanwhile is looked at on the next turn, due or
     * not: between two turns another thread can have the lock. */
    now = now_us();
    nte = m->nte;
    for (i = 0; i < nte; i++) {
        pa_time_event *e = m->te[i];

        if (e->dead || !e->armed || !e->cb)
            continue;
        if (e->due <= now) {
            const struct timeval when = e->when;

            e->armed = 0;
            e->cb(&m->api, e, &when, e->userdata);
        }
    }

    loop_pays(m);

    /* An event that was made since the poll stands behind all that were
     * polled, and is not told of this turn. */
    nio = m->nio < m->io_turn_room ? m->nio : m->io_turn_room;
    if (nio > 0)
        memcpy(turn, m->io, (size_t)nio * sizeof(*turn));
    m->in_dispatch = 1;
    for (i = 0; i < nio; i++) {
        pa_io_event *e = turn[i];
        unsigned short revents = 0;
        int asks;

        if (e->gone || !e->pollfd)
            continue;
        /*
         * What the descriptors of a device report is the device's to say,
         * and ALSA has it asked with all of them at once: in the device's
         * order, each with what the device asked it to be polled for and
         * with what the poll found. Asked with one of several, a device
         * refuses or takes the one for another.
         *
         * A device that answers with an error says nothing of its
         * descriptors, and they stay ready: it is an error of the device,
         * as one that is reported through a descriptor.
         */
        if (e->pcm) {
            if (!e->nasks)
                continue;
            for (k = 0; k < e->nasks; k++)
                e->asks[k].revents = e->pollfd[k].revents;
            err = snd_pcm_poll_descriptors_revents(e->pcm, e->asks,
                                                   (unsigned int)e->nasks,
                                                   &revents);
            if (err < 0) {
                shim_log("poll descriptors %s\n", snd_strerror(err));
                revents = POLLERR;
            }
        } else {
            revents = e->pollfd->revents;
        }
        /*
         * What the poll found, it found for what the event asked for when
         * the turn began. The loop has made calls since, the client's and
         * its timers, and one of them may have turned the event off: a
         * stream that is paused and flushed gives its device nothing more,
         * though that poll found the device ready. Readiness is told for
         * what the event asks for now. An error is told whatever the event
         * asks for, as the poll reports it whatever is polled for.
         */
        asks = e->pcm ? (e->events ? POLLIN | POLLOUT : 0) : from_pa(e->events);
        revents &= (unsigned short)(asks | ~(POLLIN | POLLOUT));
        /*
         * An error on a PCM descriptor is an underrun on hardware, a
         * hangup or a dead fd. The stream recovers it, with the position
         * sampled and the line in the diag; a bare prepare here would
         * leave the device PREPARED with nothing said and nothing told.
         */
        if (revents & ~(POLLOUT | POLLIN)) {
            if (e->pcm && e->userdata)
                shim_stream_poll_error(e->userdata);
            else if (e->pcm)
                snd_pcm_prepare(e->pcm);
            /* The client may have given the stream up in that call. */
            if (e->gone)
                continue;
        }
        if ((revents & (POLLOUT | POLLIN | POLLERR | POLLHUP)) && e->cb)
            e->cb(&m->api, e, e->fd, to_pa((int)revents), e->userdata);
    }
    dispatch_ends(m);
    return n > 0 ? 1 : 0;
}

static void *
mainloop_thread(void *arg)
{
    pa_threaded_mainloop *tm = arg;

    shim_thread_name("shim-loop");
    pthread_mutex_lock(&tm->lock);
    tm->m->thread = pthread_self();
    tm->m->have_thread = 1;
    while (!tm->m->quit)
        mainloop_iterate(tm->m, 1);
    pthread_mutex_unlock(&tm->lock);
    return NULL;
}

SHIM_EXPORT
pa_threaded_mainloop *
pa_threaded_mainloop_new(void)
{
    pa_threaded_mainloop *tm = calloc(1, sizeof(*tm));
    pa_mainloop *m = calloc(1, sizeof(*m));
    pthread_mutexattr_t attr;

    shim_api("pa_threaded_mainloop_new");
    /* Not for a program that the client starts. */
    if (!tm || !m || pipe2(m->wakeup, O_NONBLOCK | O_CLOEXEC) < 0) {
        free(m);
        free(tm);
        return NULL;
    }
    m->made_by = getpid();
    m->api.userdata = m;
    m->api.io_new = api_io_new;
    m->api.io_enable = api_io_enable;
    m->api.io_free = api_io_free;
    m->api.io_set_destroy = api_io_set_destroy;
    m->api.time_new = api_time_new;
    m->api.time_restart = api_time_restart;
    m->api.time_free = api_time_free;
    m->api.time_set_destroy = api_time_set_destroy;
    m->api.defer_new = api_defer_new;
    m->api.defer_enable = api_defer_enable;
    m->api.defer_free = api_defer_free;
    m->api.defer_set_destroy = api_defer_set_destroy;
    m->api.quit = api_quit;

    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&tm->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    pthread_cond_init(&tm->cond, NULL);
    m->poll_lock = &tm->lock;
    tm->m = m;
    return tm;
}

SHIM_EXPORT
void
pa_threaded_mainloop_free(pa_threaded_mainloop *tm)
{
    pa_mainloop *m;
    int i;

    if (!tm)
        return;
    shim_api("pa_threaded_mainloop_free");
    if (tm->running)
        pa_threaded_mainloop_stop(tm);
    m = tm->m;
    /*
     * An operation this loop never ran lets go of what it holds. That may
     * free a stream, and with it events of this loop, so it comes before
     * the events are freed.
     */
    while (m->nde > 0) {
        pa_defer_event *e = m->de[m->nde - 1];
        void (*let_go)(void *) = e->let_go;
        void *userdata = e->userdata;

        api_defer_free(e);
        if (let_go)
            let_go(userdata);
    }
    for (; m->owed; m->owed = m->owed->owed_next)
        m->owed->owed = 0;
    for (i = 0; i < m->nio; i++)
        io_release(m->io[i]);
    free(m->io);
    for (i = 0; i < m->nte; i++)
        free(m->te[i]);
    free(m->te);
    for (i = 0; i < m->nde; i++)
        free(m->de[i]);
    free(m->de);
    free(m->fds);
    free(m->io_turn);
    free(m->de_turn);
    close(m->wakeup[0]);
    close(m->wakeup[1]);
    free(m);
    pthread_mutex_destroy(&tm->lock);
    pthread_cond_destroy(&tm->cond);
    free(tm);
}

/* Whether the loop is one this library made. A client may have its own behind
 * the same interface, with other data behind it. */
int
shim_own_loop(const pa_mainloop_api *a)
{
    return a && a->io_new == api_io_new;
}

/* Whether the caller is a copy of the process that made the loop. The loop's
 * thread is not in the copy, and nothing it connects would ever run. */
int
shim_forked(const pa_mainloop_api *a)
{
    const pa_mainloop *m = a->userdata;

    return m->made_by != getpid();
}

SHIM_EXPORT
pa_mainloop_api *
pa_threaded_mainloop_get_api(pa_threaded_mainloop *tm)
{
    shim_api("pa_threaded_mainloop_get_api");
    return tm ? &tm->m->api : NULL;
}

SHIM_EXPORT
void
pa_threaded_mainloop_lock(pa_threaded_mainloop *tm)
{
    if (!tm)
        return;
    shim_api_hot("pa_threaded_mainloop_lock");
    pthread_mutex_lock(&tm->lock);
    tm->held++;
}

/*
 * How often the calling thread has locked the loop and not yet unlocked it.
 * The thread that has the lock can always take it once more, and while
 * another has it nobody else can, so what is counted is read by the thread
 * it is counted for. The loop's own thread has the lock while it calls the
 * client, by no call of the client's: that is none.
 */
static int
held_by_caller(pa_threaded_mainloop *tm)
{
    int held;

    if (pthread_mutex_trylock(&tm->lock) != 0)
        return 0;
    held = tm->held;
    pthread_mutex_unlock(&tm->lock);
    return held;
}

SHIM_EXPORT
void
pa_threaded_mainloop_unlock(pa_threaded_mainloop *tm)
{
    if (!tm || held_by_caller(tm) == 0)
        return;
    shim_api_hot("pa_threaded_mainloop_unlock");
    tm->held--;
    pthread_mutex_unlock(&tm->lock);
}

SHIM_EXPORT
void
pa_threaded_mainloop_signal(pa_threaded_mainloop *tm, int wait_for_accept)
{
    shim_api_hot("pa_threaded_mainloop_signal");
    (void)wait_for_accept;
    if (tm)
        pthread_cond_broadcast(&tm->cond);
}

SHIM_EXPORT
void
pa_threaded_mainloop_wait(pa_threaded_mainloop *tm)
{
    int held;

    shim_api_hot("pa_threaded_mainloop_wait");
    if (!tm)
        return;
    /* While it waits the lock is another's, and so is the count. */
    held = held_by_caller(tm);
    if (held > 0)
        tm->held = 0;
    pthread_cond_wait(&tm->cond, &tm->lock);
    if (held > 0)
        tm->held = held;
}

SHIM_EXPORT
int
pa_threaded_mainloop_start(pa_threaded_mainloop *tm)
{
    shim_api("pa_threaded_mainloop_start");
    if (!tm || tm->running)
        return tm ? 1 : -1;
    if (pthread_create(&tm->thread, NULL, mainloop_thread, tm) != 0)
        return -1;
    tm->running = 1;
    return 0;
}

static void
say_stop_waits(void)
{
    shim_log("mainloop stop: the loop has not ended after 2 s, waiting for it\n");
}

/*
 * Waits for the loop's thread to end, however long that takes. What the
 * client does after the stop, it does with the loop gone: it frees the loop,
 * and uses its streams without the lock. A thread that was given up while it
 * still ran would go on with both. The library itself does not hold the loop
 * up, an open that takes long included; the client can, as with a PulseAudio
 * library, by keeping the lock or by not returning from a callback. A wait
 * of more than two seconds is said, once: until is when they are over, and
 * NULL when that has been said.
 */
static void
join_loop(pa_threaded_mainloop *tm, const struct timespec *until)
{
    if (until) {
        if (pthread_timedjoin_np(tm->thread, NULL, until) == 0)
            return;
        say_stop_waits();
    }
    pthread_join(tm->thread, NULL);
}

SHIM_EXPORT
void
pa_threaded_mainloop_stop(pa_threaded_mainloop *tm)
{
    struct timespec at, *until = NULL;
    int held;
    int i;
    int own;

    if (!tm || !tm->running)
        return;
    shim_log("mainloop stop\n");
    if (clock_gettime(CLOCK_REALTIME, &at) == 0) {
        at.tv_sec += 2;
        until = &at;
    }
    /* Whoever keeps the loop from ending has the lock: it is waited for
     * here already. */
    if (!until || pthread_mutex_timedlock(&tm->lock, until) != 0) {
        if (until)
            say_stop_waits();
        until = NULL;
        pthread_mutex_lock(&tm->lock);
    }
    own = tm->m->have_thread && pthread_equal(pthread_self(), tm->m->thread);
    tm->m->quit = 1;
    pthread_mutex_unlock(&tm->lock);
    shim_wakeup(tm->m);
    if (own)
        return;
    /*
     * The loop needs the lock to end. What the caller has of it is let go
     * of meanwhile; what another thread has is that thread's, and the loop
     * ends when it lets go.
     */
    held = held_by_caller(tm);
    for (i = 0; i < held; i++)
        pa_threaded_mainloop_unlock(tm);
    join_loop(tm, until);
    tm->running = 0;
    tm->m->have_thread = 0;
    for (i = 0; i < held; i++)
        pa_threaded_mainloop_lock(tm);
}

/*
 * An operation is run on the loop's next turn. From the call that made it
 * until it has run it holds the stream or the context it acts on: the
 * client may let go of either in between, and the operation must find them
 * there. It lets go of them last, after its own run has ended it.
 */
static void
op_defer(pa_mainloop_api *a, pa_defer_event *e, void *userdata)
{
    pa_operation *op = userdata;
    pa_stream *s = op->s;
    pa_context *c = op->c;

    a->defer_free(e);
    if (op->run)
        op->run(op);
    if (s)
        shim_stream_unref(s);
    if (c)
        shim_context_unref(c);
}

/*
 * The loop was freed before it ran the operation: a client that stopped the
 * loop first and made the call after. The operation is cancelled, the
 * client is not answered, and the stream or the context is let go of, so
 * that neither stays behind with the device open.
 */
static void
op_never_ran(void *userdata)
{
    pa_operation *op = userdata;
    pa_stream *s = op->s;
    pa_context *c = op->c;

    op->state = PA_OPERATION_CANCELLED;
    pa_operation_unref(op);
    if (s)
        shim_stream_unref(s);
    if (c)
        shim_context_unref(c);
}

/*
 * A call for the loop's next turn that holds something until it has been
 * made. Should the loop be freed before it made the call, let_go is called
 * in its place. 0 when there is no memory for it: it will not be made.
 */
int
shim_defer_held(pa_mainloop_api *api, pa_defer_event_cb_t cb, void *userdata,
                void (*let_go)(void *userdata))
{
    pa_defer_event *e = api->defer_new(api, cb, userdata);

    if (e && api->defer_new == api_defer_new)
        e->let_go = let_go;
    return e != NULL;
}

/* Gives the client its operation, or NULL when there is no memory for the
 * call: the operation is gone then, the client is not answered, and the
 * context has the reason. */
pa_operation *
shim_op_launch(pa_operation *op)
{
    if (!op || !op->api || !op->api->defer_new)
        return op;
    __atomic_add_fetch(&op->ref, 1, __ATOMIC_RELAXED);
    if (op->s)
        op->s->ref++;
    if (op->c)
        op->c->ref++;
    if (shim_defer_held(op->api, op_defer, op, op_never_ran))
        return op;
    (op->c ? op->c : op->s->c)->error = PA_ERR_INTERNAL;
    if (op->s)
        shim_stream_unref(op->s);
    if (op->c)
        shim_context_unref(op->c);
    pa_operation_unref(op);
    pa_operation_unref(op);
    return NULL;
}

pa_time_event *
shim_after_ms(pa_mainloop_api *api, unsigned ms, pa_time_event_cb_t cb,
              void *userdata)
{
    pa_time_event *e;

    if (!api)
        return NULL;
    e = api_time_new(api, NULL, cb, userdata);
    if (!e)
        return NULL;
    gettimeofday(&e->when, NULL);
    e->when.tv_sec += ms / 1000;
    e->when.tv_usec += (suseconds_t)(ms % 1000) * 1000;
    if (e->when.tv_usec >= 1000000) {
        e->when.tv_sec++;
        e->when.tv_usec -= 1000000;
    }
    e->due = now_us() + (int64_t)ms * 1000;
    e->armed = 1;
    shim_wakeup(e->m);
    return e;
}
