#pragma once

#include <alsa/asoundlib.h>
#include <pthread.h>
#include <pulse/pulseaudio.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define SHIM_EXPORT __attribute__((visibility("default")))

#define SHIM_PATH_MAX 768

/* A dry ring is reported as an underflow once ALSA has played out what it
 * held. Each wait is the delay the PCM reports plus this margin; a PCM
 * that will not say gets the whole buffer. A spell ends at the latest
 * after twice the configured buffer plus the margin. */
#define SHIM_UNDERFLOW_MARGIN_MS 20

struct ring;

/*
 * An event of a device stands for all the descriptors of the device, as the
 * device gave them and in its order: asks. What they report is the device's
 * to say, and it says it of all of them at once. Its events are every event
 * off, where each descriptor is polled for nothing, or anything else, where
 * each is polled for what the device asked. Any other event has the one
 * descriptor fd. pollfd is the event's first place in the poll of the turn.
 */
struct pa_io_event {
    pa_mainloop *m;
    int fd;
    pa_io_event_flags_t events;
    pa_io_event_cb_t cb;
    void *userdata;
    snd_pcm_t *pcm;
    struct pollfd *asks;
    int nasks;
    struct pollfd *pollfd;
    /* Freed while the loop tells its events what the poll found: it is no
     * longer one of them, and its memory stays until they are all told. */
    int gone;
    pa_io_event *next_gone;
};

struct pa_time_event {
    pa_mainloop *m;
    struct timeval when; /* the time it was given, for its callback */
    int64_t due;         /* that time by the clock that is never set, in us */
    int armed; /* it has a time, and has not fired since it was given it */
    pa_time_event_cb_t cb;
    void *userdata;
    int dead;
};

struct pa_defer_event {
    pa_mainloop *m;
    pa_defer_event_cb_t cb;
    void *userdata;
    int enabled;
    void (*let_go)(void *userdata);
};

struct pa_mainloop {
    pa_mainloop_api api;
    pthread_mutex_t *poll_lock;
    int wakeup[2];
    pid_t made_by;
    int quit;
    int retval;
    pa_io_event **io;
    int nio;
    int io_room;
    pa_time_event **te;
    int nte;
    int te_room;
    pa_defer_event **de;
    int nde;
    int de_room;
    /* What a turn of the loop works with. It is kept from turn to turn and
     * grows with the events, so a turn as such takes no memory. */
    struct pollfd *fds;
    int fds_room;
    pa_io_event **io_turn;
    int io_turn_room;
    pa_defer_event **de_turn;
    int de_turn_room;
    int poll_failed;
    pthread_t thread;
    int have_thread;
    int in_dispatch;
    pa_io_event *io_gone;
    /* The streams with something due that there was no memory to ask the
     * loop for. They are linked through themselves: that takes none. */
    pa_stream *owed;
};

struct pa_threaded_mainloop {
    pa_mainloop *m;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    int running;
    /* The client's locks of the thread that has the lock. Only it may look. */
    int held;
};

struct pa_proplist {
    char **k;
    char **v;
    size_t n;
};

struct pa_operation {
    int ref;
    pa_operation_state_t state;
    pa_mainloop_api *api;
    void (*run)(struct pa_operation *);
    pa_context *c;
    pa_stream *s;
    void *cb;
    void *userdata;
    uint32_t idx;
    pa_cvolume volume;
};

struct pa_context {
    int ref;
    pa_context_state_t state;
    int error; /* why the last stream was refused, for pa_context_errno */
    pa_mainloop_api *api;
    char *name;
    pa_context_notify_cb_t state_cb;
    void *state_cb_userdata;
    pa_context_subscribe_cb_t sub_cb;
    void *sub_cb_userdata;
    pa_stream **streams;
    int nstreams;
    int next_idx;
};

struct pa_stream {
    int ref;
    pa_context *c;
    uint32_t idx;
    pa_stream_state_t state;
    pa_sample_spec ss;
    pa_buffer_attr attr;
    pa_timing_info timing;
    /* What the client is handed in place of it while the card is another's
     * and the stream has no device: a copy with both positions at 0. */
    pa_timing_info timing_held;
    snd_pcm_t *pcm;
    struct ring *rb;
    char *io_buf;
    size_t io_buf_bytes;
    snd_pcm_uframes_t period;
    pa_io_event *ioe;
    pa_io_event_flags_t ioe_events;
    int out_enabled;
    volatile int paused;
    int want_running;
    pa_volume_t volume[PA_CHANNELS_MAX];
    pa_stream_notify_cb_t state_cb;
    void *state_cb_userdata;
    pa_stream_notify_cb_t started_cb;
    void *started_cb_userdata;
    pa_stream_notify_cb_t underflow_cb;
    void *underflow_cb_userdata;
    pa_usec_t configured_sink_usec;
    snd_pcm_format_t alsa_fmt;
    size_t alsa_fs;
    int64_t clock_frozen_bytes;
    int64_t clock_last_played_bytes;
    int clock_running;
    pa_time_event *acquire_ev;
    /* When the device is tried next, by now_us, where there was no memory
     * for that timer; 0 otherwise. */
    int64_t acquire_due;
    /* An open of the device that is on its way, or has ended and was not
     * taken yet, and the timer that looks after one that takes long. */
    struct opening *opening;
    pa_time_event *opening_ev;
    pa_time_event *yield_ev;
    int acquire_attempts;
    /* When the device the stream has was opened, by the clock that does
     * not jump, and the step of the row of waits it was opened at. */
    struct timespec opened_at;
    int opened_attempts;
    int busy_waits;
    int busy_wait_logged;
    int busy_fail_logged;
    /* What the last open of the device found: the card held by another
     * program. It stands until the device is next tried: a pause between
     * two tries leaves it as it is. */
    int card_busy;
    int yield_wait_logged;
    int open_fail_said;
    int reopen_pending;
    /* The call that takes a dead device away is for the device the stream
     * had when it was asked for. Set when a device is found dead; cleared
     * when that device leaves the stream another way. */
    int reopen_due;
    int reopen_wait;
    int pcm_started;
    /* Why the device was last left with nothing more to play; 0 while it
     * is given what there is. Stands until the device takes frames. */
    int unfed;
    int first_write_pending;
    /* There was no memory for that call: the loop makes the write itself. */
    int first_write_due;
    /* Among those the loop owes something, and the next of them. */
    int owed;
    pa_stream *owed_next;
    /* The frames the device took since it was last prepared, when it took
     * the first of them, by now_us, and how often in a row it has stopped
     * since without having played them. */
    int64_t given;
    int64_t given_at;
    unsigned in_vain;
    int drop_unsafe;
    pa_time_event *underflow_ev;
    int underflow_sent;
    int64_t dry_since; /* by now_ms */
    unsigned dry_wait_ms;
    snd_pcm_sframes_t dry_first_delay;
    snd_pcm_sframes_t dry_last_delay;
};

struct ring *ring_new(size_t bytes);
void ring_free(struct ring *r);
size_t ring_capacity(struct ring *r);
void ring_grow(struct ring *r, size_t bytes);
size_t ring_readable(struct ring *r);
size_t ring_writable(struct ring *r);
size_t ring_write(struct ring *r, const void *data, size_t n);
size_t ring_read(struct ring *r, void *data, size_t n);
size_t ring_peek(struct ring *r, void *data, size_t n);
void ring_drop(struct ring *r, size_t n);

void shim_thread_name(const char *name);
void shim_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void shim_scrub_cmdline_secrets(void);
void shim_api(const char *fn);
void shim_api_hot(const char *fn);
void shim_wakeup(pa_mainloop *m);
int shim_own_loop(const pa_mainloop_api *a);
int shim_forked(const pa_mainloop_api *a);
pa_operation *shim_op_launch(pa_operation *op);
int shim_defer_held(pa_mainloop_api *api, pa_defer_event_cb_t cb, void *userdata,
                     void (*let_go)(void *userdata));
pa_operation *shim_op_new(pa_context *c, void (*run)(pa_operation *));
void shim_op_done(pa_operation *op);
int shim_setting(const char *name, double least, double most, double *value, int *said);
int shim_yield_requested(void);
int shim_yield_path_set(void);
const char *shim_playback_device(void);
int shim_external_volume(void);
float shim_trim_gain(void);
void shim_apply_gain(void *buf, size_t bytes, const pa_volume_t *vol,
                     const pa_sample_spec *ss);
size_t shim_frame_size(const pa_sample_spec *ss);
size_t shim_alsa_frame_size(snd_pcm_format_t fmt, unsigned channels);
void shim_convert_to_alsa(void *buf, size_t frames, unsigned channels,
                          pa_sample_format_t from, snd_pcm_format_t to);
const char *shim_alsa_format_name(snd_pcm_format_t fmt);
int shim_context_add_stream(pa_context *c, pa_stream *s);
void shim_context_remove_stream(pa_context *c, pa_stream *s);
pa_stream *shim_context_find_stream(pa_context *c, uint32_t idx);

void shim_stream_maybe_yield(pa_stream *s);
void shim_stream_update_timing(pa_stream *s);
void shim_stream_set_output(pa_stream *s, int enable);
/* As the client's calls of the same name, for what the library holds. */
void shim_stream_unref(pa_stream *s);
void shim_context_unref(pa_context *c);
void shim_stream_poll_error(pa_stream *s);
void shim_stream_owed(pa_stream *s);
void shim_loop_owes(pa_stream *s);
void shim_loop_owes_not(pa_stream *s);
pa_io_event *shim_io_new_pcm(pa_mainloop_api *a, snd_pcm_t *pcm,
                             const struct pollfd *asks, int nasks,
                             pa_io_event_flags_t events, pa_io_event_cb_t cb,
                             void *userdata);
void shim_stream_schedule_acquire(pa_stream *s);
int shim_stream_acquire(pa_stream *s);
pa_time_event *shim_after_ms(pa_mainloop_api *api, unsigned ms,
                             pa_time_event_cb_t cb, void *userdata);
