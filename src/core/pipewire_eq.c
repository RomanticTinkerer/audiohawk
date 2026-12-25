/*
 * PipeWire equalizer path modeled on EasyEffects:
 *   Stream/Output/Audio  --(metadata target.*)-->  audiohawk.eq
 *   audiohawk.eq monitors → pw_filter (EQ + FX) → hardware sink
 *
 * Never become default.audio.sink (priority.session=0). WirePlumber moves
 * streams when we set target.node / target.object on the default metadata.
 */

#include "audiohawk/pipewire_eq.h"
#include "audiohawk/advanced.h"
#include "audiohawk/config.h"
#include "audiohawk/dsp.h"
#include "audiohawk/effects.h"
#include "audiohawk/pitch.h"
#include "audiohawk/spatial.h"

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <pipewire/filter.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>
#include <spa/utils/result.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define AH_NODE_NAME "audiohawk.eq"
#define AH_FILTER_NAME "audiohawk.eq.filter"
#define AH_NODE_GROUP "ah_sink_group"
#define AH_MAX_PORTS 512
#define AH_MAX_NODES 256
#define AH_MAX_LINKS 16
#define AH_MAX_STREAMS 128
#define AH_MAX_GRAPH_LINKS 512
#define AH_MAX_OWED 16

/* Fixed slots after the EQ bands: bass HP, shelf, punch, cut, mid, treble. */
#define AH_TONE_SLOTS 6
#define AH_CHAIN_MAX (AH_EQ_BANDS_MAX + AH_TONE_SLOTS)

typedef struct {
    uint32_t rate;
    int n_chain;
    AhBiquad chain[AH_CHAIN_MAX]; /* EQ bands then tone slots, stereo */
    AhBiquad bass_lp;             /* harmonic blend source */
    AhBiquad dlg[2];              /* dialogue lift + scoop, mid channel only */
    bool dlg_on;
    bool lev_on;
    float harm;
    AhSpatialParams spatial;
    float pre_gain;    /* auto preamp: cancels the peak boost of the whole chain */
    float volume_gain; /* Volume Boost the speakers can't give, caught by the limiter */
    float k_det, k_dn, k_up, k_s;
    int pitch;
} AhDspBank;

typedef struct {
    uint32_t id;
    uint32_t node_id;
    uint32_t port_id;
    char name[64];
    char channel[32];
    char direction[8]; /* "in" / "out" */
    bool monitor;
} AhPort;

typedef struct {
    uint32_t id;
    uint64_t serial;
    char name[256];
    char media_class[64];
    int priority;
    uint32_t device_id;
    int card_profile_device;
    bool has_device_route;
    char link_group[128]; /* virtual sinks: shared with their playback stream */
} AhNode;

typedef struct {
    uint32_t id;
    uint64_t serial;
    bool route;     /* false = blocklisted / pinned elsewhere */
    bool inspected; /* false while waiting for initial pw_node_info */
    bool wait_sink; /* pin seen before we knew the hardware sink name */
    bool moved;     /* we wrote its target metadata, so we have to clear it */
    char target[256];
    char link_group[128];
} AhStream;

/* Registry globals omit target.object / stream.capture.sink. Bind the node
 * so the first pw_node_info carries the real props. Holes, never compacted:
 * spa_hook addresses must stay put while the listener is live. */
typedef struct {
    uint32_t id;
    struct pw_proxy *proxy;
    struct spa_hook hook;
} AhStreamInspect;

typedef struct {
    uint32_t id;
    uint32_t out_node;
    uint32_t in_node;
} AhGraphLink;

/* A Smart Boost raise the speakers may still hold, one per device route. It
 * stays, in memory and in the hw_boost file, until the server has taken the
 * volume back down. */
typedef struct {
    float part;    /* share they were raised by (<= 1 = free slot) */
    float prev;    /* share before the change in flight */
    float base;    /* the user's own volume, loudest channel (0 = unknown) */
    int seq;       /* restore sent; forget once the server answers this sync */
    char key[192]; /* device.name/route ("" = any, from an old hw_boost file) */
} AhOwed;

struct AhPipewireEq {
    bool enabled;      /* graph currently armed */
    bool want_enabled; /* user intent — survives disconnect / suspend */
    bool eq_active;    /* graphic EQ gains applied */
    int n_bands;
    AhEqBand bands[AH_EQ_BANDS_MAX];
    AhEffectsState fx;
    AhAdvancedState adv_state;
    AhAdvancedEngine *adv;
    char last_error[256];

    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook core_listener;
    struct spa_hook registry_listener;

    struct pw_metadata *metadata;
    uint32_t metadata_id;
    struct spa_hook metadata_listener;
    bool have_metadata;

    struct pw_proxy *sink_proxy;
    struct spa_hook sink_listener;
    float sink_vol[2];
    bool sink_mute;
    _Atomic float sink_gain_l;
    _Atomic float sink_gain_r;
    uint32_t sink_id;
    uint64_t sink_serial;

    struct pw_filter *filter;
    struct spa_hook filter_listener;
    void *port_in_l;
    void *port_in_r;
    void *port_out_l;
    void *port_out_r;
    uint32_t filter_id;
    bool filter_connected;

    struct pw_proxy *links[AH_MAX_LINKS];
    int n_links;

    AhPort ports[AH_MAX_PORTS];
    int n_ports;
    AhNode nodes[AH_MAX_NODES];
    int n_nodes;
    AhStream streams[AH_MAX_STREAMS];
    int n_streams;
    AhStreamInspect inspect[AH_MAX_STREAMS];
    AhGraphLink graph_links[AH_MAX_GRAPH_LINKS];
    int n_graph_links;

    char default_sink[256];
    char hardware_sink[256];
    uint32_t hardware_sink_id;

    struct pw_proxy *hw_proxy;
    struct spa_hook hw_listener;
    uint32_t hw_node_id;
    uint32_t hw_dev_id;
    int hw_card_dev;
    int32_t hw_route_idx;
    float hw_vol[SPA_AUDIO_MAX_CHANNELS];
    uint32_t hw_n_vols;
    bool hw_vol_valid;
    _Atomic float hw_part;
    /* A raise waiting for streams to leave the speakers (0 = none). The digital
     * share already counts it, so landing it can't overshoot. */
    _Atomic float hw_pending;
    double hw_wait_since;
    float hw_boost_target;
    char hw_dev_name[128];
    char hw_key[192]; /* of the route the speakers are on now */
    AhOwed owed[AH_MAX_OWED];

    /* Double-buffered coeffs; dsp_lock serializes writers, busy guards the RT read. */
    AhDspBank banks[2];
    atomic_int dsp_idx;
    atomic_int dsp_busy;
    pthread_mutex_t dsp_lock;
    AhBiquadMem mem[2][AH_CHAIN_MAX];
    AhBiquadMem lp_mem[2];
    AhBiquadMem dlg_mem[2];
    AhSpatialState spatial;
    AhPitchState pitch;
    AhLimiter lim;
    float pre_g, vol_g, lev_g, lev_ms;
    float sink_g_l, sink_g_r;

    uint32_t process_rate;

    int sync_seq;
    int pending_res;

    atomic_bool disconnected;
    atomic_bool shutting_down;
    atomic_bool recover_busy;
    pthread_t recover_thread;
    bool recover_started;
};

/* ---------- helpers ---------- */

const char *ah_pw_eq_node_name(void)
{
    return AH_NODE_NAME;
}

const char *ah_pw_eq_last_error(const AhPipewireEq *eq)
{
    return eq ? eq->last_error : "null eq";
}

static void set_err(AhPipewireEq *eq, const char *msg)
{
    snprintf(eq->last_error, sizeof(eq->last_error), "%s", msg ? msg : "unknown");
}

/* ---------- Smart Boost undo ledger ---------- */

static bool owes(const AhPipewireEq *eq)
{
    for (int i = 0; i < AH_MAX_OWED; ++i) {
        if (eq->owed[i].part > 1.f)
            return true;
    }
    return false;
}

static void owed_path(char *path, size_t n)
{
    snprintf(path, n, "%s/hw_boost", ah_config_dir());
}

static bool owed_save(const AhPipewireEq *eq)
{
    char path[640];
    owed_path(path, sizeof(path));
    if (!owes(eq))
        return unlink(path) == 0 || errno == ENOENT;
    FILE *f = ah_save_open(path);
    if (!f)
        return false;
    for (int i = 0; i < AH_MAX_OWED; ++i) {
        const AhOwed *o = &eq->owed[i];
        if (o->part > 1.f)
            fprintf(f, "%.9g %.9g %.9g %s\n", o->part, o->prev, o->base, o->key);
    }
    return ah_save_close(f, path) == 0;
}

/* Old files hold the share alone: base 0 and no key. */
static void owed_load(AhPipewireEq *eq)
{
    char path[640], line[320];
    owed_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    int n = 0;
    while (n < AH_MAX_OWED && fgets(line, sizeof(line), f)) {
        AhOwed o = {0};
        /* The key is the rest of the line: UCM route names have spaces. */
        const int got = sscanf(line, "%f %f %f %191[^\n]", &o.part, &o.prev, &o.base, o.key);
        if (got == 1)
            o.prev = o.part;
        else if (got < 3)
            continue;
        if (o.part > 1.f && o.part <= 2.f && o.prev >= 1.f && o.prev <= 2.f &&
            o.base >= 0.f && o.base <= 10.f)
            eq->owed[n++] = o;
    }
    fclose(f);
}

static AhOwed *find_owed(AhPipewireEq *eq, const char *key)
{
    AhOwed *any = NULL;
    for (int i = 0; i < AH_MAX_OWED; ++i) {
        AhOwed *o = &eq->owed[i];
        if (o->part <= 1.f)
            continue;
        if (strcmp(o->key, key) == 0)
            return o;
        if (!o->key[0])
            any = o;
    }
    return any;
}

/* Writes down what the current route is raised by; part <= 1 forgets it.
 * False when that could not be put on disk. */
static bool owe(AhPipewireEq *eq, float part, float prev, float base)
{
    AhOwed *o = find_owed(eq, eq->hw_key);
    for (int i = 0; !o && part > 1.f && i < AH_MAX_OWED; ++i) {
        if (eq->owed[i].part <= 1.f)
            o = &eq->owed[i];
    }
    if (!o)
        return part <= 1.f;
    *o = (AhOwed){ .part = part, .prev = prev > 1.f ? prev : 1.f, .base = base };
    snprintf(o->key, sizeof(o->key), "%s", eq->hw_key);
    return owed_save(eq);
}

static bool vol_near(float a, float b)
{
    return fabsf(a - b) <= 0.002f * b + 1e-6f;
}

/* Which of the volumes we may have left there do the speakers hold? Anything
 * else is the user's own change on top of the raise. */
static float owed_share(const AhOwed *o, float vol)
{
    if (vol_near(vol, o->base))
        return 1.f;
    if (vol_near(vol, o->base * o->prev))
        return o->prev;
    return o->part;
}

static void on_core_done(void *data, uint32_t id, int seq)
{
    AhPipewireEq *eq = data;
    (void)id;
    /* The server has the restore now, so that raise is paid back. */
    bool paid = false;
    for (int i = 0; i < AH_MAX_OWED; ++i) {
        if (eq->owed[i].seq && eq->owed[i].seq == seq) {
            eq->owed[i] = (AhOwed){0};
            paid = true;
        }
    }
    if (paid)
        owed_save(eq);
    if ((int)seq == eq->sync_seq)
        pw_thread_loop_signal(eq->loop, false);
}

static void mark_disconnected(AhPipewireEq *eq, const char *why)
{
    if (atomic_exchange(&eq->disconnected, true))
        return;
    eq->enabled = false;
    set_err(eq, why && why[0] ? why : "PipeWire connection lost");
    if (eq->loop)
        pw_thread_loop_signal(eq->loop, false);
}

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    AhPipewireEq *eq = data;
    (void)seq;
    eq->pending_res = res;
    set_err(eq, message ? message : spa_strerror(res));
    /* Core connection died (common after suspend/resume or PW restart). */
    if (id == PW_ID_CORE)
        mark_disconnected(eq, message ? message : "PipeWire core error");
    if (eq->loop)
        pw_thread_loop_signal(eq->loop, false);
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_core_done,
    .error = on_core_error,
};

static int core_sync(AhPipewireEq *eq)
{
    if (!eq->core || atomic_load(&eq->disconnected))
        return -EPIPE;
    eq->pending_res = 0;
    eq->sync_seq = pw_core_sync(eq->core, PW_ID_CORE, 0);
    pw_thread_loop_wait(eq->loop);
    if (atomic_load(&eq->disconnected))
        return -EPIPE;
    return eq->pending_res;
}

/* ---------- DSP banks ---------- */

static float soft_saturate(float x)
{
    /* Used only for bass harmonics — keep light so punch stays sharp. */
    if (x > 1.35f)
        x = 1.35f;
    if (x < -1.35f)
        x = -1.35f;
    return x - (x * x * x) * (1.f / 9.f);
}

static float tc(double sec, uint32_t rate)
{
    return (float)(1.0 - exp(-1.0 / (sec * rate)));
}

/* Snaps once float rounding stalls the step, so unity really lands on 1.0. */
static float glide(float g, float target, float k)
{
    const float n = g + (target - g) * k;
    return (n == g || fabsf(target - n) < 1e-6f) ? target : n;
}

static float fx_boost_ratio(const AhEffectsState *fx)
{
    float b = fx->volume_boost / 100.f;
    return b < 1.f ? 1.f : (b > 2.f ? 2.f : b);
}

static void rebuild_dsp_locked(AhPipewireEq *eq, uint32_t rate)
{
    AhEffectsState fx = eq->fx;
    ah_effects_clamp(&fx);

    const int wi = ah_ui_slot(&eq->dsp_idx, &eq->dsp_busy);
    AhDspBank *b = &eq->banks[wi];
    memset(b, 0, sizeof(*b));
    b->rate = rate;

    int nb = eq->n_bands > 0 ? eq->n_bands : 10;
    if (nb > AH_EQ_BANDS_MAX)
        nb = AH_EQ_BANDS_MAX;
    b->n_chain = nb + AH_TONE_SLOTS;
    for (int i = 0; i < b->n_chain; ++i)
        ah_bq_unity(&b->chain[i]);
    if (eq->eq_active)
        ah_geq_design(eq->bands, nb, rate, b->chain);

    AhBiquad *t = b->chain + nb; /* 0 HP, 1 shelf, 2 punch, 3 cut, 4 mid, 5 treble */
    const double bass = fx.bass_enhancer ? fx.bass_level / 100.0 : 0.0;
    const double mid = fx.mid_enhancer ? fx.mid_level / 100.0 : 0.0;
    const double treble = fx.treble_enhancer ? fx.treble_level / 100.0 : 0.0;
    const double dlg = fx.dialogue_enhancer ? fx.dialogue_strength / 10.0 : 0.0;

    if (bass > 0.01) {
        /* Subsonic guard so the shelf spends headroom on audible bass, not rumble. */
        ah_bq_highpass(&t[0], 18.0, 0.707, rate);
        switch (fx.bass_curve) {
        case AH_BASS_CURVE_SUB_BOOST:
            ah_bq_lowshelf(&t[1], 50.0, 0.707, 9.0 * bass, rate);
            b->harm = (float)(0.08 * bass);
            break;
        case AH_BASS_CURVE_PUNCH:
            ah_bq_peaking(&t[2], 90.0, 1.2, 7.0 * bass, rate);
            ah_bq_peaking(&t[3], 300.0, 1.0, -2.0 * bass, rate);
            b->harm = (float)(0.05 * bass);
            break;
        case AH_BASS_CURVE_BALANCED:
        default:
            ah_bq_lowshelf(&t[1], 90.0, 0.707, 8.0 * bass, rate);
            b->harm = (float)(0.04 * bass);
            break;
        }
        ah_bq_lowpass(&b->bass_lp, 180.0, 0.707, rate);
    }
    if (mid > 0.01)
        ah_bq_peaking(&t[4], 1000.0, 0.7, 4.5 * mid, rate);
    if (treble > 0.01)
        ah_bq_highshelf(&t[5], 8000.0, 0.707, 6.0 * treble, rate);
    b->dlg_on = dlg > 0.01;
    if (b->dlg_on) {
        ah_bq_peaking(&b->dlg[0], 2500.0, 1.0, 6.0 * dlg, rate);
        ah_bq_peaking(&b->dlg[1], 250.0, 0.9, -2.0 * dlg, rate);
    }

    ah_spatial_configure(&b->spatial, rate, fx.surround_virtualizer,
                         fx.surround_amount, fx.surround_bass, fx.surround_treble);

    /* Auto preamp: the loudest point of the summed curve lands at 0 dB. */
    const double top = fmin(20000.0, rate * 0.45);
    double peak = 0.0;
    for (int k = 0; k < 96; ++k) {
        const double f = 20.0 * pow(top / 20.0, k / 95.0);
        double db = 0.0;
        for (int i = 0; i < b->n_chain; ++i)
            db += ah_bq_mag_db(&b->chain[i], f, rate);
        if (b->harm > 0.f)
            db += 20.0 * log10(1.0 + 1.15 * b->harm *
                                         pow(10.0, ah_bq_mag_db(&b->bass_lp, f, rate) / 20.0));
        if (b->dlg_on)
            db += ah_bq_mag_db(&b->dlg[0], f, rate) + ah_bq_mag_db(&b->dlg[1], f, rate);
        if (b->spatial.enabled)
            db += ah_bq_mag_db(&b->spatial.bass, f, rate) +
                  ah_bq_mag_db(&b->spatial.treble, f, rate);
        if (db > peak)
            peak = db;
    }
    b->pre_gain = (float)pow(10.0, -peak / 20.0);

    b->lev_on = fx.volume_leveler;
    b->volume_gain = ah_boost_digital(fx_boost_ratio(&fx),
                                      fmaxf(atomic_load(&eq->hw_part), atomic_load(&eq->hw_pending)),
                                      b->pre_gain);
    b->k_det = tc(0.4, rate);
    b->k_dn = tc(1.0, rate);
    b->k_up = tc(3.0, rate);
    b->k_s = tc(0.02, rate);
    b->pitch = fx.pitch;

    atomic_store(&eq->dsp_idx, wi);
}

static void rebuild_dsp(AhPipewireEq *eq)
{
    pthread_mutex_lock(&eq->dsp_lock);
    rebuild_dsp_locked(eq, eq->process_rate ? eq->process_rate : 48000);
    pthread_mutex_unlock(&eq->dsp_lock);
}

static void reset_dsp_state(AhPipewireEq *eq, uint32_t rate)
{
    memset(eq->mem, 0, sizeof(eq->mem));
    memset(eq->lp_mem, 0, sizeof(eq->lp_mem));
    memset(eq->dlg_mem, 0, sizeof(eq->dlg_mem));
    memset(&eq->spatial, 0, sizeof(eq->spatial));
    ah_pitch_reset(&eq->pitch);
    ah_limiter_init(&eq->lim, rate, 0.f, 1.5f, 60.f, false);
    eq->pre_g = 0.f; /* 20 ms fade-in instead of a start click */
    eq->vol_g = 1.f;
    eq->lev_g = 1.f;
    eq->lev_ms = 0.04f;
    eq->sink_g_l = atomic_load(&eq->sink_gain_l);
    eq->sink_g_r = atomic_load(&eq->sink_gain_r);
    if (eq->adv)
        ah_advanced_reset(eq->adv);
}

/* ---------- registry bookkeeping ---------- */

static AhNode *find_node_id(AhPipewireEq *eq, uint32_t id)
{
    for (int i = 0; i < eq->n_nodes; ++i) {
        if (eq->nodes[i].id == id)
            return &eq->nodes[i];
    }
    return NULL;
}

static AhNode *find_node_name(AhPipewireEq *eq, const char *name)
{
    if (!name || !name[0])
        return NULL;
    for (int i = 0; i < eq->n_nodes; ++i) {
        if (strcmp(eq->nodes[i].name, name) == 0)
            return &eq->nodes[i];
    }
    return NULL;
}

static void remove_ports_for_node(AhPipewireEq *eq, uint32_t node_id)
{
    int w = 0;
    for (int i = 0; i < eq->n_ports; ++i) {
        if (eq->ports[i].node_id != node_id)
            eq->ports[w++] = eq->ports[i];
    }
    eq->n_ports = w;
}

static void sync_hw_boost_locked(AhPipewireEq *eq, float want_b, bool can_sync);
static float hw_boost_want(const AhPipewireEq *eq);
static void destroy_hw_proxy(AhPipewireEq *eq);
static void dlog(const char *fmt, ...);
static void refresh_waiting_stream_routes(AhPipewireEq *eq);
static void destroy_stream_inspect(AhPipewireEq *eq, uint32_t id);
static void set_stream_target(AhPipewireEq *eq, AhStream *s);
static void clear_stream_target(AhPipewireEq *eq, AhStream *s);

static void remove_node(AhPipewireEq *eq, uint32_t id)
{
    remove_ports_for_node(eq, id);
    /* Not only tracked streams: a full stream table can leave a bound proxy behind. */
    destroy_stream_inspect(eq, id);
    for (int i = 0; i < eq->n_nodes; ++i) {
        if (eq->nodes[i].id == id) {
            eq->nodes[i] = eq->nodes[eq->n_nodes - 1];
            eq->n_nodes--;
            break;
        }
    }
    for (int i = 0; i < eq->n_streams; ++i) {
        if (eq->streams[i].id == id) {
            eq->streams[i] = eq->streams[eq->n_streams - 1];
            eq->n_streams--;
            break;
        }
    }
    if (eq->sink_id == id) {
        eq->sink_id = 0;
        eq->sink_serial = 0;
    }
    if (eq->hardware_sink_id == id)
        eq->hardware_sink_id = 0;
    if ((eq->hw_node_id && eq->hw_node_id == id) ||
        (eq->hw_dev_id && eq->hw_dev_id == id)) {
        /* Sink or device vanished; drop proxy so it won't undo onto another sink.
         * What it owes is kept for when the route comes back. */
        destroy_hw_proxy(eq);
    }
}

static bool stream_name_blocked(const struct spa_dict *props)
{
    const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    const char *app_name = spa_dict_lookup(props, PW_KEY_APP_NAME);
    static const char *const blocked_names[] = {
        "pwvucontrol-peak-detect",
        "audiohawk", /* our nodes are audiohawk.eq*, our client audiohawk-gtk */
        NULL,
    };
    for (int i = 0; blocked_names[i]; ++i) {
        if (name && strstr(name, blocked_names[i]))
            return true;
        if (app_name && strstr(app_name, blocked_names[i]))
            return true;
    }
    return false;
}

static const char *stream_pin_target(const struct spa_dict *props)
{
    const char *target = spa_dict_lookup(props, PW_KEY_TARGET_OBJECT);
    if (target && target[0] && strcmp(target, "-1") != 0)
        return target;
    /* Deprecated alias; still set by some clients. */
    target = spa_dict_lookup(props, "node.target");
    if (target && target[0] && strcmp(target, "-1") != 0)
        return target;
    return NULL;
}

static bool sinks_known(const AhPipewireEq *eq)
{
    return eq->hardware_sink[0] || eq->default_sink[0];
}

static bool pin_allows_route(AhPipewireEq *eq, const char *target)
{
    if (!target || !target[0])
        return true;
    if (strcmp(target, AH_NODE_NAME) == 0)
        return true;
    if (eq->hardware_sink[0] && strcmp(target, eq->hardware_sink) == 0)
        return true;
    if (eq->default_sink[0] && strcmp(target, eq->default_sink) == 0)
        return true;

    char *end = NULL;
    unsigned long long serial = strtoull(target, &end, 10);
    if (end && end != target && *end == '\0') {
        if (eq->sink_serial && serial == eq->sink_serial)
            return true;
        AhNode *hw = eq->hardware_sink[0] ? find_node_name(eq, eq->hardware_sink) : NULL;
        if (hw && serial == hw->serial)
            return true;
    }
    return false;
}

/* Everything plays through us except our own nodes (feedback loop), meters, sink
 * monitors and streams pinned to another device. That includes notifications and
 * speech: Smart Boost raises the speakers, so whatever skips us plays up to 2x louder. */
static bool stream_should_route(AhPipewireEq *eq, const struct spa_dict *props)
{
    const char *capture = spa_dict_lookup(props, PW_KEY_STREAM_CAPTURE_SINK);

    if (capture && strcmp(capture, "true") == 0)
        return false;
    if (stream_name_blocked(props))
        return false;
    return pin_allows_route(eq, stream_pin_target(props));
}

static AhStream *find_stream_id(AhPipewireEq *eq, uint32_t id)
{
    for (int i = 0; i < eq->n_streams; ++i) {
        if (eq->streams[i].id == id)
            return &eq->streams[i];
    }
    return NULL;
}

static void track_output_stream(AhPipewireEq *eq, uint32_t id, uint64_t serial)
{
    AhStream *s = find_stream_id(eq, id);
    if (s) {
        s->serial = serial;
        return;
    }
    if (eq->n_streams >= AH_MAX_STREAMS)
        return;
    s = &eq->streams[eq->n_streams++];
    memset(s, 0, sizeof(*s));
    s->id = id;
    s->serial = serial;
}

/* The playback half of the virtual sink we output to: moving it onto us loops. */
static bool loops_back(AhPipewireEq *eq, const AhStream *s)
{
    const AhNode *hw = s->link_group[0] ? find_node_name(eq, eq->hardware_sink) : NULL;
    return hw && strcmp(hw->link_group, s->link_group) == 0;
}

static void apply_stream_route(AhPipewireEq *eq, AhStream *s)
{
    if (!eq->enabled || !eq->sink_id || !eq->sink_serial)
        return;
    const bool want = s->route && !loops_back(eq, s);
    if (want && !s->moved)
        set_stream_target(eq, s);
    else if (!want && s->moved)
        clear_stream_target(eq, s);
}

static void decide_stream_route(AhPipewireEq *eq, AhStream *s, const struct spa_dict *props)
{
    const char *target = stream_pin_target(props);
    snprintf(s->target, sizeof(s->target), "%s", target ? target : "");
    s->inspected = true;
    s->wait_sink = false;
    if (target && !sinks_known(eq) && !stream_name_blocked(props)) {
        const char *capture = spa_dict_lookup(props, PW_KEY_STREAM_CAPTURE_SINK);
        if (!(capture && strcmp(capture, "true") == 0) &&
            strcmp(target, AH_NODE_NAME) != 0) {
            s->route = false;
            s->wait_sink = true;
            dlog("stream %u route=wait target=%s\n", s->id, target);
            return;
        }
    }
    s->route = stream_should_route(eq, props);
    dlog("stream %u route=%s target=%s capture=%s\n", s->id,
         s->route ? "true" : "false", s->target[0] ? s->target : "-",
         spa_dict_lookup(props, PW_KEY_STREAM_CAPTURE_SINK)
             ? spa_dict_lookup(props, PW_KEY_STREAM_CAPTURE_SINK)
             : "-");
    apply_stream_route(eq, s);
    /* A stream we waited to inspect turned out pinned elsewhere; unblock Smart Boost. */
    if (!s->route && eq->enabled && atomic_load(&eq->hw_pending) > 0.f)
        sync_hw_boost_locked(eq, hw_boost_want(eq), false);
}

static void refresh_waiting_stream_routes(AhPipewireEq *eq)
{
    if (!sinks_known(eq))
        return;
    bool unblocked = false;
    for (int i = 0; i < eq->n_streams; ++i) {
        AhStream *s = &eq->streams[i];
        if (!s->wait_sink)
            continue;
        s->wait_sink = false;
        s->route = pin_allows_route(eq, s->target);
        dlog("stream %u route=%s target=%s (sinks known)\n", s->id,
             s->route ? "true" : "false", s->target[0] ? s->target : "-");
        apply_stream_route(eq, s);
        if (!s->route)
            unblocked = true;
    }
    if (unblocked && eq->enabled && atomic_load(&eq->hw_pending) > 0.f)
        sync_hw_boost_locked(eq, hw_boost_want(eq), false);
}

static void destroy_stream_inspect(AhPipewireEq *eq, uint32_t id)
{
    for (int i = 0; i < AH_MAX_STREAMS; ++i) {
        AhStreamInspect *in = &eq->inspect[i];
        if (!in->proxy || in->id != id)
            continue;
        spa_hook_remove(&in->hook);
        memset(&in->hook, 0, sizeof(in->hook));
        pw_proxy_destroy(in->proxy);
        in->proxy = NULL;
        in->id = 0;
        return;
    }
}

static void destroy_all_stream_inspects(AhPipewireEq *eq)
{
    for (int i = 0; i < AH_MAX_STREAMS; ++i) {
        if (eq->inspect[i].proxy)
            destroy_stream_inspect(eq, eq->inspect[i].id);
    }
}

static void on_stream_node_info(void *data, const struct pw_node_info *info)
{
    AhPipewireEq *eq = data;
    if (!info || !info->props)
        return;
    const char *group = spa_dict_lookup(info->props, PW_KEY_NODE_LINK_GROUP);
    AhStream *s = find_stream_id(eq, info->id);
    if (!s) {
        AhNode *n = find_node_id(eq, info->id); /* a virtual sink */
        if (!n || !group)
            return;
        snprintf(n->link_group, sizeof(n->link_group), "%s", group);
        for (int i = 0; i < eq->n_streams; ++i) {
            if (eq->streams[i].moved && loops_back(eq, &eq->streams[i]))
                clear_stream_target(eq, &eq->streams[i]);
        }
        return;
    }
    if (group)
        snprintf(s->link_group, sizeof(s->link_group), "%s", group);
    if (s->inspected && !(info->change_mask & PW_NODE_CHANGE_MASK_PROPS))
        return;
    decide_stream_route(eq, s, info->props);
}

static const struct pw_node_events stream_node_events = {
    PW_VERSION_NODE_EVENTS,
    .info = on_stream_node_info,
};

static bool bind_stream_inspect(AhPipewireEq *eq, uint32_t id)
{
    if (!eq->registry)
        return false;
    for (int i = 0; i < AH_MAX_STREAMS; ++i) {
        if (eq->inspect[i].proxy && eq->inspect[i].id == id)
            return true;
    }
    AhStreamInspect *slot = NULL;
    for (int i = 0; i < AH_MAX_STREAMS; ++i) {
        if (!eq->inspect[i].proxy) {
            slot = &eq->inspect[i];
            break;
        }
    }
    if (!slot)
        return false;
    slot->proxy = pw_registry_bind(eq->registry, id, PW_TYPE_INTERFACE_Node,
                                   PW_VERSION_NODE, 0);
    if (!slot->proxy)
        return false;
    slot->id = id;
    pw_proxy_add_object_listener(slot->proxy, &slot->hook, &stream_node_events, eq);
    return true;
}

static void add_or_update_node(AhPipewireEq *eq, uint32_t id, const struct spa_dict *props)
{
    const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    const char *mclass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    const char *serial_s = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
    const char *prio_s = spa_dict_lookup(props, PW_KEY_PRIORITY_SESSION);
    const char *dev_s = spa_dict_lookup(props, PW_KEY_DEVICE_ID);
    const char *cdev_s = spa_dict_lookup(props, "card.profile.device");
    /* The registry leaves card.profile.device out, but ACP builds the object
     * path from it: "alsa:acp:<card>:<profile device>:playback". */
    const char *path = spa_dict_lookup(props, PW_KEY_OBJECT_PATH);
    if (!cdev_s && path && strncmp(path, "alsa:acp:", 9) == 0) {
        const char *end = strrchr(path, ':');
        const char *start = end;
        while (start > path && start[-1] != ':')
            --start;
        if (end && start < end && start > path + 9)
            cdev_s = start;
    }

    if (!name || !mclass)
        return;

    AhNode *n = find_node_id(eq, id);
    if (!n) {
        if (eq->n_nodes >= AH_MAX_NODES)
            return;
        n = &eq->nodes[eq->n_nodes++];
        memset(n, 0, sizeof(*n));
        n->id = id;
    }

    snprintf(n->name, sizeof(n->name), "%s", name);
    snprintf(n->media_class, sizeof(n->media_class), "%s", mclass);
    n->serial = serial_s ? strtoull(serial_s, NULL, 10) : 0;
    n->priority = prio_s ? atoi(prio_s) : 0;
    n->has_device_route = dev_s && dev_s[0] && cdev_s && cdev_s[0];
    n->device_id = n->has_device_route ? (uint32_t)strtoul(dev_s, NULL, 10) : 0;
    n->card_profile_device = n->has_device_route ? atoi(cdev_s) : -1;
    if (n->device_id == 0)
        n->has_device_route = false;

    if (strcmp(name, AH_NODE_NAME) == 0) {
        eq->sink_id = id;
        eq->sink_serial = n->serial;
    }

    if (strcmp(mclass, "Stream/Output/Audio") == 0) {
        track_output_stream(eq, id, n->serial);
        /* Name is on the registry global; pin/capture are not. Bind for those. */
        if (stream_name_blocked(props)) {
            AhStream *s = find_stream_id(eq, id);
            if (s) {
                s->route = false;
                s->inspected = true;
                dlog("stream %u route=false target=- capture=- (name)\n", id);
            }
        } else if (!bind_stream_inspect(eq, id)) {
            /* Bind failed: registry props still lack the pin, but playback should route. */
            AhStream *s = find_stream_id(eq, id);
            if (s)
                decide_stream_route(eq, s, props);
        }
    } else if (!n->has_device_route && strncmp(mclass, "Audio/Sink", 10) == 0 &&
               strcmp(name, AH_NODE_NAME) != 0) {
        (void)bind_stream_inspect(eq, id); /* for its node.link-group */
    }
}

static void add_port(AhPipewireEq *eq, uint32_t id, const struct spa_dict *props)
{
    const char *node_s = spa_dict_lookup(props, PW_KEY_NODE_ID);
    const char *port_s = spa_dict_lookup(props, PW_KEY_PORT_ID);
    const char *name = spa_dict_lookup(props, PW_KEY_PORT_NAME);
    const char *chan = spa_dict_lookup(props, PW_KEY_AUDIO_CHANNEL);
    const char *dir = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
    const char *mon = spa_dict_lookup(props, PW_KEY_PORT_MONITOR);

    if (!node_s || !dir)
        return;

    /* Replace if already tracked. */
    for (int i = 0; i < eq->n_ports; ++i) {
        if (eq->ports[i].id == id) {
            eq->ports[i].node_id = (uint32_t)atoi(node_s);
            eq->ports[i].port_id = port_s ? (uint32_t)atoi(port_s) : 0;
            snprintf(eq->ports[i].name, sizeof(eq->ports[i].name), "%s", name ? name : "");
            snprintf(eq->ports[i].channel, sizeof(eq->ports[i].channel), "%s", chan ? chan : "");
            snprintf(eq->ports[i].direction, sizeof(eq->ports[i].direction), "%s", dir);
            eq->ports[i].monitor = mon && strcmp(mon, "true") == 0;
            return;
        }
    }

    if (eq->n_ports >= AH_MAX_PORTS)
        return;

    AhPort *p = &eq->ports[eq->n_ports++];
    memset(p, 0, sizeof(*p));
    p->id = id;
    p->node_id = (uint32_t)atoi(node_s);
    p->port_id = port_s ? (uint32_t)atoi(port_s) : 0;
    snprintf(p->name, sizeof(p->name), "%s", name ? name : "");
    snprintf(p->channel, sizeof(p->channel), "%s", chan ? chan : "");
    snprintf(p->direction, sizeof(p->direction), "%s", dir);
    p->monitor = mon && strcmp(mon, "true") == 0;
}

static void remove_port(AhPipewireEq *eq, uint32_t id)
{
    for (int i = 0; i < eq->n_ports; ++i) {
        if (eq->ports[i].id == id) {
            eq->ports[i] = eq->ports[eq->n_ports - 1];
            eq->n_ports--;
            return;
        }
    }
}

static void add_link(AhPipewireEq *eq, uint32_t id, const struct spa_dict *props)
{
    const char *out = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE);
    const char *in = spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE);
    if (!out || !in)
        return;
    int i = 0;
    while (i < eq->n_graph_links && eq->graph_links[i].id != id)
        ++i;
    if (i == AH_MAX_GRAPH_LINKS)
        return;
    if (i == eq->n_graph_links)
        eq->n_graph_links++;
    eq->graph_links[i] = (AhGraphLink){ id, (uint32_t)atoi(out), (uint32_t)atoi(in) };
}

/* True when the link went into the speakers. */
static bool remove_link(AhPipewireEq *eq, uint32_t id)
{
    for (int i = 0; i < eq->n_graph_links; ++i) {
        if (eq->graph_links[i].id == id) {
            const bool hw = eq->hw_node_id && eq->graph_links[i].in_node == eq->hw_node_id;
            eq->graph_links[i] = eq->graph_links[--eq->n_graph_links];
            return hw;
        }
    }
    return false;
}

/* A stream AudioHawk routes (or is still inspecting) that plays straight into the speakers. */
static bool stream_on_speakers(const AhPipewireEq *eq)
{
    for (int i = 0; i < eq->n_graph_links; ++i) {
        if (eq->graph_links[i].in_node != eq->hw_node_id)
            continue;
        for (int j = 0; j < eq->n_streams; ++j) {
            if ((eq->streams[j].route || !eq->streams[j].inspected || eq->streams[j].wait_sink) &&
                eq->streams[j].id == eq->graph_links[i].out_node)
                return true;
        }
    }
    return false;
}

static int count_node_ports(AhPipewireEq *eq, uint32_t node_id, const char *dir)
{
    int n = 0;
    for (int i = 0; i < eq->n_ports; ++i) {
        if (eq->ports[i].node_id == node_id &&
            (!dir || strcmp(eq->ports[i].direction, dir) == 0))
            n++;
    }
    return n;
}

/* ---------- metadata (default sink + stream targeting) ---------- */

static int on_metadata_property(void *data, uint32_t id, const char *key,
                                const char *type, const char *value)
{
    AhPipewireEq *eq = data;
    (void)type;
    if (!key)
        return 0;

    if (strcmp(key, "default.audio.sink") == 0 && value && value[0]) {
        /* value is JSON: {"name":"..."} */
        const char *p = strstr(value, "\"name\"");
        if (p) {
            p = strchr(p + 6, '"');
            if (p) {
                p++;
                const char *end = strchr(p, '"');
                if (end && (size_t)(end - p) < sizeof(eq->default_sink)) {
                    char name[256];
                    memcpy(name, p, (size_t)(end - p));
                    name[end - p] = '\0';
                    if (strcmp(name, AH_NODE_NAME) != 0) {
                        snprintf(eq->default_sink, sizeof(eq->default_sink), "%s", name);
                        refresh_waiting_stream_routes(eq);
                        /* User picked another output: follow it. Clearing the id makes the
                         * recovery thread re-arm onto the new device within ~2 s.
                         * ponytail: full re-arm drops audio briefly; relink only the filter
                         * output if that gap gets noticed. */
                        if (strcmp(eq->hardware_sink, name) != 0) {
                            sync_hw_boost_locked(eq, 1.f, false);
                            destroy_hw_proxy(eq);
                            snprintf(eq->hardware_sink, sizeof(eq->hardware_sink), "%s", name);
                            eq->hardware_sink_id = 0;
                            rebuild_dsp(eq);
                        }
                    }
                }
            }
        }
        (void)id;
    }
    return 0;
}

static const struct pw_metadata_events metadata_events = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_metadata_property,
};

/* EasyEffects injection: ask WirePlumber to move the stream onto our sink. */
static void set_stream_target(AhPipewireEq *eq, AhStream *s)
{
    if (!eq->metadata || !eq->sink_id || !eq->sink_serial)
        return;
    char buf[32];
    snprintf(buf, sizeof(buf), "%u", eq->sink_id);
    pw_metadata_set_property(eq->metadata, s->id, "target.node", "Spa:Id", buf);
    snprintf(buf, sizeof(buf), "%llu", (unsigned long long)eq->sink_serial);
    pw_metadata_set_property(eq->metadata, s->id, "target.object", "Spa:Id", buf);
    s->moved = true;
}

static void clear_stream_target(AhPipewireEq *eq, AhStream *s)
{
    if (!eq->metadata)
        return;
    pw_metadata_set_property(eq->metadata, s->id, "target.node", NULL, NULL);
    pw_metadata_set_property(eq->metadata, s->id, "target.object", NULL, NULL);
    s->moved = false;
}

static void route_streams_to_sink(AhPipewireEq *eq)
{
    if (!eq->sink_id || !eq->sink_serial)
        return;
    for (int i = 0; i < eq->n_streams; ++i) {
        AhStream *s = &eq->streams[i];
        if (s->route && !loops_back(eq, s))
            set_stream_target(eq, s);
        else if (s->moved)
            clear_stream_target(eq, s);
    }
}

static void unroute_streams(AhPipewireEq *eq)
{
    for (int i = 0; i < eq->n_streams; ++i) {
        if (eq->streams[i].moved)
            clear_stream_target(eq, &eq->streams[i]);
    }
}

static void on_registry_global(void *data, uint32_t id, uint32_t permissions,
                               const char *type, uint32_t version,
                               const struct spa_dict *props)
{
    AhPipewireEq *eq = data;
    (void)permissions;
    (void)version;

    if (!props || !type)
        return;

    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        add_or_update_node(eq, id, props);
    } else if (strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
        add_port(eq, id, props);
    } else if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
        add_link(eq, id, props);
    } else if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
        const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (name && strcmp(name, "default") == 0 && !eq->metadata) {
            eq->metadata = pw_registry_bind(eq->registry, id, type, PW_VERSION_METADATA, 0);
            if (eq->metadata) {
                pw_metadata_add_listener(eq->metadata, &eq->metadata_listener,
                                         &metadata_events, eq);
                eq->have_metadata = true;
                eq->metadata_id = id;
                if (eq->enabled)
                    route_streams_to_sink(eq); /* a restart emptied the targets */
            }
        }
    }
}

static void on_registry_global_remove(void *data, uint32_t id)
{
    AhPipewireEq *eq = data;
    remove_port(eq, id);
    remove_node(eq, id);
    if (eq->metadata && eq->metadata_id == id) {
        /* WirePlumber is restarting: bind the next one and route again. */
        spa_hook_remove(&eq->metadata_listener);
        pw_proxy_destroy((struct pw_proxy *)eq->metadata);
        eq->metadata = NULL;
        eq->have_metadata = false;
        for (int i = 0; i < eq->n_streams; ++i)
            eq->streams[i].moved = false;
    }
    /* A stream left the speakers; the Smart Boost raise may be waiting on it. */
    if (remove_link(eq, id) && eq->enabled && atomic_load(&eq->hw_pending) > 0.f)
        sync_hw_boost_locked(eq, hw_boost_want(eq), false);
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_registry_global,
    .global_remove = on_registry_global_remove,
};

/* ---------- filter DSP ---------- */

static void on_filter_state_changed(void *data, enum pw_filter_state old,
                                    enum pw_filter_state state, const char *error)
{
    AhPipewireEq *eq = data;
    (void)old;
    if (state == PW_FILTER_STATE_ERROR) {
        set_err(eq, error ? error : "filter error");
        /* Keep want_enabled; recovery thread will tear down and re-arm. */
        eq->enabled = false;
        atomic_store(&eq->disconnected, true);
    }
    if (eq->loop)
        pw_thread_loop_signal(eq->loop, false);
}

/* One NaN or inf from an app would stay in the filter memories for good. */
static inline float finite_or_zero(float x)
{
    return isfinite(x) ? x : 0.f;
}

static void on_filter_process(void *data, struct spa_io_position *position)
{
    AhPipewireEq *eq = data;
    if (!position)
        return;

    ah_dsp_no_denormals();

    const uint32_t n_samples = position->clock.duration;
    const uint32_t rate = (uint32_t)position->clock.rate.denom;
    /* Rare: redesign here, or next cycle if the UI holds the lock right now. */
    if (rate > 0 && rate != eq->process_rate && pthread_mutex_trylock(&eq->dsp_lock) == 0) {
        eq->process_rate = rate;
        rebuild_dsp_locked(eq, rate);
        reset_dsp_state(eq, rate);
        if (eq->adv)
            ah_advanced_apply(eq->adv, &eq->adv_state, rate);
        pthread_mutex_unlock(&eq->dsp_lock);
    }

    float *in_l = pw_filter_get_dsp_buffer(eq->port_in_l, n_samples);
    float *in_r = pw_filter_get_dsp_buffer(eq->port_in_r, n_samples);
    float *out_l = pw_filter_get_dsp_buffer(eq->port_out_l, n_samples);
    float *out_r = pw_filter_get_dsp_buffer(eq->port_out_r, n_samples);

    if (!out_l || !out_r)
        return;

    const AhDspBank *b = &eq->banks[ah_rt_acquire(&eq->dsp_idx, &eq->dsp_busy)];

    for (uint32_t i = 0; i < n_samples; ++i) {
        eq->pre_g = glide(eq->pre_g, b->pre_gain, b->k_s);
        double l = finite_or_zero(in_l ? in_l[i] : 0.f) * eq->pre_g;
        double r = finite_or_zero(in_r ? in_r[i] : 0.f) * eq->pre_g;

        for (int k = 0; k < b->n_chain; ++k) {
            l = ah_bq_run(&b->chain[k], &eq->mem[0][k], l);
            r = ah_bq_run(&b->chain[k], &eq->mem[1][k], r);
        }

        if (b->harm > 0.f) {
            l += soft_saturate((float)ah_bq_run(&b->bass_lp, &eq->lp_mem[0], l) * 1.15f) * b->harm;
            r += soft_saturate((float)ah_bq_run(&b->bass_lp, &eq->lp_mem[1], r) * 1.15f) * b->harm;
        }

        /* Voice lives in the center, so lift it there and leave the sides alone. */
        if (b->dlg_on) {
            const double s = 0.5 * (l - r);
            double m = 0.5 * (l + r);
            m = ah_bq_run(&b->dlg[0], &eq->dlg_mem[0], m);
            m = ah_bq_run(&b->dlg[1], &eq->dlg_mem[1], m);
            l = m + s;
            r = m - s;
        }

        float fl = (float)l, fr = (float)r;
        ah_spatial_process(&eq->spatial, &b->spatial, &fl, &fr);

        /* Slow RMS leveler toward -14 dBFS, within -10..+6 dB; holds through silence. */
        if (b->lev_on) {
            eq->lev_ms += (0.5f * (fl * fl + fr * fr) - eq->lev_ms) * b->k_det;
            if (eq->lev_ms > 1e-5f) {
                float want = 0.2f / sqrtf(eq->lev_ms);
                want = want < 0.316f ? 0.316f : (want > 2.f ? 2.f : want);
                eq->lev_g += (want - eq->lev_g) * (want < eq->lev_g ? b->k_dn : b->k_up);
            }
        } else {
            eq->lev_g = glide(eq->lev_g, 1.f, b->k_s);
        }
        eq->vol_g = glide(eq->vol_g, b->volume_gain, b->k_s);
        const float g = eq->lev_g * eq->vol_g;
        fl *= g;
        fr *= g;

        ah_pitch_process(&eq->pitch, b->pitch, &fl, &fr);

        out_l[i] = fl;
        out_r[i] = fr;
    }

    if (eq->adv)
        ah_advanced_process_block(eq->adv, out_l, out_r, n_samples, rate);

    const float sink_l = atomic_load(&eq->sink_gain_l);
    const float sink_r = atomic_load(&eq->sink_gain_r);
    /* Sink volume, balance and mute go after the effects, so they always see the
     * mix as the app sent it, and before the limiter, so volume over 100% can't clip. */
    for (uint32_t i = 0; i < n_samples; ++i) {
        eq->sink_g_l = glide(eq->sink_g_l, sink_l, b->k_s);
        eq->sink_g_r = glide(eq->sink_g_r, sink_r, b->k_s);
        out_l[i] *= eq->sink_g_l;
        out_r[i] *= eq->sink_g_r;
        ah_limiter_tick(&eq->lim, &out_l[i], &out_r[i]);
    }

    ah_rt_release(&eq->dsp_busy);
}

static const struct pw_filter_events filter_events = {
    PW_VERSION_FILTER_EVENTS,
    .state_changed = on_filter_state_changed,
    .process = on_filter_process,
};

/* ---------- graph: sink, filter, links ---------- */

static uint32_t resolve_hardware_sink(AhPipewireEq *eq)
{
    if (eq->hardware_sink[0]) {
        AhNode *n = find_node_name(eq, eq->hardware_sink);
        if (n && strcmp(n->name, AH_NODE_NAME) != 0)
            return n->id;
    }
    if (eq->default_sink[0] && strcmp(eq->default_sink, AH_NODE_NAME) != 0) {
        AhNode *n = find_node_name(eq, eq->default_sink);
        if (n)
            return n->id;
    }

    /* Fallback: highest-priority Audio/Sink that isn't ours. */
    int best_prio = -1;
    uint32_t best = 0;
    for (int i = 0; i < eq->n_nodes; ++i) {
        AhNode *n = &eq->nodes[i];
        if (strcmp(n->name, AH_NODE_NAME) == 0)
            continue;
        if (strcmp(n->media_class, "Audio/Sink") != 0 &&
            strcmp(n->media_class, "Audio/Sink/Virtual") != 0)
            continue;
        if (n->priority >= best_prio) {
            best_prio = n->priority;
            best = n->id;
            snprintf(eq->hardware_sink, sizeof(eq->hardware_sink), "%s", n->name);
        }
    }
    return best;
}

static bool parse_props_volumes(const struct spa_pod *param,
                                float *vols_out, uint32_t max_vols,
                                uint32_t *n_vols_out, bool *mute_inout)
{
    uint32_t csize = 0, ctype = 0, n_vols = 0;
    const void *vols_ptr = NULL;
    bool mute = mute_inout ? *mute_inout : false;

    if (spa_pod_parse_object(param,
                             SPA_TYPE_OBJECT_Props, NULL,
                             SPA_PROP_channelVolumes,
                             SPA_POD_OPT_Array(&csize, &ctype, &n_vols, &vols_ptr),
                             SPA_PROP_mute, SPA_POD_OPT_Bool(&mute)) < 0)
        return false;

    if (mute_inout)
        *mute_inout = mute;

    *n_vols_out = 0;
    if (vols_ptr && ctype == SPA_TYPE_Float && csize == sizeof(float) && n_vols >= 1) {
        const float *vols = vols_ptr;
        uint32_t n = n_vols < max_vols ? n_vols : max_vols;
        for (uint32_t i = 0; i < n; ++i)
            vols_out[i] = vols[i];
        *n_vols_out = n;
    }
    return true;
}

static void on_sink_param(void *data, int seq, uint32_t id, uint32_t index,
                          uint32_t next, const struct spa_pod *param)
{
    AhPipewireEq *eq = data;
    (void)seq;
    (void)index;
    (void)next;
    if (id != SPA_PARAM_Props || !param)
        return;

    float vols[2];
    uint32_t n_vols = 0;
    bool mute = eq->sink_mute;
    if (!parse_props_volumes(param, vols, 2, &n_vols, &mute))
        return;

    if (n_vols >= 1) {
        eq->sink_vol[0] = vols[0];
        eq->sink_vol[1] = n_vols >= 2 ? vols[1] : vols[0];
    }
    eq->sink_mute = mute;
    atomic_store(&eq->sink_gain_l, eq->sink_mute ? 0.f : eq->sink_vol[0]);
    atomic_store(&eq->sink_gain_r, eq->sink_mute ? 0.f : eq->sink_vol[1]);
}

static int set_hw_volumes(AhPipewireEq *eq, const float *vols, uint32_t n_vols)
{
    if (!eq->hw_proxy || eq->hw_route_idx < 0 || n_vols == 0 ||
        n_vols > SPA_AUDIO_MAX_CHANNELS || atomic_load(&eq->disconnected))
        return -1;

    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    struct spa_pod_frame f[2];
    spa_pod_builder_push_object(&b, &f[0], SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
    spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_index, 0);
    spa_pod_builder_int(&b, eq->hw_route_idx);
    spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_device, 0);
    spa_pod_builder_int(&b, eq->hw_card_dev);
    spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
    spa_pod_builder_push_object(&b, &f[1], SPA_TYPE_OBJECT_Props, SPA_PARAM_Route);
    spa_pod_builder_prop(&b, SPA_PROP_channelVolumes, 0);
    spa_pod_builder_array(&b, sizeof(float), SPA_TYPE_Float, n_vols, vols);
    spa_pod_builder_pop(&b, &f[1]);
    spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_save, 0);
    spa_pod_builder_bool(&b, true);
    const struct spa_pod *pod = spa_pod_builder_pop(&b, &f[0]);
    if (!pod)
        return -1;

    return pw_device_set_param((struct pw_device *)eq->hw_proxy, SPA_PARAM_Route, 0, pod);
}

/* Smart Boost target: Volume Boost plus the preamp cut given back, capped at 2x.
 * Whatever the speakers can't give, the cap or their spare volume, goes into
 * volume_gain (ah_boost_digital), so 200% stays twice 100%. */
static float hw_boost_want(const AhPipewireEq *eq)
{
    const float b = fx_boost_ratio(&eq->fx) / eq->banks[atomic_load(&eq->dsp_idx)].pre_gain;
    return b < 1.f ? 1.f : (b > 2.f ? 2.f : b);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* The digital share goes back to matching the speakers. */
static void drop_pending_raise(AhPipewireEq *eq)
{
    if (atomic_exchange(&eq->hw_pending, 0.f) > 0.f)
        rebuild_dsp(eq);
}

static void sync_hw_boost_locked(AhPipewireEq *eq, float want_b, bool can_sync)
{
    want_b = want_b < 1.f ? 1.f : (want_b > 2.f ? 2.f : want_b);

    const float cur_part = atomic_load(&eq->hw_part);
    if (want_b <= 1.0001f && cur_part <= 1.0001f) {
        eq->hw_boost_target = 1.f;
        drop_pending_raise(eq);
        return;
    }
    if (!eq->hw_proxy || !eq->hw_vol_valid || eq->hw_n_vols == 0 || eq->hw_route_idx < 0) {
        if (want_b <= 1.0001f)
            eq->hw_boost_target = 1.f;
        return;
    }
    if (fabsf(want_b - eq->hw_boost_target) < 1e-4f) {
        drop_pending_raise(eq);
        return;
    }

    float base_vol[SPA_AUDIO_MAX_CHANNELS];
    float max_v = 0.f;
    for (uint32_t i = 0; i < eq->hw_n_vols; ++i) {
        float v = eq->hw_vol[i] / (cur_part > 1.f ? cur_part : 1.f);
        if (v < 0.f)
            v = 0.f;
        base_vol[i] = v;
        if (v > max_v)
            max_v = v;
    }

    float new_part = 1.f;
    if (want_b > 1.0001f && max_v > 1e-4f) {
        const float headroom = 1.f / max_v;
        new_part = want_b < headroom ? want_b : headroom;
        if (new_part < 1.001f)
            new_part = 1.f;
    }

    float new_vol[SPA_AUDIO_MAX_CHANNELS];
    bool changed = false;
    for (uint32_t i = 0; i < eq->hw_n_vols; ++i) {
        float v = base_vol[i] * new_part;
        if (new_part > 1.f && v > 1.f)
            v = 1.f;
        new_vol[i] = v;
        if (fabsf(v - eq->hw_vol[i]) > 1e-5f)
            changed = true;
    }

    const bool raising = new_part > cur_part + 1e-5f;
    if (raising) {
        /* Lower digital boost first so raising hardware never causes a loud burst. */
        if (atomic_load(&eq->hw_pending) == 0.f)
            eq->hw_wait_since = now_s();
        if (atomic_exchange(&eq->hw_pending, new_part) != new_part)
            rebuild_dsp(eq);
        /* Streams still playing straight into the speakers would jump with them, so
         * wait until they've moved onto AudioHawk, or 2 s for one that never does. */
        if (stream_on_speakers(eq) && now_s() - eq->hw_wait_since < 2.0)
            return;
    }

    /* On disk before the speakers move, so a crash at any point can be undone.
     * A restore keeps the old share until the server has it. */
    const float share = new_part > 1.f ? new_part : cur_part;
    const bool saved = share <= 1.f || owe(eq, share, cur_part, max_v);
    if ((raising && !saved) ||
        (changed && set_hw_volumes(eq, new_vol, eq->hw_n_vols) < 0)) {
        if (share > 1.f)
            owe(eq, cur_part, cur_part, max_v);
        drop_pending_raise(eq);
        return;
    }
    for (uint32_t i = 0; i < eq->hw_n_vols; ++i)
        eq->hw_vol[i] = new_vol[i];
    if (new_part <= 1.f && share > 1.f) {
        AhOwed *o = find_owed(eq, eq->hw_key);
        if (!changed)
            owe(eq, 1.f, 1.f, 0.f);
        else if (o)
            o->seq = pw_core_sync(eq->core, PW_ID_CORE, 0);
    }

    atomic_store(&eq->hw_part, new_part);
    atomic_store(&eq->hw_pending, 0.f);
    eq->hw_boost_target = want_b;
    /* core_sync drops the loop lock, so everything above is committed first. It
     * also puts the hardware down before the digital gain goes up. */
    if (changed && can_sync)
        core_sync(eq);
    rebuild_dsp(eq);
}

static void on_hw_info(void *data, const struct pw_device_info *info)
{
    AhPipewireEq *eq = data;
    const char *name = info && info->props
                           ? spa_dict_lookup(info->props, PW_KEY_DEVICE_NAME)
                           : NULL;
    if (name)
        snprintf(eq->hw_dev_name, sizeof(eq->hw_dev_name), "%s", name);
}

static void on_hw_param(void *data, int seq, uint32_t id, uint32_t index,
                        uint32_t next, const struct spa_pod *param)
{
    AhPipewireEq *eq = data;
    (void)seq;
    (void)index;
    (void)next;
    if (id != SPA_PARAM_Route || !param)
        return;

    int32_t ridx = -1, rdev = -1;
    uint32_t dir = 0;
    const char *route = NULL;
    const struct spa_pod *props = NULL;
    if (spa_pod_parse_object(param,
                             SPA_TYPE_OBJECT_ParamRoute, NULL,
                             SPA_PARAM_ROUTE_index, SPA_POD_Int(&ridx),
                             SPA_PARAM_ROUTE_direction, SPA_POD_Id(&dir),
                             SPA_PARAM_ROUTE_device, SPA_POD_Int(&rdev),
                             SPA_PARAM_ROUTE_name, SPA_POD_OPT_String(&route),
                             SPA_PARAM_ROUTE_props, SPA_POD_OPT_Pod(&props)) < 0)
        return;
    if (dir != SPA_DIRECTION_OUTPUT || rdev != eq->hw_card_dev || !props)
        return;

    float vols[SPA_AUDIO_MAX_CHANNELS];
    uint32_t n_vols = 0;
    if (!parse_props_volumes(props, vols, SPA_AUDIO_MAX_CHANNELS, &n_vols, NULL) ||
        n_vols == 0)
        return;

    char key[sizeof(eq->hw_key)];
    if (route && route[0])
        snprintf(key, sizeof(key), "%s/%s", eq->hw_dev_name, route);
    else
        snprintf(key, sizeof(key), "%s/#%d", eq->hw_dev_name, ridx);

    const bool fresh = !eq->hw_vol_valid || strcmp(key, eq->hw_key) != 0;
    float max_v = 0.f;
    eq->hw_route_idx = ridx;
    for (uint32_t i = 0; i < n_vols; ++i) {
        eq->hw_vol[i] = vols[i];
        if (vols[i] > max_v)
            max_v = vols[i];
    }
    eq->hw_n_vols = n_vols;
    eq->hw_vol_valid = true;
    snprintf(eq->hw_key, sizeof(eq->hw_key), "%s", key);

    AhOwed *o = find_owed(eq, key);
    if (!fresh) {
        /* The user moved the raised volume: that is what gets divided back now. */
        const float part = atomic_load(&eq->hw_part);
        if (o && part > 1.f && !vol_near(max_v / part, o->base))
            owe(eq, part, part, max_v / part);
        return;
    }

    /* First look at this route: it may still hold a raise from before. */
    float share = 1.f;
    if (o) {
        share = owed_share(o, max_v);
        if (share <= 1.f)
            owe(eq, 1.f, 1.f, 0.f);
    }
    atomic_store(&eq->hw_part, share);
    atomic_store(&eq->hw_pending, 0.f);
    eq->hw_boost_target = share > 1.f ? 0.f : 1.f;
    /* With a raise coming, leave the digital gain low until sync sets it. */
    if (share > 1.f || !(eq->enabled && hw_boost_want(eq) > 1.0001f))
        rebuild_dsp(eq);

    if (eq->enabled && hw_boost_want(eq) > 1.0001f)
        sync_hw_boost_locked(eq, hw_boost_want(eq), false);
    else if (share > 1.f)
        sync_hw_boost_locked(eq, 1.f, false);
}

static const struct pw_device_events hw_events = {
    PW_VERSION_DEVICE_EVENTS,
    .info = on_hw_info,
    .param = on_hw_param,
};

static void destroy_hw_proxy(AhPipewireEq *eq)
{
    if (!eq->hw_proxy)
        return;
    spa_hook_remove(&eq->hw_listener);
    memset(&eq->hw_listener, 0, sizeof(eq->hw_listener));
    pw_proxy_destroy(eq->hw_proxy);
    eq->hw_proxy = NULL;
    eq->hw_node_id = 0;
    eq->hw_dev_id = 0;
    eq->hw_card_dev = -1;
    eq->hw_route_idx = -1;
    eq->hw_n_vols = 0;
    eq->hw_vol_valid = false;
    memset(eq->hw_vol, 0, sizeof(eq->hw_vol));
    eq->hw_dev_name[0] = '\0';
    eq->hw_key[0] = '\0';
    /* The share belonged to this route; the ledger still has it. */
    atomic_store(&eq->hw_part, 1.f);
    atomic_store(&eq->hw_pending, 0.f);
    eq->hw_boost_target = 1.f;
    rebuild_dsp(eq);
}

static void bind_hardware_sink_locked(AhPipewireEq *eq, uint32_t id, bool can_sync)
{
    AhNode *n = id ? find_node_id(eq, id) : NULL;
    const bool ok = n && n->has_device_route && eq->registry;
    if (ok && eq->hw_proxy && eq->hw_node_id == id &&
        eq->hw_dev_id == n->device_id && eq->hw_card_dev == n->card_profile_device)
        return;

    if (eq->hw_proxy) {
        sync_hw_boost_locked(eq, 1.f, can_sync);
        destroy_hw_proxy(eq);
    }
    if (!ok)
        return;

    eq->hw_proxy = pw_registry_bind(eq->registry, n->device_id,
                                    PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, 0);
    if (!eq->hw_proxy)
        return;
    eq->hw_node_id = id;
    eq->hw_dev_id = n->device_id;
    eq->hw_card_dev = n->card_profile_device;
    eq->hw_route_idx = -1;
    pw_proxy_add_object_listener(eq->hw_proxy, &eq->hw_listener, &hw_events, eq);
    pw_device_subscribe_params((struct pw_device *)eq->hw_proxy,
                               (uint32_t[]){SPA_PARAM_Route}, 1);
    if (can_sync)
        core_sync(eq);
}

static const struct pw_node_events sink_events = {
    PW_VERSION_NODE_EVENTS,
    .param = on_sink_param,
};

static void destroy_sink_proxy(AhPipewireEq *eq, bool destroy_proxy)
{
    if (!eq->sink_proxy)
        return;
    spa_hook_remove(&eq->sink_listener);
    memset(&eq->sink_listener, 0, sizeof(eq->sink_listener));
    if (destroy_proxy)
        pw_proxy_destroy(eq->sink_proxy);
    eq->sink_proxy = NULL;
    eq->sink_id = 0;
    eq->sink_serial = 0;
    eq->sink_vol[0] = 1.f;
    eq->sink_vol[1] = 1.f;
    eq->sink_mute = false;
    atomic_store(&eq->sink_gain_l, 1.f);
    atomic_store(&eq->sink_gain_r, 1.f);
}

static int create_virtual_sink(AhPipewireEq *eq)
{
    if (eq->sink_proxy)
        return 0;

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_CLASS, "Audio/Sink",
        PW_KEY_NODE_NAME, AH_NODE_NAME,
        PW_KEY_NODE_DESCRIPTION, "AudioHawk Equalizer",
        PW_KEY_NODE_VIRTUAL, "true",
        PW_KEY_NODE_GROUP, AH_NODE_GROUP,
        PW_KEY_FACTORY_NAME, "support.null-audio-sink",
        "audio.position", "FL,FR",
        /* Sink volume is applied after the DSP, in on_filter_process(). */
        "monitor.channel-volumes", "false",
        "monitor.passthrough", "true",
        /* Stay out of default-device election (EasyEffects pattern). */
        PW_KEY_PRIORITY_SESSION, "0",
        NULL);

    eq->sink_proxy = pw_core_create_object(eq->core,
                                           "adapter",
                                           PW_TYPE_INTERFACE_Node,
                                           PW_VERSION_NODE,
                                           &props->dict,
                                           0);
    pw_properties_free(props);

    if (!eq->sink_proxy) {
        set_err(eq, "failed to create virtual sink");
        return -1;
    }

    pw_proxy_add_object_listener(eq->sink_proxy, &eq->sink_listener, &sink_events, eq);
    pw_node_subscribe_params((struct pw_node *)eq->sink_proxy,
                             (uint32_t[]){SPA_PARAM_Props}, 1);

    core_sync(eq);

    /* Wait for registry to publish the sink + monitor ports. */
    for (int i = 0; i < 50; ++i) {
        if (eq->sink_id && count_node_ports(eq, eq->sink_id, "out") >= 2)
            break;
        pw_thread_loop_unlock(eq->loop);
        usleep(20000);
        pw_thread_loop_lock(eq->loop);
        core_sync(eq);
    }

    if (!eq->sink_id) {
        set_err(eq, "virtual sink did not appear in registry");
        return -1;
    }
    return 0;
}

static int create_eq_filter(AhPipewireEq *eq)
{
    if (eq->filter)
        return 0;

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Duplex",
        PW_KEY_MEDIA_ROLE, "DSP",
        PW_KEY_NODE_NAME, AH_FILTER_NAME,
        PW_KEY_NODE_DESCRIPTION, "AudioHawk EQ Filter",
        PW_KEY_NODE_VIRTUAL, "true",
        PW_KEY_NODE_GROUP, AH_NODE_GROUP,
        PW_KEY_NODE_PASSIVE, "true",
        NULL);

    eq->filter = pw_filter_new(eq->core, AH_FILTER_NAME, props);
    if (!eq->filter) {
        set_err(eq, "pw_filter_new failed");
        return -1;
    }

    struct pw_properties *p_in_l = pw_properties_new(
        PW_KEY_FORMAT_DSP, "32 bit float mono audio",
        PW_KEY_PORT_NAME, "input_FL",
        PW_KEY_AUDIO_CHANNEL, "FL",
        NULL);
    eq->port_in_l = pw_filter_add_port(eq->filter, PW_DIRECTION_INPUT,
                                       PW_FILTER_PORT_FLAG_MAP_BUFFERS,
                                       0, p_in_l, NULL, 0);

    struct pw_properties *p_in_r = pw_properties_new(
        PW_KEY_FORMAT_DSP, "32 bit float mono audio",
        PW_KEY_PORT_NAME, "input_FR",
        PW_KEY_AUDIO_CHANNEL, "FR",
        NULL);
    eq->port_in_r = pw_filter_add_port(eq->filter, PW_DIRECTION_INPUT,
                                       PW_FILTER_PORT_FLAG_MAP_BUFFERS,
                                       0, p_in_r, NULL, 0);

    struct pw_properties *p_out_l = pw_properties_new(
        PW_KEY_FORMAT_DSP, "32 bit float mono audio",
        PW_KEY_PORT_NAME, "output_FL",
        PW_KEY_AUDIO_CHANNEL, "FL",
        NULL);
    eq->port_out_l = pw_filter_add_port(eq->filter, PW_DIRECTION_OUTPUT,
                                        PW_FILTER_PORT_FLAG_MAP_BUFFERS,
                                        0, p_out_l, NULL, 0);

    struct pw_properties *p_out_r = pw_properties_new(
        PW_KEY_FORMAT_DSP, "32 bit float mono audio",
        PW_KEY_PORT_NAME, "output_FR",
        PW_KEY_AUDIO_CHANNEL, "FR",
        NULL);
    eq->port_out_r = pw_filter_add_port(eq->filter, PW_DIRECTION_OUTPUT,
                                        PW_FILTER_PORT_FLAG_MAP_BUFFERS,
                                        0, p_out_r, NULL, 0);

    if (pw_filter_connect(eq->filter, PW_FILTER_FLAG_RT_PROCESS, NULL, 0) != 0) {
        set_err(eq, "pw_filter_connect failed");
        pw_filter_destroy(eq->filter);
        eq->filter = NULL;
        return -1;
    }

    pw_filter_add_listener(eq->filter, &eq->filter_listener, &filter_events, eq);
    eq->filter_connected = true;
    core_sync(eq);

    for (int i = 0; i < 50; ++i) {
        eq->filter_id = pw_filter_get_node_id(eq->filter);
        if (eq->filter_id != SPA_ID_INVALID &&
            count_node_ports(eq, eq->filter_id, "in") >= 2 &&
            count_node_ports(eq, eq->filter_id, "out") >= 2)
            break;
        pw_thread_loop_unlock(eq->loop);
        usleep(20000);
        pw_thread_loop_lock(eq->loop);
        core_sync(eq);
    }

    if (eq->filter_id == 0 || eq->filter_id == SPA_ID_INVALID) {
        set_err(eq, "EQ filter node id unavailable");
        return -1;
    }
    return 0;
}

static bool channels_match(const char *a, const char *b)
{
    if (!a || !b || !a[0] || !b[0])
        return false;
    if (strcmp(a, "MONO") == 0 || strcmp(b, "MONO") == 0)
        return true;
    return strcmp(a, b) == 0;
}

static void dlog(const char *fmt, ...)
{
    static int enabled = -1;
    if (enabled < 0)
        enabled = getenv("AUDIOHAWK_DEBUG") != NULL;
    if (!enabled)
        return;
    FILE *f = fopen("/tmp/audiohawk-pw.log", "a");
    if (!f)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

static int link_port_pair(AhPipewireEq *eq, uint32_t out_node, uint32_t out_port,
                          uint32_t in_node, uint32_t in_port)
{
    if (eq->n_links >= AH_MAX_LINKS)
        return -1;

    char o_node[16], o_port[16], i_node[16], i_port[16];
    snprintf(o_node, sizeof(o_node), "%u", out_node);
    snprintf(o_port, sizeof(o_port), "%u", out_port);
    snprintf(i_node, sizeof(i_node), "%u", in_node);
    snprintf(i_port, sizeof(i_port), "%u", in_port);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_OBJECT_LINGER, "false",
        PW_KEY_LINK_OUTPUT_NODE, o_node,
        PW_KEY_LINK_OUTPUT_PORT, o_port,
        PW_KEY_LINK_INPUT_NODE, i_node,
        PW_KEY_LINK_INPUT_PORT, i_port,
        NULL);

    eq->pending_res = 0;
    struct pw_proxy *proxy = pw_core_create_object(eq->core,
                                                   "link-factory",
                                                   PW_TYPE_INTERFACE_Link,
                                                   PW_VERSION_LINK,
                                                   &props->dict,
                                                   0);
    pw_properties_free(props);

    if (!proxy) {
        dlog("link create null: %u:%u -> %u:%u\n", out_node, out_port, in_node, in_port);
        return -1;
    }

    core_sync(eq);
    if (eq->pending_res < 0) {
        dlog("link error %d (%s): %u:%u -> %u:%u\n",
             eq->pending_res, eq->last_error, out_node, out_port, in_node, in_port);
        pw_proxy_destroy(proxy);
        return -1;
    }

    dlog("link ok: %u:%u -> %u:%u\n", out_node, out_port, in_node, in_port);
    eq->links[eq->n_links++] = proxy;
    return 0;
}

static void dump_node_ports(AhPipewireEq *eq, uint32_t node_id, const char *label)
{
    dlog("ports for %s (node %u):\n", label, node_id);
    for (int i = 0; i < eq->n_ports; ++i) {
        const AhPort *p = &eq->ports[i];
        if (p->node_id != node_id)
            continue;
        dlog("  id=%u port_id=%u dir=%s ch=%s name=%s mon=%d\n",
             p->id, p->port_id, p->direction, p->channel, p->name, (int)p->monitor);
    }
}

static int link_nodes(AhPipewireEq *eq, uint32_t out_node, uint32_t in_node)
{
    int linked = 0;
    dlog("link_nodes %u -> %u\n", out_node, in_node);
    dump_node_ports(eq, out_node, "output");
    dump_node_ports(eq, in_node, "input");

    for (int i = 0; i < eq->n_ports; ++i) {
        const AhPort *op = &eq->ports[i];
        if (op->node_id != out_node || strcmp(op->direction, "out") != 0)
            continue;

        for (int j = 0; j < eq->n_ports; ++j) {
            const AhPort *ip = &eq->ports[j];
            if (ip->node_id != in_node || strcmp(ip->direction, "in") != 0)
                continue;
            if (!channels_match(op->channel, ip->channel))
                continue;
            if (link_port_pair(eq, out_node, op->id, in_node, ip->id) == 0)
                linked++;
        }
    }
    dlog("link_nodes result=%d\n", linked);
    return linked;
}

static void destroy_links(AhPipewireEq *eq)
{
    for (int i = 0; i < eq->n_links; ++i) {
        if (eq->links[i])
            pw_proxy_destroy(eq->links[i]);
        eq->links[i] = NULL;
    }
    eq->n_links = 0;
}

static int connect_graph(AhPipewireEq *eq)
{
    destroy_links(eq);

    eq->hardware_sink_id = resolve_hardware_sink(eq);
    if (!eq->hardware_sink_id) {
        set_err(eq, "no hardware output sink found");
        return -1;
    }

    bind_hardware_sink_locked(eq, eq->hardware_sink_id, true);

    /* Wait for hardware ports. */
    for (int i = 0; i < 50; ++i) {
        if (count_node_ports(eq, eq->hardware_sink_id, "in") >= 2)
            break;
        pw_thread_loop_unlock(eq->loop);
        usleep(20000);
        pw_thread_loop_lock(eq->loop);
        core_sync(eq);
    }

    /* EasyEffects order (reverse connect): speakers ← filter ← virtual sink */
    int n1 = link_nodes(eq, eq->filter_id, eq->hardware_sink_id);
    int n2 = link_nodes(eq, eq->sink_id, eq->filter_id);

    if (n1 < 2 || n2 < 2) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "graph link failed (filter→hw=%d, sink→filter=%d)", n1, n2);
        set_err(eq, msg);
        return -1;
    }

    set_err(eq, "");
    return 0;
}

static void teardown_graph(AhPipewireEq *eq)
{
    const bool alive = eq->core && !atomic_load(&eq->disconnected);

    if (alive)
        sync_hw_boost_locked(eq, 1.f, true);

    /* Clear metadata targets so WirePlumber returns streams to the real default. */
    if (alive)
        unroute_streams(eq);

    destroy_links(eq);

    if (eq->filter) {
        if (eq->filter_connected) {
            spa_hook_remove(&eq->filter_listener);
            if (alive)
                pw_filter_disconnect(eq->filter);
            eq->filter_connected = false;
        }
        pw_filter_destroy(eq->filter);
        eq->filter = NULL;
        eq->filter_id = 0;
        eq->port_in_l = eq->port_in_r = eq->port_out_l = eq->port_out_r = NULL;
    }

    destroy_sink_proxy(eq, alive);
    /* Another route still raised (headphones are in)? Keep watching for it. */
    if (!alive || !owes(eq))
        destroy_hw_proxy(eq);

    if (alive)
        core_sync(eq);
}

static int arm_graph(AhPipewireEq *eq)
{
    /* Capture the real hardware sink name for filter output linking. */
    if (!eq->hardware_sink[0] && eq->default_sink[0] &&
        strcmp(eq->default_sink, AH_NODE_NAME) != 0) {
        snprintf(eq->hardware_sink, sizeof(eq->hardware_sink), "%s", eq->default_sink);
    }

    rebuild_dsp(eq);
    reset_dsp_state(eq, eq->process_rate ? eq->process_rate : 48000);

    if (create_virtual_sink(eq) != 0)
        return -1;
    if (create_eq_filter(eq) != 0)
        return -1;
    if (connect_graph(eq) != 0)
        return -1;

    sync_hw_boost_locked(eq, hw_boost_want(eq), true);

    /*
     * EasyEffects pattern: never steal default.audio.sink.
     * Steer output streams via target.node / target.object metadata.
     */
    route_streams_to_sink(eq);
    core_sync(eq);
    set_err(eq, "");
    return 0;
}

/* ---------- connection lifecycle ---------- */

static void clear_registry_cache(AhPipewireEq *eq)
{
    eq->n_ports = 0;
    eq->n_nodes = 0;
    eq->n_streams = 0;
    eq->n_graph_links = 0;
    eq->n_links = 0;
    eq->have_metadata = false;
    eq->metadata = NULL;
    eq->default_sink[0] = '\0';
    eq->hardware_sink[0] = '\0';
    eq->hardware_sink_id = 0;
    eq->sink_id = 0;
    eq->sink_serial = 0;
    eq->filter_id = 0;
    eq->filter_connected = false;
    memset(eq->ports, 0, sizeof(eq->ports));
    memset(eq->nodes, 0, sizeof(eq->nodes));
    memset(eq->streams, 0, sizeof(eq->streams));
    memset(eq->inspect, 0, sizeof(eq->inspect));
    memset(eq->links, 0, sizeof(eq->links));
}

static void disconnect_pw(AhPipewireEq *eq)
{
    if (!eq->loop && !eq->core)
        return;

    eq->enabled = false;

    /*
     * Stop the PipeWire thread before tearing proxies down so callbacks
     * cannot race destroy. Safe to call from the recovery thread only
     * (never from a PW callback).
     */
    if (eq->loop)
        pw_thread_loop_stop(eq->loop);

    if (eq->filter) {
        if (eq->filter_connected)
            spa_hook_remove(&eq->filter_listener);
        pw_filter_destroy(eq->filter);
        eq->filter = NULL;
        eq->port_in_l = eq->port_in_r = eq->port_out_l = eq->port_out_r = NULL;
    }

    for (int i = 0; i < eq->n_links; ++i) {
        if (eq->links[i])
            pw_proxy_destroy(eq->links[i]);
        eq->links[i] = NULL;
    }
    eq->n_links = 0;

    destroy_sink_proxy(eq, true);
    destroy_hw_proxy(eq);
    for (int i = 0; i < AH_MAX_OWED; ++i)
        eq->owed[i].seq = 0; /* that connection will never answer */
    destroy_all_stream_inspects(eq);

    if (eq->metadata) {
        spa_hook_remove(&eq->metadata_listener);
        pw_proxy_destroy((struct pw_proxy *)eq->metadata);
        eq->metadata = NULL;
    }
    if (eq->registry) {
        spa_hook_remove(&eq->registry_listener);
        pw_proxy_destroy((struct pw_proxy *)eq->registry);
        eq->registry = NULL;
    }
    if (eq->core) {
        spa_hook_remove(&eq->core_listener);
        pw_core_disconnect(eq->core);
        eq->core = NULL;
    }
    if (eq->context) {
        pw_context_destroy(eq->context);
        eq->context = NULL;
    }
    if (eq->loop) {
        pw_thread_loop_destroy(eq->loop);
        eq->loop = NULL;
    }

    clear_registry_cache(eq);
    atomic_store(&eq->disconnected, false);
}

static int connect_pw(AhPipewireEq *eq)
{
    if (eq->core)
        return 0;

    pw_init(NULL, NULL);
    eq->loop = pw_thread_loop_new("audiohawk", NULL);
    if (!eq->loop) {
        set_err(eq, "pw_thread_loop_new failed");
        return -1;
    }

    pw_thread_loop_lock(eq->loop);
    eq->context = pw_context_new(pw_thread_loop_get_loop(eq->loop), NULL, 0);
    if (!eq->context) {
        pw_thread_loop_unlock(eq->loop);
        set_err(eq, "pw_context_new failed");
        return -1;
    }

    eq->core = pw_context_connect(eq->context, NULL, 0);
    if (!eq->core) {
        pw_thread_loop_unlock(eq->loop);
        set_err(eq, "pw_context_connect failed — is PipeWire running?");
        return -1;
    }

    atomic_store(&eq->disconnected, false);
    pw_core_add_listener(eq->core, &eq->core_listener, &core_events, eq);
    eq->registry = pw_core_get_registry(eq->core, PW_VERSION_REGISTRY, 0);
    pw_registry_add_listener(eq->registry, &eq->registry_listener, &registry_events, eq);

    pw_thread_loop_start(eq->loop);
    core_sync(eq);

    /* Give registry/metadata a moment to populate. */
    for (int i = 0; i < 25; ++i) {
        if (eq->have_metadata && (eq->default_sink[0] || eq->n_nodes > 0))
            break;
        pw_thread_loop_unlock(eq->loop);
        usleep(20000);
        pw_thread_loop_lock(eq->loop);
        core_sync(eq);
    }

    if (!eq->hardware_sink[0] && eq->default_sink[0] &&
        strcmp(eq->default_sink, AH_NODE_NAME) != 0) {
        snprintf(eq->hardware_sink, sizeof(eq->hardware_sink), "%s", eq->default_sink);
    }
    {
        uint32_t hw_id = resolve_hardware_sink(eq);
        if (hw_id) {
            eq->hardware_sink_id = hw_id;
            bind_hardware_sink_locked(eq, hw_id, true);
        }
    }
    /* Flush initial pw_node_info callbacks for streams bound during registry sync. */
    for (int i = 0; i < eq->n_streams; ++i) {
        if (!eq->streams[i].inspected) {
            core_sync(eq);
            break;
        }
    }
    refresh_waiting_stream_routes(eq);

    pw_thread_loop_unlock(eq->loop);
    return 0;
}

static int try_rearm_locked(AhPipewireEq *eq)
{
    if (!eq->want_enabled)
        return 0;

    teardown_graph(eq);
    eq->hardware_sink_id = 0;
    if (!eq->hardware_sink[0] && eq->default_sink[0] &&
        strcmp(eq->default_sink, AH_NODE_NAME) != 0) {
        snprintf(eq->hardware_sink, sizeof(eq->hardware_sink), "%s", eq->default_sink);
    }

    eq->enabled = true;
    if (arm_graph(eq) != 0) {
        eq->enabled = false;
        teardown_graph(eq);
        return -1;
    }
    return 0;
}

static bool graph_needs_rearm(AhPipewireEq *eq)
{
    if (!eq->want_enabled || !eq->core || atomic_load(&eq->disconnected))
        return false;
    if (!eq->enabled)
        return true;
    if (!eq->sink_proxy || !eq->filter || eq->n_links < 4)
        return true;
    if (eq->hardware_sink_id == 0 && resolve_hardware_sink(eq) != 0)
        return true;
    return false;
}

bool ah_pw_eq_needs_recovery(const AhPipewireEq *eq)
{
    if (!eq)
        return false;
    if (atomic_load(&eq->disconnected))
        return true;
    if (eq->want_enabled && !eq->core)
        return true;
    return false;
}

int ah_pw_eq_recover(AhPipewireEq *eq)
{
    if (!eq || atomic_load(&eq->shutting_down))
        return -1;

    bool expected = false;
    if (!atomic_compare_exchange_strong(&eq->recover_busy, &expected, true))
        return 0;

    int rc = 0;
    const bool lost = atomic_load(&eq->disconnected) || !eq->core;

    if (lost) {
        disconnect_pw(eq);
        if (connect_pw(eq) != 0) {
            atomic_store(&eq->disconnected, true);
            rc = -1;
            goto out;
        }

        if (eq->want_enabled) {
            pw_thread_loop_lock(eq->loop);
            rc = try_rearm_locked(eq);
            pw_thread_loop_unlock(eq->loop);
        }
        goto out;
    }

    /* Connection alive but graph incomplete (device vanished after resume). */
    if (eq->loop) {
        pw_thread_loop_lock(eq->loop);
        if (graph_needs_rearm(eq))
            rc = try_rearm_locked(eq);
        pw_thread_loop_unlock(eq->loop);
    }

out:
    atomic_store(&eq->recover_busy, false);
    return rc;
}

static void *recover_main(void *arg)
{
    AhPipewireEq *eq = arg;

    while (!atomic_load(&eq->shutting_down)) {
        struct timespec ts = { .tv_sec = 2, .tv_nsec = 0 };
        nanosleep(&ts, NULL);
        if (atomic_load(&eq->shutting_down))
            break;

        bool need = atomic_load(&eq->disconnected) ||
                    (eq->want_enabled && !eq->core);
        /* Claimed, so a recover on another thread can't destroy the loop under us. */
        bool idle = false;
        if (!need && atomic_compare_exchange_strong(&eq->recover_busy, &idle, true)) {
            if (eq->loop && eq->core) {
                pw_thread_loop_lock(eq->loop);
                need = graph_needs_rearm(eq);
                /* A stream never left the speakers: the 2 s wait runs out here. */
                if (!need && eq->enabled && atomic_load(&eq->hw_pending) > 0.f)
                    sync_hw_boost_locked(eq, hw_boost_want(eq), true);
                /* Off but still owing: watch the speakers until the route is back. */
                if (!eq->want_enabled && !eq->hw_proxy && owes(eq))
                    bind_hardware_sink_locked(eq, resolve_hardware_sink(eq), false);
                pw_thread_loop_unlock(eq->loop);
            }
            atomic_store(&eq->recover_busy, false);
        }

        if (need)
            (void)ah_pw_eq_recover(eq);
    }
    return NULL;
}

static void start_recover_thread(AhPipewireEq *eq)
{
    if (eq->recover_started)
        return;
    atomic_store(&eq->shutting_down, false);
    if (pthread_create(&eq->recover_thread, NULL, recover_main, eq) == 0)
        eq->recover_started = true;
}

static void stop_recover_thread(AhPipewireEq *eq)
{
    if (!eq->recover_started)
        return;
    atomic_store(&eq->shutting_down, true);
    pthread_join(eq->recover_thread, NULL);
    eq->recover_started = false;
}

/* ---------- public API ---------- */

AhPipewireEq *ah_pw_eq_create(void)
{
    AhPipewireEq *eq = calloc(1, sizeof(*eq));
    if (!eq)
        return NULL;

    eq->n_bands = 10;
    eq->eq_active = true;
    atomic_init(&eq->dsp_idx, 0);
    atomic_init(&eq->dsp_busy, -1);
    pthread_mutex_init(&eq->dsp_lock, NULL);
    atomic_init(&eq->disconnected, false);
    atomic_init(&eq->shutting_down, false);
    atomic_init(&eq->recover_busy, false);
    eq->sink_vol[0] = 1.f;
    eq->sink_vol[1] = 1.f;
    eq->sink_mute = false;
    atomic_init(&eq->sink_gain_l, 1.f);
    atomic_init(&eq->sink_gain_r, 1.f);
    atomic_init(&eq->hw_part, 1.f);
    atomic_init(&eq->hw_pending, 0.f);
    eq->hw_card_dev = -1;
    eq->hw_route_idx = -1;
    eq->hw_boost_target = 1.f;
    owed_load(eq);
    ah_effects_defaults(&eq->fx);
    ah_advanced_defaults(&eq->adv_state);
    eq->adv = ah_advanced_create();
    if (eq->adv)
        ah_advanced_apply(eq->adv, &eq->adv_state, 48000);
    AhEqBand tmp[AH_EQ_BANDS];
    ah_compose_eq(AH_PROFILE_MUSIC, AH_INTEL_OFF, tmp);
    memcpy(eq->bands, tmp, sizeof(tmp));
    rebuild_dsp(eq);
    reset_dsp_state(eq, 48000);
    (void)connect_pw(eq);
    start_recover_thread(eq);
    return eq;
}

void ah_pw_eq_destroy(AhPipewireEq *eq)
{
    if (!eq)
        return;

    stop_recover_thread(eq);

    eq->want_enabled = false;
    if (eq->loop && eq->core && !atomic_load(&eq->disconnected)) {
        pw_thread_loop_lock(eq->loop);
        if (eq->enabled) {
            eq->enabled = false;
            teardown_graph(eq);
        } else {
            sync_hw_boost_locked(eq, 1.f, true);
            destroy_hw_proxy(eq);
        }
        pw_thread_loop_unlock(eq->loop);
    }

    disconnect_pw(eq);
    ah_advanced_destroy(eq->adv);
    pthread_mutex_destroy(&eq->dsp_lock);
    free(eq);
}

bool ah_pw_eq_is_enabled(const AhPipewireEq *eq)
{
    return eq && eq->enabled;
}

void ah_pw_eq_set_eq_active(AhPipewireEq *eq, bool active)
{
    if (!eq)
        return;
    pthread_mutex_lock(&eq->dsp_lock); /* the RT thread redesigns from these */
    eq->eq_active = active;
    pthread_mutex_unlock(&eq->dsp_lock);
    rebuild_dsp(eq);
    if (eq->loop && eq->core && !atomic_load(&eq->disconnected)) {
        pw_thread_loop_lock(eq->loop);
        sync_hw_boost_locked(eq, eq->enabled ? hw_boost_want(eq) : 1.f, true);
        pw_thread_loop_unlock(eq->loop);
    }
}

int ah_pw_eq_apply_bands(AhPipewireEq *eq, const AhEqBand *bands, int n_bands)
{
    if (!eq || !bands || n_bands < 1)
        return -1;
    if (n_bands > AH_EQ_BANDS_MAX)
        n_bands = AH_EQ_BANDS_MAX;

    pthread_mutex_lock(&eq->dsp_lock);
    eq->n_bands = n_bands;
    memset(eq->bands, 0, sizeof(eq->bands));
    memcpy(eq->bands, bands, sizeof(AhEqBand) * (size_t)n_bands);
    pthread_mutex_unlock(&eq->dsp_lock);

    rebuild_dsp(eq);
    if (eq->loop && eq->core && !atomic_load(&eq->disconnected)) {
        pw_thread_loop_lock(eq->loop);
        sync_hw_boost_locked(eq, eq->enabled ? hw_boost_want(eq) : 1.f, true);
        pw_thread_loop_unlock(eq->loop);
    }
    return 0;
}

int ah_pw_eq_apply_effects(AhPipewireEq *eq, const AhEffectsState *fx)
{
    if (!eq || !fx)
        return -1;
    const bool live = eq->loop && eq->core && !atomic_load(&eq->disconnected);
    if (live)
        pw_thread_loop_lock(eq->loop);
    pthread_mutex_lock(&eq->dsp_lock);
    eq->fx = *fx;
    ah_effects_clamp(&eq->fx);
    pthread_mutex_unlock(&eq->dsp_lock);
    rebuild_dsp(eq); /* first, so the target reads the new preamp */
    if (live) {
        sync_hw_boost_locked(eq, eq->enabled ? hw_boost_want(eq) : 1.f, true);
        pw_thread_loop_unlock(eq->loop);
    }
    return 0;
}

int ah_pw_eq_apply_advanced(AhPipewireEq *eq, const AhAdvancedState *adv)
{
    if (!eq || !adv)
        return -1;
    pthread_mutex_lock(&eq->dsp_lock);
    eq->adv_state = *adv;
    ah_advanced_clamp(&eq->adv_state);
    if (eq->adv)
        ah_advanced_apply(eq->adv, &eq->adv_state,
                          eq->process_rate ? eq->process_rate : 48000);
    pthread_mutex_unlock(&eq->dsp_lock);
    return 0;
}

void ah_pw_eq_advanced_meters(const AhPipewireEq *eq, AhAdvancedMeters *out)
{
    if (!out)
        return;
    if (!eq || !eq->adv) {
        memset(out, 0, sizeof(*out));
        return;
    }
    ah_advanced_meters(eq->adv, out);
}

int ah_pw_eq_enable(AhPipewireEq *eq, bool enabled)
{
    if (!eq)
        return -1;

    eq->want_enabled = enabled;

    if (atomic_load(&eq->disconnected) || !eq->core) {
        if (!enabled)
            return 0;
        if (ah_pw_eq_recover(eq) != 0)
            return -1;
        return eq->enabled ? 0 : -1;
    }

    if (enabled == eq->enabled) {
        if (!enabled)
            return 0;
        if (eq->sink_proxy && eq->filter && eq->n_links >= 4)
            return 0;
    }

    if (connect_pw(eq) != 0)
        return -1;

    pw_thread_loop_lock(eq->loop);

    if (enabled) {
        eq->enabled = true;
        if (arm_graph(eq) != 0) {
            eq->enabled = false;
            teardown_graph(eq);
            pw_thread_loop_unlock(eq->loop);
            return -1;
        }
        pw_thread_loop_unlock(eq->loop);
        return 0;
    }

    eq->enabled = false;
    teardown_graph(eq);
    rebuild_dsp(eq);
    set_err(eq, "");
    pw_thread_loop_unlock(eq->loop);
    return 0;
}
