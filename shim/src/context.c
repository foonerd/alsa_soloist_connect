#include "shim.h"

#include <stdlib.h>
#include <string.h>

/* 0 when there is no memory for it. */
int
shim_context_add_stream(pa_context *c, pa_stream *s)
{
    pa_stream **streams = realloc(c->streams, (size_t)(c->nstreams + 1) * sizeof(*streams));

    if (!streams)
        return 0;
    c->streams = streams;
    c->streams[c->nstreams++] = s;
    return 1;
}

void
shim_context_remove_stream(pa_context *c, pa_stream *s)
{
    int i;

    for (i = 0; i < c->nstreams; i++) {
        if (c->streams[i] == s) {
            memmove(&c->streams[i], &c->streams[i + 1],
                    (size_t)(c->nstreams - i - 1) * sizeof(*c->streams));
            c->nstreams--;
            return;
        }
    }
}

pa_stream *
shim_context_find_stream(pa_context *c, uint32_t idx)
{
    int i;

    for (i = 0; i < c->nstreams; i++)
        if (c->streams[i]->idx == idx)
            return c->streams[i];
    return NULL;
}

static void
context_set_state(pa_context *c, pa_context_state_t st)
{
    if (c->state == st)
        return;
    c->ref++;
    c->state = st;
    if (c->state_cb)
        c->state_cb(c, c->state_cb_userdata);
    shim_context_unref(c);
}

SHIM_EXPORT
pa_context *
pa_context_new(pa_mainloop_api *api, const char *name)
{
    pa_context *c;

    shim_api("pa_context_new");
    if (!shim_own_loop(api)) {
        shim_log("no context: the loop is not one this library made\n");
        return NULL;
    }
    c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->ref = 1;
    c->state = PA_CONTEXT_UNCONNECTED;
    c->api = api;
    c->name = name ? strdup(name) : NULL;
    c->next_idx = 1;
    return c;
}

SHIM_EXPORT
int
pa_context_connect(pa_context *c, const char *server, pa_context_flags_t flags,
                   const pa_spawn_api *api)
{
    (void)server;
    (void)flags;
    (void)api;
    shim_api("pa_context_connect");
    if (shim_forked(c->api)) {
        c->error = PA_ERR_FORKED;
        return -PA_ERR_FORKED;
    }
    /* The client may let go of it, or end it, when it is told. */
    c->ref++;
    context_set_state(c, PA_CONTEXT_CONNECTING);
    if (c->state == PA_CONTEXT_CONNECTING) {
        context_set_state(c, PA_CONTEXT_READY);
        shim_log("context ready\n");
    }
    shim_context_unref(c);
    return 0;
}

SHIM_EXPORT
void
pa_context_disconnect(pa_context *c)
{
    int i, left = c->nstreams;

    shim_api("pa_context_disconnect");
    /* The client is told of each, and may let go of any of them then, and
     * of the context: the next one is looked for anew. */
    c->ref++;
    for (i = 0; i < c->nstreams && left > 0;) {
        pa_stream *s = c->streams[i];

        if (s->state != PA_STREAM_READY) {
            i++;
            continue;
        }
        s->ref++;
        pa_stream_disconnect(s);
        shim_stream_unref(s);
        left--;
        i = 0;
    }
    context_set_state(c, PA_CONTEXT_TERMINATED);
    shim_context_unref(c);
}

SHIM_EXPORT
int
pa_context_errno(pa_context *c)
{
    shim_api_hot("pa_context_errno");
    return c ? c->error : PA_OK;
}

SHIM_EXPORT
pa_context_state_t
pa_context_get_state(pa_context *c)
{
    shim_api_hot("pa_context_get_state");
    return c ? c->state : PA_CONTEXT_UNCONNECTED;
}

SHIM_EXPORT
void
pa_context_set_state_callback(pa_context *c, pa_context_notify_cb_t cb,
                              void *userdata)
{
    shim_api("pa_context_set_state_callback");
    c->state_cb = cb;
    c->state_cb_userdata = userdata;
}

SHIM_EXPORT
void
pa_context_set_subscribe_callback(pa_context *c, pa_context_subscribe_cb_t cb,
                                  void *userdata)
{
    shim_api("pa_context_set_subscribe_callback");
    c->sub_cb = cb;
    c->sub_cb_userdata = userdata;
}

static void
subscribe_run(pa_operation *op)
{
    shim_log("subscribe op done\n");
    if (op->c->sub_cb)
        op->c->sub_cb(op->c, PA_SUBSCRIPTION_EVENT_SINK_INPUT, 0,
                      op->c->sub_cb_userdata);
    if (op->cb)
        ((pa_context_success_cb_t)op->cb)(op->c, 1, op->userdata);
    shim_op_done(op);
}

SHIM_EXPORT
pa_operation *
pa_context_subscribe(pa_context *c, pa_subscription_mask_t m,
                     pa_context_success_cb_t cb, void *userdata)
{
    pa_operation *op = shim_op_new(c->api, subscribe_run);

    shim_api("pa_context_subscribe");
    if (!op)
        return NULL;
    (void)m;
    op->c = c;
    op->cb = (void *)cb;
    op->userdata = userdata;
    return shim_op_launch(op);
}

static void
sink_input_run(pa_operation *op)
{
    pa_sink_input_info info;
    pa_stream *s = shim_context_find_stream(op->c, op->idx);

    memset(&info, 0, sizeof(info));
    info.index = op->idx;
    info.name = "soloist";
    info.owner_module = PA_INVALID_INDEX;
    info.client = PA_INVALID_INDEX;
    info.sink = 0;
    info.sample_spec.format = PA_SAMPLE_FLOAT32LE;
    info.sample_spec.rate = 44100;
    info.sample_spec.channels = 2;
    info.channel_map.channels = 2;
    info.channel_map.map[0] = PA_CHANNEL_POSITION_FRONT_LEFT;
    info.channel_map.map[1] = PA_CHANNEL_POSITION_FRONT_RIGHT;
    info.volume.channels = 2;
    info.volume.values[0] = PA_VOLUME_NORM;
    info.volume.values[1] = PA_VOLUME_NORM;
    if (s) {
        info.sample_spec = s->ss;
        info.corked = s->paused;
        info.volume.channels = s->ss.channels;
        {
            unsigned i;

            for (i = 0; i < s->ss.channels && i < PA_CHANNELS_MAX; i++)
                info.volume.values[i] = s->volume[i];
        }
    }
    if (op->cb)
        ((pa_sink_input_info_cb_t)op->cb)(op->c, &info, 0, op->userdata);
    if (op->cb)
        ((pa_sink_input_info_cb_t)op->cb)(op->c, NULL, 1, op->userdata);
    shim_op_done(op);
}

SHIM_EXPORT
pa_operation *
pa_context_get_sink_input_info(pa_context *c, uint32_t idx,
                               pa_sink_input_info_cb_t cb, void *userdata)
{
    pa_operation *op = shim_op_new(c->api, sink_input_run);

    shim_api("pa_context_get_sink_input_info");
    if (!op)
        return NULL;
    op->c = c;
    op->idx = idx;
    op->cb = (void *)cb;
    op->userdata = userdata;
    return shim_op_launch(op);
}

static void
set_volume_run(pa_operation *op)
{
    pa_stream *s = shim_context_find_stream(op->c, op->idx);
    unsigned i;

    if (s) {
        const pa_volume_t before = s->volume[0];

        for (i = 0; i < op->volume.channels && i < PA_CHANNELS_MAX; i++)
            s->volume[i] = op->volume.values[i];
        if (s->volume[0] != before)
            shim_log("volume %u of %u%s\n", s->volume[0], PA_VOLUME_NORM,
                     shim_external_volume() ? ", left to the mixer" : "");
    }
    if (op->cb)
        ((pa_context_success_cb_t)op->cb)(op->c, 1, op->userdata);
    shim_op_done(op);
}

SHIM_EXPORT
pa_operation *
pa_context_set_sink_input_volume(pa_context *c, uint32_t idx,
                                 const pa_cvolume *v,
                                 pa_context_success_cb_t cb, void *userdata)
{
    pa_operation *op = shim_op_new(c->api, set_volume_run);

    shim_api("pa_context_set_sink_input_volume");
    if (!op)
        return NULL;
    op->c = c;
    op->idx = idx;
    if (v)
        op->volume = *v;
    op->cb = (void *)cb;
    op->userdata = userdata;
    return shim_op_launch(op);
}

void
shim_context_unref(pa_context *c)
{
    if (--c->ref > 0)
        return;
    free(c->name);
    free(c->streams);
    free(c);
}

SHIM_EXPORT
void
pa_context_unref(pa_context *c)
{
    if (!c)
        return;
    shim_api_hot("pa_context_unref");
    shim_context_unref(c);
}
