/*
 * What a timer was set for.
 *
 * The library sets every timer of its own with shim_after_ms(). The tests
 * are linked with --wrap=shim_after_ms: each timer is noted here with the
 * milliseconds it was set ahead, in the moment it is set. A test asks for
 * them later and gets what the library asked for, whatever time has passed
 * since and however loaded the machine is.
 */
#ifndef SHIM_TEST_TIMER_NOTE_H
#define SHIM_TEST_TIMER_NOTE_H

#include "../src/shim.h"

#include <pthread.h>

#define NOTED_TIMERS 64

static pthread_mutex_t noted_lock = PTHREAD_MUTEX_INITIALIZER;
static struct
{
    const pa_time_event *event;
    unsigned ms;
} noted[NOTED_TIMERS];
static unsigned noted_count;
/* There is no memory for the timer that is asked for as the n-th from now, or
 * for any timer at all. */
static unsigned timer_refused;
static int timers_refused;

pa_time_event *__real_shim_after_ms(pa_mainloop_api *api, unsigned ms,
                                    pa_time_event_cb_t cb, void *userdata);

pa_time_event *
__wrap_shim_after_ms(pa_mainloop_api *api, unsigned ms, pa_time_event_cb_t cb,
                     void *userdata)
{
    pa_time_event *event;

    if (timers_refused || (timer_refused && --timer_refused == 0))
        return NULL;
    event = __real_shim_after_ms(api, ms, cb, userdata);
    pthread_mutex_lock(&noted_lock);
    noted[noted_count % NOTED_TIMERS].event = event;
    noted[noted_count % NOTED_TIMERS].ms = ms;
    noted_count++;
    pthread_mutex_unlock(&noted_lock);
    return event;
}

/*
 * The milliseconds the timer was set ahead: -1 without a timer, -2 for a
 * timer that was not noted. The newest note of an event is the one that
 * counts, for the loop may give the memory of a timer it has freed to the
 * next one.
 */
static int
timer_set_ms(const pa_time_event *event)
{
    unsigned k, at;
    int ms = -2;

    if (!event)
        return -1;
    pthread_mutex_lock(&noted_lock);
    for (k = 0; k < NOTED_TIMERS && k < noted_count; k++)
    {
        at = (noted_count - 1 - k) % NOTED_TIMERS;
        if (noted[at].event == event)
        {
            ms = (int)noted[at].ms;
            break;
        }
    }
    pthread_mutex_unlock(&noted_lock);
    return ms;
}

#endif
