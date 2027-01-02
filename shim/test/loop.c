/*
 * The threaded loop as a client sees it: only the calls a client makes, on
 * the built library and not on its sources. Each case has a process of its
 * own, since a loop that goes wrong here can keep a thread for good.
 *
 *   shim_loop_test stop-held      stopped while another thread has the lock
 *   shim_loop_test stop-waited    stopped while another thread waits for a
 *                                 signal
 *   shim_loop_test stop-own       stopped by the thread that has the lock
 *   shim_loop_test unlock-other   a thread without the lock gives it back
 *   shim_loop_test signal-all     one signal while two threads wait
 *   shim_loop_test stop-long      stopped while another thread has the lock
 *                                 for long
 *   shim_loop_test signal-early   a signal the program waits for, sent right
 *                                 after its start
 *   shim_loop_test log-threads    four threads make calls that the
 *                                 diagnostics write a line for
 *   shim_loop_test timer-once     timers of the program's own
 *   shim_loop_test started        what a program inherits that the client
 *                                 starts, and what a copy of the client may
 *                                 do
 *   shim_loop_test forked-log     what such a copy asks, with the diagnostics
 *                                 on and other threads in the middle of calls
 *   shim_loop_test thread-names   what the library's threads are called
 *   shim_loop_test error-texts    what each error is called
 *
 * All but stop-own and unlock-other, which are calls a PulseAudio library
 * does not allow, give the same answers with such a library.
 */
#include <pulse/pulseaudio.h>

#include "said.h"
#include "thread_names.h"

#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static unsigned checks;
static unsigned failures;

static void
check(const char *name, int64_t actual, int64_t expected)
{
    checks++;
    if (actual == expected)
        return;
    failures++;
    fprintf(stderr, "FAIL %s: got %" PRId64 ", expected %" PRId64 "\n", name,
            actual, expected);
}

static int64_t
now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

    while (nanosleep(&ts, &ts) != 0) {
    }
}

/* Whether the semaphore is given within a second. */
static int
given(sem_t *sem)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 1;
    return sem_timedwait(sem, &ts) == 0;
}

static pa_threaded_mainloop *loop;
static sem_t began;
static sem_t ended;
static sem_t may_end;
static long hold_ms = 300;
static int64_t let_go_at;

static pthread_t
run(void *(*body)(void *))
{
    pthread_t thread;

    if (pthread_create(&thread, NULL, body, NULL) != 0) {
        fprintf(stderr, "no thread for the test\n");
        exit(2);
    }
    pthread_detach(thread);
    return thread;
}

static void *
takes_the_lock(void *unused)
{
    pa_threaded_mainloop_lock(loop);
    pa_threaded_mainloop_unlock(loop);
    sem_post(&ended);
    return NULL;
}

/* Whether a thread that wants the lock gets it. */
static int
lock_is_free(void)
{
    run(takes_the_lock);
    return given(&ended);
}

static void *
holds_for_a_while(void *unused)
{
    pa_threaded_mainloop_lock(loop);
    sem_post(&began);
    sleep_ms(hold_ms);
    let_go_at = now_ms();
    pa_threaded_mainloop_unlock(loop);
    return NULL;
}

/* The stop waits for the thread that has the lock, and takes nothing of it. */
static void
stop_held(void)
{
    int64_t before;
    int64_t after;

    run(holds_for_a_while);
    check("the other thread has the lock", given(&began), 1);
    before = now_ms();
    pa_threaded_mainloop_stop(loop);
    after = now_ms();
    check("the stop returned when the other thread let go of the lock",
          let_go_at != 0 && after >= let_go_at && after - let_go_at < 500, 1);
    check("the stop did not run into its limit of 2 s", after - before < 1500, 1);
    check("the lock can be had after the stop", lock_is_free(), 1);
}

/* However long that takes: a loop that has not ended is not given up. What
 * the client does after the stop, it does with the loop gone. */
static void
stop_long(void)
{
    const char *said;
    int64_t after;

    hold_ms = 2600;
    run(holds_for_a_while);
    check("the other thread has the lock", given(&began), 1);
    said_begin();
    pa_threaded_mainloop_stop(loop);
    after = now_ms();
    said = said_end();
    check("after two seconds the wait is in the log, once",
          lines_with(said, "mainloop stop: the loop has not ended after 2 s, waiting for it"), 1);
    check("the stop returned after the other thread let go of the lock",
          let_go_at != 0 && after >= let_go_at, 1);
    check("the lock can be had after the stop", lock_is_free(), 1);
}

static void *
waits_for_a_signal(void *unused)
{
    pa_threaded_mainloop_lock(loop);
    sem_post(&began);
    while (sem_trywait(&may_end) != 0)
        pa_threaded_mainloop_wait(loop);
    pa_threaded_mainloop_unlock(loop);
    sem_post(&ended);
    return NULL;
}

/* A thread that waits for a signal does not have the lock meanwhile. */
static void
stop_waited(void)
{
    int64_t before;

    run(waits_for_a_signal);
    check("the other thread is on its way", given(&began), 1);
    /* It lets go of the lock in its wait and not before. */
    pa_threaded_mainloop_lock(loop);
    pa_threaded_mainloop_unlock(loop);
    before = now_ms();
    pa_threaded_mainloop_stop(loop);
    check("the stop returned at once", now_ms() - before < 1000, 1);
    check("the stopping thread does not have the lock", lock_is_free(), 1);
    pa_threaded_mainloop_lock(loop);
    sem_post(&may_end);
    pa_threaded_mainloop_signal(loop, 0);
    pa_threaded_mainloop_unlock(loop);
    check("the thread that waited goes on", given(&ended), 1);
    check("the lock can be had after that", lock_is_free(), 1);
}

/* The stop lets the loop end, and gives its caller the lock back as it was. */
static void
stop_own(void)
{
    int64_t before;

    pa_threaded_mainloop_lock(loop);
    pa_threaded_mainloop_lock(loop);
    before = now_ms();
    pa_threaded_mainloop_stop(loop);
    check("the stop returned at once", now_ms() - before < 1000, 1);
    run(takes_the_lock);
    sleep_ms(100);
    check("the caller has the lock after the stop", sem_trywait(&ended) != 0, 1);
    pa_threaded_mainloop_unlock(loop);
    sleep_ms(100);
    check("and has it twice, as before", sem_trywait(&ended) != 0, 1);
    pa_threaded_mainloop_unlock(loop);
    check("the lock can be had when the caller has let go", given(&ended), 1);
}

/* Only the thread that has the lock can give it back. */
static void
unlock_other(void)
{
    run(holds_for_a_while);
    check("the other thread has the lock", given(&began), 1);
    pa_threaded_mainloop_unlock(loop);
    run(takes_the_lock);
    sleep_ms(100);
    check("the lock is still the other thread's", sem_trywait(&ended) != 0, 1);
    check("the lock can be had when that thread has let go", given(&ended), 1);
    pa_threaded_mainloop_stop(loop);
    check("and after the stop", lock_is_free(), 1);
}

/* One signal is for every thread that waits. */
static void
signal_all(void)
{
    run(waits_for_a_signal);
    check("the first thread is on its way", given(&began), 1);
    run(waits_for_a_signal);
    check("the second thread is on its way", given(&began), 1);
    /* Both wait once the lock can be had after the second has had it. */
    pa_threaded_mainloop_lock(loop);
    sem_post(&may_end);
    sem_post(&may_end);
    pa_threaded_mainloop_signal(loop, 0);
    pa_threaded_mainloop_unlock(loop);
    check("one thread goes on", given(&ended), 1);
    check("and so does the other", given(&ended), 1);
    pa_threaded_mainloop_stop(loop);
    check("the lock can be had after the stop", lock_is_free(), 1);
}

/*
 * A program that waits for a signal keeps it blocked in all its threads, and
 * does so first thing in main(). The library starts a thread as it is loaded,
 * before that. Were the signal taken there, this process would be gone.
 */
static void
signal_early(void)
{
    const struct timespec second = { 1, 0 };
    sigset_t waited;

    sigemptyset(&waited);
    sigaddset(&waited, SIGUSR1);
    check("the signal is sent", kill(getpid(), SIGUSR1), 0);
    check("the program is told of it", sigtimedwait(&waited, NULL, &second), SIGUSR1);
}

#define LOGGERS 4
#define LOGGED 500

static void *
makes_calls(void *unused)
{
    int i;

    sem_wait(&began);
    for (i = 0; i < LOGGED; i++) {
        pa_threaded_mainloop_get_api(loop);
        pa_threaded_mainloop_lock(loop);
        pa_threaded_mainloop_unlock(loop);
    }
    sem_post(&ended);
    return NULL;
}

/*
 * Every line of the diagnostics is a line of its own, whoever else writes at
 * that moment. A call that comes often is written eight times, and a ninth
 * time to say that it is not written any more: that is counted for all
 * threads together.
 */
static void
log_threads(void)
{
    char name[] = "/tmp/shim-loop-test-XXXXXX";
    char line[256];
    int file = mkstemp(name);
    int kept = dup(STDERR_FILENO);
    int i, plain = 0, locks = 0, no_more = 0, other = 0;
    FILE *f;

    if (file < 0 || kept < 0) {
        fprintf(stderr, "no file for the test\n");
        exit(2);
    }
    dup2(file, STDERR_FILENO);
    close(file);
    for (i = 0; i < LOGGERS; i++)
        run(makes_calls);
    for (i = 0; i < LOGGERS; i++)
        sem_post(&began);
    for (i = 0; i < LOGGERS; i++)
        while (sem_wait(&ended) != 0) {
        }
    dup2(kept, STDERR_FILENO);
    close(kept);
    f = fopen(name, "r");
    while (f && fgets(line, sizeof(line), f)) {
        if (strcmp(line, "soloist-shim: pa_threaded_mainloop_get_api\n") == 0)
            plain++;
        else if (strcmp(line, "soloist-shim: pa_threaded_mainloop_lock\n") == 0)
            locks++;
        else if (strcmp(line, "soloist-shim: pa_threaded_mainloop_lock (further calls not logged)\n") == 0)
            no_more++;
        else if (strncmp(line, "soloist-shim: pa_threaded_mainloop_unlock", 41) != 0)
            other++;
    }
    if (f)
        fclose(f);
    unlink(name);
    check("each of the calls has its line", plain, LOGGERS * LOGGED);
    check("no line is broken or mixed with another", other, 0);
    check("a call that comes often is written eight times", locks, 8);
    check("and that it is not written any more is said once", no_more, 1);
}

static struct timeval
in_ms(long ms)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    tv.tv_sec += ms / 1000;
    tv.tv_usec += (ms % 1000) * 1000;
    if (tv.tv_usec >= 1000000) {
        tv.tv_sec++;
        tv.tv_usec -= 1000000;
    }
    return tv;
}

static int fired;
static int fires_more;

/* Counts, and sets itself anew for as often as it is told to. */
static void
timer_due(pa_mainloop_api *api, pa_time_event *event, const struct timeval *tv,
          void *userdata)
{
    const struct timeval next = in_ms(10);

    fired++;
    if (fires_more > 0) {
        fires_more--;
        api->time_restart(event, &next);
    }
}

/* Each is due already when it is made, and makes the next one. */
static void
timer_follows(pa_mainloop_api *api, pa_time_event *event, const struct timeval *tv,
              void *userdata)
{
    const struct timeval past = { 0, 0 };

    api->time_free(event);
    fired++;
    if (now_ms() < *(const int64_t *)userdata)
        api->time_new(api, &past, timer_follows, userdata);
}

/* How often the timer has fired when this time has passed. The count begins
 * where the timer is set, with the lock that is held there: this thread may
 * come late. */
static int
fires_within(long ms)
{
    int count;

    sleep_ms(ms);
    pa_threaded_mainloop_lock(loop);
    count = fired;
    pa_threaded_mainloop_unlock(loop);
    return count;
}

/*
 * A timer of the program's own, made through the loop's interface, fires
 * once. It fires again when it is set again, and one without a time waits
 * until it is given one.
 */
static void
timer_once(void)
{
    pa_mainloop_api *api = pa_threaded_mainloop_get_api(loop);
    static int64_t until;
    struct timeval when;
    pa_time_event *event;
    int64_t from;

    pa_threaded_mainloop_lock(loop);
    fired = 0;
    when = in_ms(50);
    event = api->time_new(api, &when, timer_due, NULL);
    pa_threaded_mainloop_unlock(loop);
    check("a timer that is not freed fires once", fires_within(400), 1);

    pa_threaded_mainloop_lock(loop);
    fired = 0;
    fires_more = 4;
    when = in_ms(20);
    api->time_restart(event, &when);
    pa_threaded_mainloop_unlock(loop);
    check("set again, by itself too, it fires each time", fires_within(400), 5);

    /* The loop goes on between timers that are due at once: another thread
     * has the lock, and a stop would be heard. */
    pa_threaded_mainloop_lock(loop);
    until = now_ms() + 1000;
    when = in_ms(0);
    api->time_new(api, &when, timer_follows, &until);
    pa_threaded_mainloop_unlock(loop);
    sleep_ms(50);
    from = now_ms();
    check("timers that are due at once: the lock can be had", lock_is_free() && now_ms() - from < 500, 1);
    sleep_ms(1100);

    pa_threaded_mainloop_lock(loop);
    fired = 0;
    when = in_ms(50);
    api->time_restart(event, &when);
    api->time_restart(event, NULL);
    pa_threaded_mainloop_unlock(loop);
    check("set to no time, it does not fire", fires_within(200), 0);

    pa_threaded_mainloop_lock(loop);
    fired = 0;
    api->time_free(event);
    event = api->time_new(api, NULL, timer_due, NULL);
    pa_threaded_mainloop_unlock(loop);
    check("made without a time, it does not fire", fires_within(200), 0);
    pa_threaded_mainloop_lock(loop);
    fired = 0;
    when = in_ms(20);
    api->time_restart(event, &when);
    pa_threaded_mainloop_unlock(loop);
    check("until it is given one", fires_within(200), 1);
    pa_threaded_mainloop_lock(loop);
    api->time_free(event);
    pa_threaded_mainloop_unlock(loop);
}

#define MOST_FILES 256

/* Which files are open, and how many of them a started program would have
 * that were not open before. */
static int
files_handed_on(unsigned char *open_before, int note)
{
    int fd, flags, count = 0;

    for (fd = 0; fd < MOST_FILES; fd++) {
        flags = fcntl(fd, F_GETFD);
        if (note)
            open_before[fd] = flags >= 0;
        else if (flags >= 0 && !open_before[fd] && !(flags & FD_CLOEXEC))
            count++;
    }
    return count;
}

/*
 * A program that the client starts has no use for the loop's files, and they
 * are not handed on to it. A copy of the client that has not become another
 * program has no loop that runs: it is told so when it wants to connect.
 */
static void
started(void)
{
    static const pa_sample_spec spec = { PA_SAMPLE_FLOAT32LE, 44100, 2 };
    unsigned char open_before[MOST_FILES];
    pa_threaded_mainloop *other;
    pa_context *context;
    pa_stream *stream;
    int status = 0;
    pid_t copy;

    files_handed_on(open_before, 1);
    other = pa_threaded_mainloop_new();
    check("a second loop", other != NULL, 1);
    check("files of it that a started program has", files_handed_on(open_before, 0), 0);

    context = pa_context_new(pa_threaded_mainloop_get_api(other), "started");
    stream = pa_stream_new(context, "started", &spec, NULL);
    copy = fork();
    if (copy == 0) {
        status = pa_context_connect(context, NULL, PA_CONTEXT_NOFLAGS, NULL) == -PA_ERR_FORKED;
        status |= (pa_context_errno(context) == PA_ERR_FORKED) << 1;
        status |= (pa_stream_connect_playback(stream, NULL, NULL, PA_STREAM_START_CORKED,
                                              NULL, NULL) == -PA_ERR_FORKED) << 2;
        _exit(status);
    }
    check("the copy has ended", copy > 0 && waitpid(copy, &status, 0) == copy && WIFEXITED(status), 1);
    check("the copy cannot connect, and is told why", WEXITSTATUS(status), 7);
    check("the client itself can", pa_context_connect(context, NULL, PA_CONTEXT_NOFLAGS, NULL), 0);
    pa_stream_unref(stream);
    pa_context_disconnect(context);
    pa_context_unref(context);
    pa_threaded_mainloop_free(other);
}

static int calls_go_on = 1;

static void *
asks_for_the_error(void *context)
{
    while (__atomic_load_n(&calls_go_on, __ATOMIC_RELAXED))
        pa_context_errno(context);
    return NULL;
}

/* A copy of the client has one thread, and everything the others held at
 * that moment. It can ask what went wrong all the same, with the diagnostics
 * on: nothing of the library's is held that it would wait for. */
static void
forked_log(void)
{
    pa_context *context = pa_context_new(pa_threaded_mainloop_get_api(loop), "forked");
    pthread_t threads[3];
    int i, status, ended = 1, copies = 0;
    pid_t copy;

    /* After so many the call has no line of its own any more. */
    for (i = 0; i < 9; i++)
        pa_strerror(PA_OK);
    for (i = 0; i < 3; i++)
        check("a thread that makes calls", pthread_create(&threads[i], NULL, asks_for_the_error, context), 0);
    while (ended && copies < 500) {
        copy = fork();
        if (copy == 0) {
            alarm(5);
            _exit(pa_context_errno(context) == PA_OK && pa_strerror(PA_ERR_FORKED) != NULL ? 0 : 1);
        }
        ended = copy > 0 && waitpid(copy, &status, 0) == copy && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        copies += ended;
    }
    __atomic_store_n(&calls_go_on, 0, __ATOMIC_RELAXED);
    for (i = 0; i < 3; i++)
        pthread_join(threads[i], NULL);
    check("copies that could ask", copies, 500);
    pa_context_unref(context);
}

/* Someone who lists the threads of a program can tell the library's own. The
 * program's keep the name they have. */
static void
thread_names(void)
{
    char own[32] = "";
    FILE *f = fopen("/proc/self/comm", "r");

    check("the loop has its name", thread_is_there("shim-loop"), 1);
    check("so has the thread that is there from the load on", thread_is_there("shim-key"), 1);
    check("the program's own name is there to read", f && fgets(own, sizeof(own), f), 1);
    check("and is not one of the library's", strncmp(own, "shim-", 5) != 0, 1);
    if (f)
        fclose(f);
}

/* A client writes the text of an error to its log. Each error has one of its
 * own, and a number that is no error has one too, so that no client is given
 * nothing to write. */
static void
error_texts(void)
{
    const char *texts[PA_ERR_MAX], *other;
    char name[64];
    int k, l;

    check("no error is called OK", strcmp(pa_strerror(PA_OK), "OK"), 0);
    for (k = 0; k < PA_ERR_MAX; k++) {
        texts[k] = pa_strerror(k);
        snprintf(name, sizeof(name), "error %d has a text", k);
        check(name, texts[k] && texts[k][0], 1);
        if (!texts[k])
            return;
        for (l = 0; l < k; l++) {
            snprintf(name, sizeof(name), "error %d is not called like error %d", k, l);
            check(name, strcmp(texts[k], texts[l]) != 0, 1);
        }
        snprintf(name, sizeof(name), "error %d as a call returns it", k);
        check(name, strcmp(pa_strerror(-k), texts[k]), 0);
    }
    for (k = 0; k < 4; k++) {
        static const int none[] = { PA_ERR_MAX, -PA_ERR_MAX, INT_MAX, INT_MIN };

        other = pa_strerror(none[k]);
        snprintf(name, sizeof(name), "%d, which is no error, has a text", none[k]);
        check(name, other && other[0], 1);
    }
}

int
main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } cases[] = {
        { "stop-held", stop_held },
        { "stop-waited", stop_waited },
        { "stop-own", stop_own },
        { "unlock-other", unlock_other },
        { "signal-all", signal_all },
        { "stop-long", stop_long },
        { "signal-early", signal_early },
        { "log-threads", log_threads },
        { "timer-once", timer_once },
        { "started", started },
        { "forked-log", forked_log },
        { "thread-names", thread_names },
        { "error-texts", error_texts },
    };
    sigset_t waited;
    size_t i;

    sigemptyset(&waited);
    sigaddset(&waited, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &waited, NULL);

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (argc == 2 && strcmp(argv[1], cases[i].name) == 0)
            break;
    }
    if (i == sizeof(cases) / sizeof(cases[0])) {
        fprintf(stderr, "usage: %s CASE\n", argv[0]);
        return 2;
    }
    /* Before the library's first line: it looks once. */
    if (cases[i].run == log_threads || cases[i].run == stop_long || cases[i].run == forked_log)
        setenv("APULSE_DIAG", "1", 1);
    sem_init(&began, 0, 0);
    sem_init(&ended, 0, 0);
    sem_init(&may_end, 0, 0);
    loop = pa_threaded_mainloop_new();
    if (!loop || pa_threaded_mainloop_start(loop) < 0) {
        fprintf(stderr, "no loop\n");
        return 2;
    }
    cases[i].run();
    printf("%s: %u checks, %u failed\n", argv[1], checks, failures);
    fflush(stdout);
    /* After a failure a thread may still wait for the lock: no clean-up. */
    if (failures)
        _Exit(1);
    pa_threaded_mainloop_free(loop);
    return 0;
}
