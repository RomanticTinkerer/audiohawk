/*
 * pipewire_eq.c against a fake PipeWire: the calls that would reach a server are
 * replaced by macros, so this never touches the real audio setup.
 */
#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <pipewire/filter.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>
#include <spa/utils/result.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static float spk;           /* what the server holds for the active route */
static bool lost;           /* set_param dies before the server gets it */
static bool file_at_set;
static int binds, destroys, meta_writes, seqs;
static char target[256];    /* stream id -> has a target.object */
static char undo[700];
static void (*on_wait)(void);
static struct { void *owner; int seq; } sent[64];
static int n_sent;

static int fake_set_param(const struct spa_pod *pod);
static int fake_sync(void *owner);
static void fake_wait(void *loop);
static void fake_meta(uint32_t id, const char *key, const char *value);

#define pw_init(argc, argv) ((void)0)
#define pw_thread_loop_new(name, props) ((struct pw_thread_loop *)0)
#define pw_thread_loop_wait(loop) fake_wait(loop)
#define pw_thread_loop_signal(loop, wait) ((void)0)
#define pw_thread_loop_lock(loop) ((void)++*(int *)(loop)) /* the loop is a lock counter */
#define pw_thread_loop_unlock(loop) ((void)0)
#define pw_filter_get_dsp_buffer(port, n) ((void *)(port))
#define pw_proxy_destroy(p) (destroys++, free(p))
#define pw_proxy_add_object_listener(p, hook, events, data) ((void)0)
#define spa_hook_remove(hook) ((void)0)
#undef pw_registry_bind
#define pw_registry_bind(r, id, type, version, size) (binds++, calloc(1, 64))
#undef pw_device_set_param
#define pw_device_set_param(d, id, flags, pod) fake_set_param(pod)
#undef pw_device_subscribe_params
#define pw_device_subscribe_params(d, ids, n) ((void)(ids))
#undef pw_core_sync
#define pw_core_sync(core, id, seq) fake_sync(core)
#undef pw_metadata_set_property
#define pw_metadata_set_property(m, id, key, type, value) fake_meta(id, key, value)
#undef pw_metadata_add_listener
#define pw_metadata_add_listener(m, hook, events, data) ((void)0)
#define pthread_create(thread, attr, fn, arg) 1 /* no recover thread on its own */

#include "../src/core/pipewire_eq.c"
#undef pthread_create

static int fake_set_param(const struct spa_pod *pod)
{
    const struct spa_pod_prop *p = spa_pod_find_prop(pod, NULL, SPA_PARAM_ROUTE_props);
    const struct spa_pod_prop *v = spa_pod_find_prop(&p->value, NULL, SPA_PROP_channelVolumes);
    uint32_t n;
    const float *vols = spa_pod_get_array(&v->value, &n);
    file_at_set = access(undo, F_OK) == 0;
    if (!lost)
        spk = vols[0];
    return 0;
}

static int fake_sync(void *owner)
{
    if (n_sent < 64) {
        sent[n_sent].owner = owner;
        sent[n_sent++].seq = ++seqs;
    }
    return seqs;
}

/* The server answers every sync this instance has outstanding. */
static void ack(AhPipewireEq *eq)
{
    int w = 0;
    const int n = n_sent;
    for (int i = 0; i < n; ++i) {
        if (sent[i].owner == eq)
            on_core_done(eq, PW_ID_CORE, sent[i].seq);
        else
            sent[w++] = sent[i];
    }
    n_sent = w;
}

static AhPipewireEq *waiting;
static void fake_wait(void *loop)
{
    (void)loop;
    void (*hook)(void) = on_wait;
    on_wait = NULL;
    if (hook)
        hook();
    ack(waiting);
}

static void fake_meta(uint32_t id, const char *key, const char *value)
{
    meta_writes++;
    if (strcmp(key, "target.object") == 0 && id < sizeof(target))
        target[id] = value != NULL;
}

static int failures;
static void check(const char *what, float got, float want)
{
    const bool ok = fabsf(got - want) < 1e-4f;
    printf("%s %s: %.3f (should be %.3f)\n", ok ? "ok  " : "FAIL", what, got, want);
    failures += !ok;
}

static void route_event(AhPipewireEq *eq, int idx, float vol)
{
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod_frame f[2];
    const float v[2] = { vol, vol };
    spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
    spa_pod_builder_add(&b, SPA_PARAM_ROUTE_index, SPA_POD_Int(idx),
                        SPA_PARAM_ROUTE_direction, SPA_POD_Id(SPA_DIRECTION_OUTPUT),
                        SPA_PARAM_ROUTE_device, SPA_POD_Int(0),
                        SPA_PARAM_ROUTE_name,
                        /* UCM style, spaces included */
                        SPA_POD_String(idx == 1 ? "[Out] Speaker" : "[Out] Headphones"), 0);
    spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
    spa_pod_builder_push_object(&b, &f[1], SPA_TYPE_OBJECT_Props, SPA_PARAM_Route);
    spa_pod_builder_prop(&b, SPA_PROP_channelVolumes, 0);
    spa_pod_builder_array(&b, sizeof(float), SPA_TYPE_Float, 2, v);
    spa_pod_builder_pop(&b, &f[1]);
    on_hw_param(eq, 0, SPA_PARAM_Route, 0, 0, spa_pod_builder_pop(&b, &f[0]));
}

static void fake_connection(AhPipewireEq *eq)
{
    eq->core = (struct pw_core *)eq; /* tells fake_sync who asked */
    eq->registry = (struct pw_registry *)1;
    waiting = eq;
}

static AhPipewireEq *mk(void)
{
    AhPipewireEq *eq = calloc(1, sizeof(*eq));
    atomic_init(&eq->dsp_busy, -1);
    pthread_mutex_init(&eq->dsp_lock, NULL);
    atomic_init(&eq->sink_gain_l, 1.f);
    atomic_init(&eq->sink_gain_r, 1.f);
    atomic_init(&eq->hw_part, 1.f);
    eq->hw_boost_target = 1.f;
    eq->hw_card_dev = eq->hw_route_idx = -1;
    ah_effects_defaults(&eq->fx);
    rebuild_dsp(eq);
    reset_dsp_state(eq, 48000);
    fake_connection(eq);
    return eq;
}

static void add_hw_node(AhPipewireEq *eq)
{
    AhNode *n = &eq->nodes[eq->n_nodes++];
    memset(n, 0, sizeof(*n));
    n->id = 50;
    n->device_id = 40;
    n->has_device_route = true;
    strcpy(n->name, "alsa_output.speakers");
    strcpy(eq->hardware_sink, n->name);
}

/* Speakers at 0.4, AudioHawk on, Volume Boost set but not yet synced. */
static AhPipewireEq *boosted(int boost)
{
    unlink(undo);
    n_sent = 0;
    lost = false;
    AhPipewireEq *eq = mk();
    add_hw_node(eq);
    bind_hardware_sink_locked(eq, 50, false);
    spk = 0.4f;
    route_event(eq, 1, spk);
    eq->enabled = true;
    eq->fx.volume_boost = boost;
    rebuild_dsp(eq);
    return eq;
}

static void disable(AhPipewireEq *eq)
{
    waiting = eq;
    eq->enabled = false;
    teardown_graph(eq);
}

/* The process died. A new one starts on the speakers as the server has them. */
static void restart(const char *what, float want)
{
    n_sent = 0;
    lost = false;
    AhPipewireEq *eq = ah_pw_eq_create(); /* reads hw_boost, finds no loop */
    fake_connection(eq);
    add_hw_node(eq);
    bind_hardware_sink_locked(eq, 50, false);
    route_event(eq, 1, spk);
    check(what, spk, want);
    ack(eq);
    check("  and the undo file is gone", access(undo, F_OK) == 0, 0);
}

static AhPipewireEq *g;
static void hook_link_gone(void) { on_registry_global_remove(g, 900); }
static void hook_disable(void)
{
    g->enabled = false;
    sync_hw_boost_locked(g, 1.f, false);
    destroy_hw_proxy(g);
}

static void test_speaker_volume(void)
{
    AhPipewireEq *eq;

    g = eq = boosted(150);
    atomic_store(&eq->hw_pending, 1.f);
    /* a stream's link to the speakers disappears during the core_sync */
    eq->graph_links[0] = (AhGraphLink){ 900, 7, 50 };
    eq->n_graph_links = 1;
    on_wait = hook_link_gone;
    sync_hw_boost_locked(eq, 1.5f, true);
    check("re-entry: raised once", spk, 0.6f);
    disable(eq);
    check("re-entry: after disable", spk, 0.4f);

    g = eq = boosted(150);
    on_wait = hook_disable;
    sync_hw_boost_locked(eq, 1.5f, true);
    check("disable during sync: speakers", spk, 0.4f);
    check("disable during sync: proxy gone", eq->hw_proxy != NULL, 0);
    ack(eq);
    check("disable during sync: undo file gone", access(undo, F_OK) == 0, 0);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    check("undo file on disk when the raise was sent", file_at_set, 1);
    restart("crash after the raise", 0.4f);

    eq = boosted(200);
    lost = true;
    sync_hw_boost_locked(eq, 2.f, false);
    restart("crash before the raise arrived", 0.4f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 1.5f, false);
    lost = true;
    sync_hw_boost_locked(eq, 2.f, false);
    restart("crash between two raises", 0.4f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    lost = true;
    sync_hw_boost_locked(eq, 1.f, false);
    restart("crash before the restore arrived", 0.4f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    sync_hw_boost_locked(eq, 1.f, false);
    restart("crash after the restore arrived", 0.4f);

    unlink(undo);
    FILE *f = fopen(undo, "w");
    fputs("2.000000\n", f);
    fclose(f);
    spk = 0.8f;
    restart("old one-number undo file", 0.4f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    spk = 0.6f;
    route_event(eq, 1, spk); /* the user turns the raised speakers down */
    disable(eq);
    check("user volume change: after disable", spk, 0.3f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    spk = 0.6f;
    route_event(eq, 1, spk);
    restart("user volume change, then crash", 0.3f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    float saved = spk; /* WirePlumber keeps this per route */
    spk = 0.3f;
    route_event(eq, 2, spk);
    check("headphones raised", spk, 0.6f);
    spk = saved;
    route_event(eq, 1, spk);
    check("back on speakers: not raised twice", spk, 0.8f);
    disable(eq);
    check("back on speakers: after disable", spk, 0.4f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    saved = spk;
    spk = 0.3f;
    route_event(eq, 2, spk);
    disable(eq);
    check("disable on headphones: headphones", spk, 0.3f);
    spk = saved;
    if (eq->hw_proxy)
        route_event(eq, 1, spk);
    check("disable on headphones, then unplug: speakers", spk, 0.4f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    saved = spk;
    spk = 0.3f;
    route_event(eq, 2, spk);
    disable(eq);
    spk = saved; /* quit on headphones, next start on the speakers */
    restart("quit on headphones, restart on speakers", 0.4f);

    eq = boosted(200);
    sync_hw_boost_locked(eq, 2.f, false);
    saved = spk;
    remove_node(eq, 50); /* WirePlumber restart or card profile switch */
    check("node removed: undo file kept", access(undo, F_OK) == 0, 1);
    add_hw_node(eq);
    bind_hardware_sink_locked(eq, 50, false);
    spk = saved;
    route_event(eq, 1, spk);
    check("node removed: not raised twice", spk, 0.8f);
    disable(eq);
    check("node removed: after disable", spk, 0.4f);
}

static void add_metadata(AhPipewireEq *eq, uint32_t id)
{
    struct spa_dict_item mi[] = { { PW_KEY_METADATA_NAME, "default" } };
    struct spa_dict md = SPA_DICT_INIT(mi, 1);
    on_registry_global(eq, id, 0, PW_TYPE_INTERFACE_Metadata, 3, &md);
}

static void node_info(AhPipewireEq *eq, uint32_t id, const char *group)
{
    struct spa_dict_item item[] = { { PW_KEY_NODE_LINK_GROUP, group } };
    struct spa_dict dict = SPA_DICT_INIT(item, group ? 1 : 0);
    struct pw_node_info info = { .id = id, .change_mask = PW_NODE_CHANGE_MASK_PROPS,
                                 .props = &dict };
    on_stream_node_info(eq, &info);
}

static void add_node(AhPipewireEq *eq, uint32_t id, const char *name, const char *mclass)
{
    struct spa_dict_item item[] = { { PW_KEY_NODE_NAME, name },
                                    { PW_KEY_MEDIA_CLASS, mclass } };
    struct spa_dict dict = SPA_DICT_INIT(item, 2);
    add_or_update_node(eq, id, &dict);
}

static void test_routing(void)
{
    AhPipewireEq *eq = mk();
    eq->enabled = true;
    eq->sink_id = 60;
    eq->sink_serial = 600;
    binds = destroys = 0;
    add_metadata(eq, 30);
    add_node(eq, 7, "app", "Stream/Output/Audio");
    node_info(eq, 7, NULL);
    check("stream routed", target[7], 1);
    on_registry_global_remove(eq, 30);
    target[7] = 0; /* the new metadata object starts empty */
    add_metadata(eq, 31);
    check("metadata bound again", eq->metadata != NULL, 1);
    check("old metadata proxy destroyed", destroys, 1);
    check("stream routed again", target[7], 1);

    eq = mk();
    eq->metadata = (struct pw_metadata *)1;
    meta_writes = 0;
    track_output_stream(eq, 7, 70); /* never routed */
    unroute_streams(eq);
    check("metadata writes on a stream we never moved", meta_writes, 0);

    /* A virtual default sink, its playback stream and an ordinary app. Both
     * arrival orders. */
    for (int sink_first = 0; sink_first < 2; ++sink_first) {
        eq = mk();
        eq->enabled = true;
        eq->sink_id = 60;
        eq->sink_serial = 600;
        eq->metadata = (struct pw_metadata *)1;
        strcpy(eq->hardware_sink, "virtual");
        memset(target, 0, sizeof(target));
        add_node(eq, 70, "virtual", "Audio/Sink");
        add_node(eq, 71, "virtual.playback", "Stream/Output/Audio");
        add_node(eq, 72, "app", "Stream/Output/Audio");
        if (sink_first)
            node_info(eq, 70, "g1");
        node_info(eq, 71, "g1");
        node_info(eq, 72, NULL);
        if (!sink_first)
            node_info(eq, 70, "g1");
        check("virtual sink's playback stream left alone", target[71], 0);
        check("other streams still routed", target[72], 1);
        route_streams_to_sink(eq);
        check("still left alone on re-arm", target[71], 0);
    }

    eq = mk();
    binds = destroys = 0;
    /* a name-blocked stream takes a stream slot but no inspect slot */
    add_node(eq, 99, "pwvucontrol-peak-detect", "Stream/Output/Audio");
    for (uint32_t id = 100; id <= 100 + AH_MAX_STREAMS; ++id)
        add_node(eq, id, "app", "Stream/Output/Audio");
    remove_node(eq, 99);
    for (uint32_t id = 100; id <= 100 + AH_MAX_STREAMS; ++id)
        remove_node(eq, id);
    check("inspect proxies left after removing all", binds - destroys, 0);
    const int before = binds;
    add_node(eq, 99 + AH_MAX_STREAMS, "app", "Stream/Output/Audio");
    check("reused id bound again", binds - before, 1);
}

static void test_bad_samples(void)
{
    static float l[256], r[256], ol[256], orr[256];
    AhPipewireEq *eq = mk();
    eq->process_rate = 48000;
    eq->port_in_l = l;
    eq->port_in_r = r;
    eq->port_out_l = ol;
    eq->port_out_r = orr;
    struct spa_io_position pos;
    memset(&pos, 0, sizeof(pos));
    pos.clock.rate.denom = 48000;
    pos.clock.duration = 256;
    l[0] = NAN;
    r[1] = INFINITY;
    on_filter_process(eq, &pos);
    for (int k = 0; k < 2000; ++k) {
        for (int i = 0; i < 256; ++i)
            l[i] = r[i] = 0.3f * sinf(i * 0.1f);
        on_filter_process(eq, &pos);
    }
    int bad = 0;
    for (int i = 0; i < 256; ++i)
        bad += !isfinite(ol[i]) + !isfinite(orr[i]);
    check("non-finite samples 10 s after a NaN and an inf", bad, 0);
}

static void *apply_five_bands(void *arg)
{
    AhEqBand b[5] = { 0 };
    for (int i = 0; i < 5; ++i)
        b[i].freq_hz = 100.f * (i + 1);
    ah_pw_eq_apply_bands(arg, b, 5);
    return NULL;
}

static void test_threads(void)
{
    /* The process callback redesigns from these under dsp_lock. */
    AhPipewireEq *eq = mk();
    eq->core = NULL;
    pthread_t t;
    pthread_mutex_lock(&eq->dsp_lock);
    pthread_create(&t, NULL, apply_five_bands, eq);
    usleep(100000);
    check("bands untouched while dsp_lock is held", eq->n_bands, 0);
    pthread_mutex_unlock(&eq->dsp_lock);
    pthread_join(t, NULL);
    check("bands applied once it is free", eq->n_bands, 5);

    /* The recover thread: one instance with a recover already running, one
     * that is off, still owes a raise and lost its speakers for a moment. */
    static int busy_locks, owing_locks;
    AhPipewireEq *busy = mk();
    busy->loop = (struct pw_thread_loop *)&busy_locks;
    busy->want_enabled = true;
    atomic_store(&busy->recover_busy, true);

    AhPipewireEq *owing = boosted(200);
    sync_hw_boost_locked(owing, 2.f, false);
    remove_node(owing, 50);
    add_hw_node(owing);
    owing->enabled = false;
    owing->loop = (struct pw_thread_loop *)&owing_locks;

    pthread_t a, b;
    pthread_create(&a, NULL, recover_main, busy);
    pthread_create(&b, NULL, recover_main, owing);
    usleep(2500000); /* it wakes every 2 s */
    atomic_store(&busy->shutting_down, true);
    atomic_store(&owing->shutting_down, true);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    check("loop touched during another thread's recover", busy_locks, 0);
    check("off but owing: speakers watched again", owing->hw_proxy != NULL, 1);
}

int main(void)
{
    char dir[] = "/tmp/audiohawk-test-XXXXXX";
    if (!mkdtemp(dir))
        return 1;
    setenv("XDG_CONFIG_HOME", dir, 1); /* never the user's own hw_boost */
    setenv("PIPEWIRE_REMOTE", "audiohawk-test-none", 1);
    snprintf(undo, sizeof(undo), "%s/hw_boost", ah_config_dir());

    test_speaker_volume();
    test_routing();
    test_bad_samples();
    test_threads();

    unlink(undo);
    rmdir(ah_config_dir());
    rmdir(dir);
    printf("%d failed\n", failures);
    return failures != 0;
}
