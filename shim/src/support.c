#define _GNU_SOURCE
#include "shim.h"

#include <endian.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * What `ps` and logsubmit show. Must be shorter than a real Soloist key.
 * The constructor runs before main(), so this must not scrub in the
 * constructor itself. First pa_* is too late: an idle daemon still shows the
 * secret in logsubmit. Sleep after load, then overwrite the slot. Do not log
 * the real value. The environment waits as well: a shell that starts Soloist
 * may have the library loaded too, and has yet to read the key from there.
 */
#define SHIM_API_KEY_DECOY "nice-try-logsubmit"
#define SHIM_API_KEY_SCRUB_DELAY_US 2000000

/* Soloist's short options that take no value, as its help lists them. */
#define SHIM_SHORT_FLAGS "hepvV"

/* Where the kernel has the process's command line and its environment. */
struct own_memory {
    char *args;
    char *args_end;
    char *env;
    char *env_end;
};

static int
find_own_memory(struct own_memory *m)
{
    FILE *f;
    char buf[4096];
    char *rparen;
    char *tok;
    char *save;
    unsigned long field[50];
    int n = 0;

    f = fopen("/proc/self/stat", "r");
    if (!f)
        return -1;
    if (!fgets(buf, sizeof(buf), f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    rparen = strrchr(buf, ')');
    if (!rparen || rparen[1] != ' ')
        return -1;
    tok = strtok_r(rparen + 2, " ", &save);
    while (tok && n < 50) {
        field[n++] = strtoul(tok, NULL, 10);
        tok = strtok_r(NULL, " ", &save);
    }
    /* field[0] is stat field 3. arg_start is 48, env_end is 51. */
    if (n < 49)
        return -1;
    m->args = (char *)(uintptr_t)field[45];
    m->args_end = (char *)(uintptr_t)field[46];
    m->env = (char *)(uintptr_t)field[47];
    m->env_end = (char *)(uintptr_t)field[48];
    return 0;
}

/* Puts the decoy where the secret is, and says how long the secret was. */
static size_t
overwrite(char *secret)
{
    size_t n = strlen(secret);
    size_t decoy = strlen(SHIM_API_KEY_DECOY);

    memset(secret, 0, n);
    memcpy(secret, SHIM_API_KEY_DECOY, decoy < n ? decoy : n);
    return n;
}

/*
 * Whether the argument is the option that gives the key, by the rules of
 * getopt_long, with which Soloist reads its command line: --api-key, also
 * shortened, or -k, also after options that take no value. *value is the key
 * if it is part of the argument, after = or directly after the letter, and
 * NULL if it is the next one.
 */
static int
gives_the_key(char *arg, char **value)
{
    static const char name[] = "api-key";
    size_t n;

    *value = NULL;
    if (arg[0] != '-' || !arg[1])
        return 0;
    if (arg[1] == '-') {
        arg += 2;
        n = strcspn(arg, "=");
        if (n == 0 || n >= sizeof(name) || strncmp(arg, name, n) != 0)
            return 0;
        if (arg[n] == '=')
            *value = arg + n + 1;
        return 1;
    }
    for (arg++; *arg && strchr(SHIM_SHORT_FLAGS, *arg); arg++) {
    }
    if (*arg != 'k')
        return 0;
    if (arg[1])
        *value = arg + 1;
    return 1;
}

void
shim_scrub_cmdline_secrets(void)
{
    static int done;
    static const char variable[] = "API_KEY=";
    struct own_memory m;
    char *value;
    char *next;
    char *joined;
    char *p;
    size_t n;

    /* By one thread: the one that wakes after the load, or the first that
     * makes a call. */
    if (__atomic_load_n(&done, __ATOMIC_RELAXED) ||
        __atomic_exchange_n(&done, 1, __ATOMIC_RELAXED))
        return;

    if (find_own_memory(&m) == 0) {
        for (p = m.args; p < m.args_end; p = next) {
            next = p + strlen(p) + 1;
            if (!gives_the_key(p, &value))
                continue;
            if (!value) {
                if (next >= m.args_end)
                    break;
                /* This one may be the value of another option and only look
                 * like the one for the key, as a player named -k does. What
                 * follows is then the option itself, and is looked at. */
                if (gives_the_key(next, &joined))
                    continue;
                value = next;
                next += strlen(next) + 1;
            }
            if (*value) {
                n = overwrite(value);
                shim_log("cmdline --api-key scrubbed (%zu bytes)\n", n);
            }
        }
        /* unsetenv takes the variable from the program, not from /proc. */
        for (p = m.env; p < m.env_end; p = next) {
            next = p + strlen(p) + 1;
            value = p + sizeof(variable) - 1;
            if (strncmp(p, variable, sizeof(variable) - 1) == 0 && *value) {
                n = overwrite(value);
                shim_log("environment API_KEY scrubbed (%zu bytes)\n", n);
            }
        }
    }
    unsetenv("API_KEY");
}

/* Names the calling thread, one of the library's own, for whoever lists the
 * threads of the program. Fifteen characters at most. What an ALSA plug-in
 * starts from that thread begins with the name. */
void
shim_thread_name(const char *name)
{
    pthread_setname_np(pthread_self(), name);
}

static void *
scrub_cmdline_later(void *unused)
{
    (void)unused;
    shim_thread_name("shim-key");
    usleep(SHIM_API_KEY_SCRUB_DELAY_US);
    shim_scrub_cmdline_secrets();
    return NULL;
}

/*
 * This thread is there before main(), so the program has not yet said which
 * signals it takes where. It takes none: one that the program blocks in all
 * its threads and waits for would be carried out here, and end the process.
 *
 * The library's other threads are made in calls of the program and have the
 * signals of the thread that calls. They are left so: they open and close the
 * device, an ALSA plug-in may start a program there, and that program would
 * be born with every signal blocked.
 */
__attribute__((constructor))
static void
shim_start_cmdline_scrub(void)
{
    pthread_t t;
    pthread_attr_t attr;
    sigset_t all, were;

    if (pthread_attr_init(&attr) != 0)
        return;
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    sigfillset(&all);
    if (pthread_sigmask(SIG_SETMASK, &all, &were) == 0) {
        /* Without the thread the first pa_* call overwrites the key. */
        (void)pthread_create(&t, &attr, scrub_cmdline_later, NULL);
        pthread_sigmask(SIG_SETMASK, &were, NULL);
    }
    pthread_attr_destroy(&attr);
}

/* Whether the diagnostics are on. Looked up once; threads that look at the
 * same time find the same. */
static int
shim_log_on(void)
{
    static int known;
    int on = __atomic_load_n(&known, __ATOMIC_RELAXED);

    if (!on) {
        const char *e = getenv("APULSE_DIAG");

        on = e && e[0] && e[0] != '0' ? 1 : -1;
        __atomic_store_n(&known, on, __ATOMIC_RELAXED);
    }
    return on > 0;
}

/* A line goes out in one piece: another thread, of the library or of the
 * program, may write at the same moment. One that is too long is cut. */
void
shim_log(const char *fmt, ...)
{
    static const char prefix[] = "soloist-shim: ";
    const size_t begins = sizeof(prefix) - 1;
    char line[1024];
    size_t n;
    int said;
    va_list ap;

    if (!shim_log_on())
        return;
    memcpy(line, prefix, begins);
    va_start(ap, fmt);
    said = vsnprintf(line + begins, sizeof(line) - begins, fmt, ap);
    va_end(ap);
    if (said < 0)
        return;
    n = begins + (size_t)said;
    if (n >= sizeof(line)) {
        n = sizeof(line) - 1;
        line[n - 1] = '\n';
    }
    fwrite(line, 1, n, stderr);
    fflush(stderr);
}

void
shim_api(const char *fn)
{
    shim_scrub_cmdline_secrets();
    if (fn)
        shim_log("%s\n", fn);
}

/* A call that comes often is written eight times, all threads together. They
 * are counted without a lock: a copy of the process, made while another of
 * its threads had the lock, would wait for it for good. */
void
shim_api_hot(const char *fn)
{
    static const char *seen[32];
    static int count[32];
    int i;
    int calls = 1;

    shim_scrub_cmdline_secrets();
    if (!fn || !shim_log_on())
        return;
    for (i = 0; i < 32; i++) {
        const char *is = __atomic_load_n(&seen[i], __ATOMIC_RELAXED);

        if (!is && __atomic_compare_exchange_n(&seen[i], &is, fn, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            is = fn;
        if (is != fn)
            continue;
        calls = __atomic_load_n(&count[i], __ATOMIC_RELAXED);
        calls = calls > 8 ? 10 : __atomic_add_fetch(&count[i], 1, __ATOMIC_RELAXED);
        break;
    }
    if (calls < 9)
        shim_log("%s\n", fn);
    else if (calls == 9)
        shim_log("%s (further calls not logged)\n", fn);
}

const char *
shim_playback_device(void)
{
    const char *d = getenv("APULSE_PLAYBACK_DEVICE");

    return (d && d[0]) ? d : "plug:volumio";
}

/* The PCM is released when the yield file appears. With no path set there
 * is no yield: the PCM stays open until the stream disconnects. */
int
shim_yield_requested(void)
{
    const char *p = getenv("APULSE_YIELD_PATH");

    if (!p || !p[0])
        return 0;
    return access(p, F_OK) == 0;
}

/* A hand-over file is named, whether or not it is there. */
int
shim_yield_path_set(void)
{
    const char *p = getenv("APULSE_YIELD_PATH");

    return p && p[0];
}

int
shim_external_volume(void)
{
    const char *e = getenv("APULSE_EXTERNAL_VOLUME");

    return (e && e[0] && e[0] != '0');
}

/*
 * A number out of one of the library's settings: digits, with a sign and a
 * point where there is one, in every language the program may run in. Gives
 * 0 when the setting is not there, or is none: it begins with no number, or
 * is below zero where there is nothing below zero. What follows the number
 * is left out, and one beyond the limits is taken as the limit; zero stays
 * zero. A value that is not used as it stands is said, once: the mark is
 * the caller's.
 */
int
shim_setting(const char *name, double least, double most, double *value, int *said)
{
    const char *text = getenv(name), *at;
    double number = 0, place = 1;
    int minus, digits = 0;

    if (!text || !text[0])
        return 0;
    at = text + strspn(text, " \t");
    minus = *at == '-';
    if (*at == '-' || *at == '+')
        at++;
    for (; *at >= '0' && *at <= '9'; at++, digits++)
        number = number * 10 + (*at - '0');
    if (*at == '.')
        for (at++; *at >= '0' && *at <= '9'; at++, digits++)
            number += (*at - '0') * (place /= 10);
    at += strspn(at, " \t\r\n");
    if (minus)
        number = -number;
    if (number < 0 && least >= 0)
        digits = 0;
    *value = number == 0 ? 0 : number < least ? least : number > most ? most : number;
    if (digits && !*at && *value == number)
        return 1;
    if (!__atomic_exchange_n(said, 1, __ATOMIC_RELAXED)) {
        if (digits)
            shim_log("%s=%s is taken as %g\n", name, text, *value);
        else
            shim_log("%s=%s is not used\n", name, text);
    }
    return digits > 0;
}

static int setting_trim_said;

float
shim_trim_gain(void)
{
    double db;

    if (!shim_setting("APULSE_OUTPUT_TRIM_DB", -12, 12, &db, &setting_trim_said))
        return 1.f;
    return (float)pow(10.0, db / 20.0);
}

size_t
shim_alsa_frame_size(snd_pcm_format_t fmt, unsigned channels)
{
    int bits;

    if (!channels)
        return 0;
    bits = snd_pcm_format_physical_width(fmt);
    if (bits <= 0)
        return 0;
    return ((size_t)bits / 8) * channels;
}

const char *
shim_alsa_format_name(snd_pcm_format_t fmt)
{
    const char *n = snd_pcm_format_name(fmt);

    return n ? n : "?";
}

static void
float_to_s16le(void *buf, size_t samples)
{
    const float *in = buf;
    int16_t *out = buf;
    size_t i;

    for (i = 0; i < samples; i++) {
        float x = in[i];

        if (x > 1.f)
            x = 1.f;
        if (x < -1.f)
            x = -1.f;
        out[i] = (int16_t)lrintf(x * 32767.f);
    }
}

static void
float_to_s32le(void *buf, size_t samples)
{
    const float *in = buf;
    int32_t *out = buf;
    size_t i;

    for (i = 0; i < samples; i++) {
        float x = in[i];

        if (x > 1.f)
            x = 1.f;
        if (x < -1.f)
            x = -1.f;
        out[i] = (int32_t)lrintf(x * 2147483647.f);
    }
}

void
shim_convert_to_alsa(void *buf, size_t frames, unsigned channels,
                     pa_sample_format_t from, snd_pcm_format_t to)
{
    size_t n;

    if (!buf || !frames || !channels)
        return;
    if (from != PA_SAMPLE_FLOAT32LE)
        return;
    n = frames * channels;
    if (to == SND_PCM_FORMAT_S16_LE)
        float_to_s16le(buf, n);
    else if (to == SND_PCM_FORMAT_S32_LE)
        float_to_s32le(buf, n);
}

size_t
shim_frame_size(const pa_sample_spec *ss)
{
    size_t sample;

    if (!ss || !ss->channels)
        return 0;
    switch (ss->format) {
    case PA_SAMPLE_U8:
        sample = 1;
        break;
    case PA_SAMPLE_S16LE:
    case PA_SAMPLE_S16BE:
        sample = 2;
        break;
    case PA_SAMPLE_S24LE:
    case PA_SAMPLE_S24BE:
        sample = 3;
        break;
    case PA_SAMPLE_S24_32LE:
    case PA_SAMPLE_S24_32BE:
    case PA_SAMPLE_S32LE:
    case PA_SAMPLE_S32BE:
    case PA_SAMPLE_FLOAT32LE:
    case PA_SAMPLE_FLOAT32BE:
        sample = 4;
        break;
    default:
        return 0;
    }
    return sample * ss->channels;
}

/* An integer sample times g, which stays at the end of its format where it
 * would go beyond it. */
static int32_t
scaled(int32_t sample, float g, int bits)
{
    const double end = (double)(1U << (bits - 1)), x = (double)sample * g;

    if (x >= end - 1)
        return (int32_t)(end - 1);
    if (x <= -end)
        return (int32_t)-end;
    return (int32_t)lrint(x);
}

static void
scale_sample(void *buf, size_t at, pa_sample_format_t format, float g)
{
    uint16_t *half = buf;
    uint32_t *word = buf;
    union {
        uint32_t bits;
        float value;
    } f;

    switch (format) {
    case PA_SAMPLE_S16LE:
        half[at] = htole16((uint16_t)scaled((int16_t)le16toh(half[at]), g, 16));
        break;
    case PA_SAMPLE_S16BE:
        half[at] = htobe16((uint16_t)scaled((int16_t)be16toh(half[at]), g, 16));
        break;
    case PA_SAMPLE_S24_32LE:
        /* The sign is in the third byte; the fourth one says nothing. */
        word[at] = htole32((uint32_t)scaled((int32_t)(le32toh(word[at]) << 8) >> 8, g, 24));
        break;
    case PA_SAMPLE_S32LE:
        word[at] = htole32((uint32_t)scaled((int32_t)le32toh(word[at]), g, 32));
        break;
    case PA_SAMPLE_FLOAT32BE:
        f.bits = be32toh(word[at]);
        f.value *= g;
        word[at] = htobe32(f.bits);
        break;
    default:
        break;
    }
}

/* Scales each channel by its own g, in every format a stream is carried in
 * (client_format in stream.c). */
static void
scale(void *buf, size_t bytes, const pa_sample_spec *ss, const float *g)
{
    const size_t fs = shim_frame_size(ss), channels = ss->channels;
    size_t frames, i, ch;

    if (fs == 0)
        return;
    frames = bytes / fs;
    if (ss->format == PA_SAMPLE_FLOAT32LE) {
        float *p = buf;

        for (i = 0; i < frames; i++)
            for (ch = 0; ch < channels; ch++)
                p[i * channels + ch] *= g[ch];
        return;
    }
    for (i = 0; i < frames; i++)
        for (ch = 0; ch < channels; ch++)
            if (g[ch] != 1.f)
                scale_sample(buf, i * channels + ch, ss->format, g[ch]);
}

/* A client that counts its volume in 16 bits, as Soloist does, has 65535 for
 * full, one short of PA_VOLUME_NORM. That step is not heard, but taken as a
 * gain it changes every sample of a track that is to come out as it is. */
static float
volume_gain(pa_volume_t v)
{
    return v == PA_VOLUME_NORM - 1 ? 1.f : (float)v / (float)PA_VOLUME_NORM;
}

/* The client's volume and the trim, in one step: an integer sample that the
 * one takes beyond the end of its format may be brought back by the other. */
void
shim_apply_gain(void *buf, size_t bytes, const pa_volume_t *vol,
                const pa_sample_spec *ss)
{
    const float trim = shim_trim_gain();
    float g[PA_CHANNELS_MAX];
    size_t ch;

    if (shim_external_volume())
        vol = NULL;
    if ((!vol && trim == 1.f) || !buf || !ss || ss->channels > PA_CHANNELS_MAX)
        return;
    for (ch = 0; ch < ss->channels; ch++)
        g[ch] = vol ? volume_gain(vol[ch]) * trim : trim;
    scale(buf, bytes, ss, g);
}

SHIM_EXPORT
size_t
pa_frame_size(const pa_sample_spec *spec)
{
    shim_api_hot("pa_frame_size");
    return shim_frame_size(spec);
}

SHIM_EXPORT
pa_usec_t
pa_bytes_to_usec(uint64_t length, const pa_sample_spec *spec)
{
    size_t fs = shim_frame_size(spec);

    shim_api_hot("pa_bytes_to_usec");
    if (!spec || !spec->rate || fs == 0)
        return 0;
    return (pa_usec_t)(length * 1000000ULL / (fs * (uint64_t)spec->rate));
}

SHIM_EXPORT
size_t
pa_usec_to_bytes(pa_usec_t t, const pa_sample_spec *spec)
{
    size_t fs = shim_frame_size(spec);

    shim_api_hot("pa_usec_to_bytes");
    if (!spec || !spec->rate || fs == 0)
        return 0;
    return (size_t)((uint64_t)t * spec->rate / 1000000ULL) * fs;
}

SHIM_EXPORT
struct timeval *
pa_gettimeofday(struct timeval *tv)
{
    shim_api_hot("pa_gettimeofday");
    gettimeofday(tv, NULL);
    return tv;
}

SHIM_EXPORT
pa_usec_t
pa_timeval_diff(const struct timeval *a, const struct timeval *b)
{
    const struct timeval *hi = a, *lo = b;

    shim_api_hot("pa_timeval_diff");
    if (a->tv_sec < b->tv_sec ||
        (a->tv_sec == b->tv_sec && a->tv_usec < b->tv_usec)) {
        hi = b;
        lo = a;
    }
    return (pa_usec_t)(hi->tv_sec - lo->tv_sec) * 1000000ULL +
           (pa_usec_t)(hi->tv_usec - lo->tv_usec);
}

SHIM_EXPORT
pa_cvolume *
pa_cvolume_set(pa_cvolume *a, unsigned channels, pa_volume_t v)
{
    unsigned i;

    shim_api_hot("pa_cvolume_set");
    if (!a)
        return NULL;
    if (channels > PA_CHANNELS_MAX)
        channels = PA_CHANNELS_MAX;
    if (v > PA_VOLUME_MAX)
        v = PA_VOLUME_MAX;
    a->channels = (uint8_t)channels;
    for (i = 0; i < channels; i++)
        a->values[i] = v;
    return a;
}

SHIM_EXPORT
pa_volume_t
pa_cvolume_avg(const pa_cvolume *a)
{
    unsigned i;
    uint64_t s = 0;

    shim_api_hot("pa_cvolume_avg");
    if (!a || !a->channels || a->channels > PA_CHANNELS_MAX)
        return PA_VOLUME_MUTED;
    for (i = 0; i < a->channels; i++)
        s += a->values[i];
    return (pa_volume_t)(s / a->channels);
}

SHIM_EXPORT
const char *
pa_strerror(int error)
{
    static const char *const texts[PA_ERR_MAX] = {
        [PA_OK] = "OK",
        [PA_ERR_ACCESS] = "No permission",
        [PA_ERR_COMMAND] = "Command not known",
        [PA_ERR_INVALID] = "Argument not valid",
        [PA_ERR_EXIST] = "Exists already",
        [PA_ERR_NOENTITY] = "Does not exist",
        [PA_ERR_CONNECTIONREFUSED] = "Connection refused",
        [PA_ERR_PROTOCOL] = "Protocol violated",
        [PA_ERR_TIMEOUT] = "Timed out",
        [PA_ERR_AUTHKEY] = "No authentication key",
        [PA_ERR_INTERNAL] = "Internal error",
        [PA_ERR_CONNECTIONTERMINATED] = "Connection ended",
        [PA_ERR_KILLED] = "Killed by another",
        [PA_ERR_INVALIDSERVER] = "Server not valid",
        [PA_ERR_MODINITFAILED] = "Module did not start",
        [PA_ERR_BADSTATE] = "Not possible in this state",
        [PA_ERR_NODATA] = "No data yet",
        [PA_ERR_VERSION] = "Protocol version not supported",
        [PA_ERR_TOOLARGE] = "Too large",
        [PA_ERR_NOTSUPPORTED] = "Not supported",
        [PA_ERR_UNKNOWN] = "Error not known",
        [PA_ERR_NOEXTENSION] = "No such extension",
        [PA_ERR_OBSOLETE] = "No longer supported",
        [PA_ERR_NOTIMPLEMENTED] = "Not implemented",
        [PA_ERR_FORKED] = "Not possible in a forked process",
        [PA_ERR_IO] = "Input or output failed",
        [PA_ERR_BUSY] = "Device busy",
    };

    shim_api_hot("pa_strerror");
    /* Calls return an error as a negative number. */
    if (error < 0 && error > -PA_ERR_MAX)
        error = -error;
    /* A PulseAudio library has no text for a number that is no error; a
     * client that writes it all the same is not ended by it here. */
    if (error < 0 || error >= PA_ERR_MAX)
        error = PA_ERR_UNKNOWN;
    return texts[error];
}

SHIM_EXPORT
pa_proplist *
pa_proplist_new(void)
{
    shim_api("pa_proplist_new");
    return calloc(1, sizeof(pa_proplist));
}

SHIM_EXPORT
void
pa_proplist_free(pa_proplist *p)
{
    size_t i;

    if (!p)
        return;
    shim_api("pa_proplist_free");
    for (i = 0; i < p->n; i++) {
        free(p->k[i]);
        free(p->v[i]);
    }
    free(p->k);
    free(p->v);
    free(p);
}

SHIM_EXPORT
int
pa_proplist_sets(pa_proplist *p, const char *key, const char *value)
{
    char **more, *k, *v;

    shim_api("pa_proplist_sets");
    if (!p || !key)
        return -1;
    more = realloc(p->k, (p->n + 1) * sizeof(char *));
    if (!more)
        return -1;
    p->k = more;
    more = realloc(p->v, (p->n + 1) * sizeof(char *));
    if (!more)
        return -1;
    p->v = more;
    k = strdup(key);
    v = strdup(value ? value : "");
    if (!k || !v) {
        free(k);
        free(v);
        return -1;
    }
    p->k[p->n] = k;
    p->v[p->n] = v;
    p->n++;
    return 0;
}

SHIM_EXPORT
pa_operation_state_t
pa_operation_get_state(pa_operation *o)
{
    shim_api_hot("pa_operation_get_state");
    return o ? o->state : PA_OPERATION_DONE;
}

SHIM_EXPORT
void
pa_operation_unref(pa_operation *o)
{
    if (!o)
        return;
    shim_api_hot("pa_operation_unref");
    /* By the client without the lock, maybe, and by the loop meanwhile. */
    if (__atomic_sub_fetch(&o->ref, 1, __ATOMIC_ACQ_REL) > 0)
        return;
    free(o);
}

/* NULL when there is no memory for it, and the context has the reason. */
pa_operation *
shim_op_new(pa_context *c, void (*run)(pa_operation *))
{
    pa_operation *op = calloc(1, sizeof(*op));

    if (!op) {
        c->error = PA_ERR_INTERNAL;
        return NULL;
    }
    op->ref = 1;
    op->state = PA_OPERATION_RUNNING;
    op->api = c->api;
    op->run = run;
    return op;
}

void
shim_op_done(pa_operation *op)
{
    op->state = PA_OPERATION_DONE;
    pa_operation_unref(op);
}
