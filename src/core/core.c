#include "audiohawk/core.h"

#include <math.h>
#include <string.h>

int ah_core_sync_pipeline(AhCore *core)
{
    if (!core || !core->eq)
        return -1;

    /* Master gate: Equalizer toggle. Effects only run while EQ is on. */
    const bool want = core->settings.eq_enabled;

    ah_pw_eq_set_eq_active(core->eq, want);
    (void)ah_pw_eq_apply_bands(core->eq,
                               core->equalizer.bands,
                               (int)core->equalizer.band_count);

    if (want) {
        (void)ah_pw_eq_apply_effects(core->eq, &core->effects);
        (void)ah_pw_eq_apply_advanced(core->eq, &core->advanced);
    } else {
        AhEffectsState bypass;
        ah_effects_defaults(&bypass);
        (void)ah_pw_eq_apply_effects(core->eq, &bypass);
        AhAdvancedState adv_off;
        ah_advanced_defaults(&adv_off);
        (void)ah_pw_eq_apply_advanced(core->eq, &adv_off);
    }

    /* A failed arm (PipeWire still starting at login) keeps the user's choice; the
     * recovery thread arms the graph once PipeWire answers. */
    return ah_pw_eq_enable(core->eq, want);
}

int ah_core_apply_listening(AhCore *core)
{
    if (!core)
        return -1;

    AhEqBand curve[AH_EQ_BANDS];
    ah_compose_eq(core->settings.profile, core->settings.intel, curve);
    ah_eq_from_profile_curve(&core->equalizer, curve);
    return ah_core_refresh_eq(core);
}

/* The profile's effects and Advanced chain. Profiles set the sound, not the loudness. */
static void load_profile_chain(AhCore *core, const AhProfileDef *def)
{
    const int boost = core->effects.volume_boost;
    core->effects = def->fx;
    core->effects.volume_boost = boost;
    ah_effects_clamp(&core->effects);
    ah_advanced_apply_set(&core->advanced, def->adv);
    ah_advanced_clamp(&core->advanced);
    ah_advanced_store_app(&core->advanced); /* no-op unless per-app is on */
}

/* Per-app was just turned on: bring back the app's saved chain. An app still at
 * the defaults never had one, so it takes the current chain. */
static void load_app_chain(AhAdvancedState *s)
{
    AhAdvancedState def, saved = *s;
    ah_advanced_defaults(&def);
    saved.per_app = false; /* so select_app doesn't store the current chain first */
    ah_advanced_select_app(&saved, s->app_name);
    if (memcmp(saved.on, def.on, sizeof(def.on)) != 0 ||
        memcmp(saved.param, def.param, sizeof(def.param)) != 0) {
        memcpy(s->on, saved.on, sizeof(s->on));
        memcpy(s->param, saved.param, sizeof(s->param));
        s->preset = 0;
    }
    ah_advanced_store_app(s);
}

int ah_core_init(AhCore *core)
{
    if (!core)
        return -1;

    memset(core, 0, sizeof(*core));
    const bool first_run = ah_settings_load(&core->settings) == 1;
    ah_app_profiles_load(&core->app_profiles);
    ah_eq_state_load(&core->equalizer);
    ah_effects_load(&core->effects);
    ah_advanced_load(&core->advanced);
    if (first_run)
        load_profile_chain(core, ah_profile_by_id(core->settings.profile));

    core->eq = ah_pw_eq_create();
    if (!core->eq)
        return -1;

    /* Keep XDG autostart file in sync with the saved preference. */
    (void)ah_autostart_set(core->settings.start_on_startup);

    if (core->equalizer.follow_profile)
        (void)ah_core_apply_listening(core);
    else
        (void)ah_core_refresh_eq(core);

    (void)ah_core_sync_pipeline(core);
    /* Write settings.conf now so the next start isn't a first run again. */
    if (first_run)
        (void)ah_core_persist(core);
    return 0;
}

void ah_core_shutdown(AhCore *core)
{
    if (!core)
        return;
    ah_core_persist(core);
    if (core->eq) {
        ah_pw_eq_destroy(core->eq);
        core->eq = NULL;
    }
}

int ah_core_refresh_eq(AhCore *core)
{
    if (!core || !core->eq)
        return -1;

    ah_pw_eq_set_eq_active(core->eq, core->settings.eq_enabled);
    return ah_pw_eq_apply_bands(core->eq,
                                core->equalizer.bands,
                                (int)core->equalizer.band_count);
}

int ah_core_apply_effects(AhCore *core)
{
    if (!core || !core->eq)
        return -1;
    return ah_core_sync_pipeline(core);
}

int ah_core_set_effects(AhCore *core, const AhEffectsState *fx)
{
    if (!core || !fx)
        return -1;
    core->effects = *fx;
    ah_effects_clamp(&core->effects);
    int r = ah_core_sync_pipeline(core);
    ah_effects_save(&core->effects);
    return r;
}

int ah_core_set_advanced(AhCore *core, const AhAdvancedState *adv)
{
    if (!core || !adv)
        return -1;
    const bool enabling = adv->per_app && !core->advanced.per_app;
    core->advanced = *adv;
    ah_advanced_clamp(&core->advanced);
    if (enabling)
        load_app_chain(&core->advanced);
    int r = ah_core_sync_pipeline(core);
    ah_advanced_save(&core->advanced);
    return r;
}

int ah_core_persist(AhCore *core)
{
    if (!core)
        return -1;
    int a = ah_settings_save(&core->settings);
    int b = ah_app_profiles_save(&core->app_profiles);
    int c = ah_eq_state_save(&core->equalizer);
    int d = ah_effects_save(&core->effects);
    int e = ah_advanced_save(&core->advanced);
    return (a == 0 && b == 0 && c == 0 && d == 0 && e == 0) ? 0 : -1;
}

int ah_core_reset(AhCore *core)
{
    if (!core)
        return -1;
    const AhSettings keep = core->settings;
    ah_settings_defaults(&core->settings);
    core->settings.eq_enabled = keep.eq_enabled;
    core->settings.start_on_startup = keep.start_on_startup;
    ah_app_profiles_init(&core->app_profiles);
    ah_eq_state_defaults(&core->equalizer);
    ah_effects_defaults(&core->effects);
    ah_advanced_defaults(&core->advanced);
    load_profile_chain(core, ah_profile_by_id(core->settings.profile));

    if (core->equalizer.follow_profile)
        (void)ah_core_apply_listening(core);
    else
        (void)ah_core_refresh_eq(core);
    (void)ah_core_sync_pipeline(core);
    return ah_core_persist(core);
}

int ah_core_set_eq_enabled(AhCore *core, bool enabled)
{
    if (!core || !core->eq)
        return -1;

    core->settings.eq_enabled = enabled;
    if (enabled) {
        if (core->equalizer.follow_profile)
            ah_core_apply_listening(core);
        else
            ah_core_refresh_eq(core);
    }

    if (ah_core_sync_pipeline(core) != 0 && enabled) {
        /* The switch flips back off, so drop the intent too or recovery arms it behind the UI. */
        core->settings.eq_enabled = false;
        (void)ah_core_sync_pipeline(core);
        return -1;
    }
    return ah_settings_save(&core->settings);
}

int ah_core_set_profile(AhCore *core, AhProfileId profile)
{
    if (!core)
        return -1;
    const AhProfileDef *def = ah_profile_by_id(profile);
    core->settings.profile = def->id;
    load_profile_chain(core, def);
    ah_core_apply_listening(core);
    ++core->profile_serial;
    int r = ah_core_sync_pipeline(core);
    ah_settings_save(&core->settings);
    ah_eq_state_save(&core->equalizer);
    ah_effects_save(&core->effects);
    ah_advanced_save(&core->advanced);
    return r;
}

int ah_core_set_intel(AhCore *core, AhIntelMode intel)
{
    if (!core)
        return -1;
    core->settings.intel = ah_intel_by_id(intel)->id;
    int r = ah_core_apply_listening(core);
    ah_settings_save(&core->settings);
    ah_eq_state_save(&core->equalizer);
    return r;
}

int ah_core_set_auto_switch(AhCore *core, bool enabled)
{
    if (!core)
        return -1;
    core->settings.auto_switch_profiles = enabled;
    return ah_settings_save(&core->settings);
}

int ah_core_set_per_device_memory(AhCore *core, bool enabled)
{
    if (!core)
        return -1;
    core->settings.per_device_memory = enabled;
    return ah_settings_save(&core->settings);
}

int ah_core_set_start_on_startup(AhCore *core, bool enabled)
{
    if (!core)
        return -1;
    if (ah_autostart_set(enabled) != 0)
        return -1;
    core->settings.start_on_startup = enabled;
    return ah_settings_save(&core->settings);
}

int ah_core_set_eq_preset(AhCore *core, AhEqPresetId preset)
{
    if (!core || (int)preset < 0 || (int)preset >= AH_EQ_PRESET_COUNT)
        return -1;
    ah_eq_apply_preset(&core->equalizer, preset);
    int r = ah_core_refresh_eq(core);
    ah_eq_state_save(&core->equalizer);
    return r;
}

int ah_core_set_band_count(AhCore *core, AhBandCount count)
{
    if (!core)
        return -1;

    bool follow = core->equalizer.follow_profile;
    ah_eq_set_band_count(&core->equalizer, count);

    int r = follow ? ah_core_apply_listening(core) : ah_core_refresh_eq(core);
    ah_eq_state_save(&core->equalizer);
    return r;
}

int ah_core_set_eq_view(AhCore *core, AhEqViewMode view)
{
    if (!core)
        return -1;
    core->equalizer.view = view;
    return ah_eq_state_save(&core->equalizer);
}

int ah_core_set_band_gain(AhCore *core, int index, float gain_db)
{
    if (!core)
        return -1;
    if (index < 0 || index >= (int)core->equalizer.band_count || isnan(gain_db))
        return -1;

    if (gain_db > 12.f)
        gain_db = 12.f;
    if (gain_db < -12.f)
        gain_db = -12.f;

    core->equalizer.bands[index].gain_db = gain_db;
    ah_eq_mark_custom(&core->equalizer);
    int r = ah_core_refresh_eq(core);
    ah_eq_state_save(&core->equalizer);
    return r;
}
