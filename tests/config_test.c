/* Config saves and core API guards. Runs on a throwaway XDG_CONFIG_HOME with
 * PipeWire stubbed out, so it never touches real settings or audio. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "audiohawk/core.h"

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

struct AhPipewireEq {
    int unused;
};
static AhPipewireEq g_stub;

AhPipewireEq *ah_pw_eq_create(void) { return &g_stub; }
void ah_pw_eq_destroy(AhPipewireEq *eq) { (void)eq; }
int ah_pw_eq_enable(AhPipewireEq *eq, bool on) { (void)eq; (void)on; return 0; }
void ah_pw_eq_set_eq_active(AhPipewireEq *eq, bool on) { (void)eq; (void)on; }
int ah_pw_eq_apply_bands(AhPipewireEq *eq, const AhEqBand *b, int n)
{ (void)eq; (void)b; (void)n; return 0; }
int ah_pw_eq_apply_effects(AhPipewireEq *eq, const AhEffectsState *fx)
{ (void)eq; (void)fx; return 0; }
int ah_pw_eq_apply_advanced(AhPipewireEq *eq, const AhAdvancedState *a)
{ (void)eq; (void)a; return 0; }

static int failures;
#define CHECK(x)                                                   \
    do {                                                           \
        if (!(x)) {                                                \
            fprintf(stderr, "line %d: %s\n", __LINE__, #x);        \
            ++failures;                                            \
        }                                                          \
    } while (0)

static void file_limit(rlim_t bytes)
{
    struct rlimit r;
    getrlimit(RLIMIT_FSIZE, &r);
    r.rlim_cur = bytes;
    setrlimit(RLIMIT_FSIZE, &r);
}

/* A write that dies halfway (disk full, crash) must leave the old file alone. */
static void test_failed_save_keeps_old_file(void)
{
    static AhAppProfileStore apps, apps_back;
    AhSettings s, back;
    ah_settings_defaults(&s);
    s.profile = AH_PROFILE_SLEEP;
    s.start_on_startup = true;
    CHECK(ah_settings_save(&s) == 0);
    ah_app_profiles_init(&apps);
    CHECK(ah_app_profiles_upsert(&apps, "mpv", AH_PROFILE_MOVIE, true) == 0);
    CHECK(ah_autostart_set(true) == 0);
    AhEffectsState fx, fx_back;
    ah_effects_defaults(&fx);
    fx.bass_level = 80;
    CHECK(ah_effects_save(&fx) == 0);
    AhEqualizerState eq, eq_back;
    ah_eq_state_defaults(&eq);
    eq.custom_20[19] = 9.f; /* the last line of the file */
    CHECK(ah_eq_state_save(&eq) == 0);
    static AhAdvancedState adv, adv_back;
    ah_advanced_defaults(&adv);
    adv.on[AH_ADV_TUBE] = true;
    CHECK(ah_advanced_save(&adv) == 0);

    signal(SIGXFSZ, SIG_IGN);
    struct rlimit old;
    getrlimit(RLIMIT_FSIZE, &old);
    file_limit(16);
    const int settings_rc = ah_settings_save(&s);
    const int apps_rc = ah_app_profiles_save(&apps);
    const int autostart_rc = ah_autostart_set(true);
    const int fx_rc = ah_effects_save(&fx);
    const int eq_rc = ah_eq_state_save(&eq);
    const int adv_rc = ah_advanced_save(&adv);
    file_limit(old.rlim_cur);

    CHECK(settings_rc != 0);
    CHECK(apps_rc != 0);
    CHECK(autostart_rc != 0);
    ah_settings_load(&back);
    CHECK(back.profile == AH_PROFILE_SLEEP && back.start_on_startup);
    ah_app_profiles_load(&apps_back);
    CHECK(apps_back.count == 1 && apps_back.entries[0].profile == AH_PROFILE_MOVIE);
    CHECK(ah_autostart_is_installed());

    CHECK(fx_rc != 0);
    CHECK(eq_rc != 0);
    CHECK(adv_rc != 0);
    ah_effects_load(&fx_back);
    CHECK(fx_back.bass_level == 80);
    ah_eq_state_load(&eq_back);
    CHECK(eq_back.custom_20[19] == 9.f);
    ah_advanced_load(&adv_back);
    CHECK(adv_back.on[AH_ADV_TUBE]);
}

/* What plays while following Home is the composed curve, treble cuts included. */
static void test_profiles_keep_their_cuts(void)
{
    static AhCore core;
    CHECK(ah_core_init(&core) == 0);
    for (int p = 0; p < AH_PROFILE_COUNT; ++p) {
        for (int m = 0; m < AH_INTEL_COUNT; ++m) {
            AhEqBand want[AH_EQ_BANDS];
            ah_compose_eq((AhProfileId)p, (AhIntelMode)m, want);
            ah_core_set_profile(&core, (AhProfileId)p);
            ah_core_set_intel(&core, (AhIntelMode)m);
            for (int i = 0; i < AH_EQ_BANDS; ++i)
                CHECK(core.equalizer.bands[i].gain_db == want[i].gain_db);
        }
    }
    ah_core_set_intel(&core, AH_INTEL_OFF);
    ah_core_set_profile(&core, AH_PROFILE_SLEEP);
    CHECK(core.equalizer.bands[9].gain_db == -7.f);
    ah_core_shutdown(&core);
}

static void test_profile_change_keeps_custom_curve(void)
{
    static AhCore core;
    CHECK(ah_core_init(&core) == 0);
    CHECK(ah_core_reset(&core) == 0);
    CHECK(ah_core_set_band_gain(&core, 1, 9.f) == 0);
    ah_core_set_profile(&core, AH_PROFILE_MOVIE); /* leaves the EQ on Custom */
    CHECK(core.equalizer.custom_10[1] == 9.f);

    /* Follow the profile again (the state reset leaves behind), then change it. */
    core.equalizer.follow_profile = true;
    ah_core_set_profile(&core, AH_PROFILE_SLEEP);
    ah_core_set_intel(&core, AH_INTEL_WARM);
    CHECK(core.equalizer.bands[1].gain_db != 9.f);
    ah_core_shutdown(&core);

    CHECK(ah_core_init(&core) == 0);
    CHECK(ah_core_set_eq_preset(&core, AH_EQ_PRESET_CUSTOM) == 0);
    CHECK(core.equalizer.bands[1].gain_db == 9.f);
    ah_core_shutdown(&core);
}

/* Dotfile managers symlink config files; saving must not replace the link. */
static void test_save_follows_symlink(void)
{
    char path[640], real[640];
    snprintf(path, sizeof(path), "%s/settings.conf", ah_config_dir());
    snprintf(real, sizeof(real), "%s/settings.real", ah_config_dir());
    CHECK(rename(path, real) == 0 && symlink(real, path) == 0);
    AhSettings s, back;
    ah_settings_defaults(&s);
    s.profile = AH_PROFILE_GAME;
    CHECK(ah_settings_save(&s) == 0);
    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISLNK(st.st_mode));
    ah_settings_load(&back);
    CHECK(back.profile == AH_PROFILE_GAME);
}

static void test_app_names(void)
{
    static AhAppProfileStore apps;
    char longname[AH_APP_NAME_MAX + 10];
    memset(longname, 'x', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    ah_app_profiles_init(&apps);
    CHECK(ah_app_profiles_upsert(&apps, "a|3|1", AH_PROFILE_MUSIC, true) != 0);
    CHECK(ah_app_profiles_upsert(&apps, "a\nevil", AH_PROFILE_MUSIC, true) != 0);
    CHECK(ah_app_profiles_upsert(&apps, longname, AH_PROFILE_MUSIC, true) != 0);
    CHECK(apps.count == 0);
}

static void test_core_rejects_bad_values(void)
{
    static AhCore core;
    CHECK(ah_core_init(&core) == 0);
    const float before = core.equalizer.bands[1].gain_db;
    CHECK(ah_core_set_band_gain(&core, 1, NAN) != 0);
    CHECK(core.equalizer.bands[1].gain_db == before);
    ah_core_set_profile(&core, (AhProfileId)99);
    CHECK(core.settings.profile == AH_PROFILE_MUSIC);
    ah_core_set_intel(&core, (AhIntelMode)99);
    CHECK(core.settings.intel == AH_INTEL_OFF);
    CHECK(ah_core_set_eq_preset(&core, (AhEqPresetId)500) != 0);
    ah_core_shutdown(&core);
}

static void check_music_chain(const AhCore *core)
{
    const AhProfileDef *def = ah_profile_by_id(AH_PROFILE_MUSIC);
    CHECK(core->effects.bass_level == def->fx.bass_level);
    CHECK(core->advanced.on[AH_ADV_CENTRE_PUNCH]);
    CHECK(core->advanced.on[AH_ADV_STEREO_IMAGE]);
}

/* Must run first: it needs a config dir with no settings.conf. */
static void test_first_run_and_reset_apply_the_profile(void)
{
    static AhCore core;
    CHECK(ah_core_init(&core) == 0);
    check_music_chain(&core);

    /* Only the first run does that. Later starts keep what the user set. */
    AhAdvancedState off = core.advanced;
    memset(off.on, 0, sizeof(off.on));
    CHECK(ah_core_set_advanced(&core, &off) == 0);
    ah_core_shutdown(&core);
    CHECK(ah_core_init(&core) == 0);
    CHECK(!core.advanced.on[AH_ADV_CENTRE_PUNCH]);

    CHECK(ah_core_reset(&core) == 0);
    check_music_chain(&core);
    ah_core_shutdown(&core);
}

static void set_per_app(AhCore *core, bool on, const char *app)
{
    AhAdvancedState s = core->advanced;
    s.per_app = on;
    snprintf(s.app_name, sizeof(s.app_name), "%s", app);
    ah_core_set_advanced(core, &s);
}

static void test_per_app_enable_loads_saved_chain(void)
{
    static AhCore core;
    CHECK(ah_core_init(&core) == 0);
    CHECK(ah_core_reset(&core) == 0);

    set_per_app(&core, true, "firefox");
    AhAdvancedState s = core.advanced;
    memset(s.on, 0, sizeof(s.on));
    s.on[AH_ADV_TUBE] = true;
    ah_advanced_store_app(&s);
    ah_core_set_advanced(&core, &s);
    set_per_app(&core, false, "firefox");
    ah_core_set_profile(&core, AH_PROFILE_MUSIC);

    /* Across a restart too. */
    ah_core_shutdown(&core);
    CHECK(ah_core_init(&core) == 0);
    set_per_app(&core, true, "firefox");
    CHECK(core.advanced.on[AH_ADV_TUBE]);
    CHECK(!core.advanced.on[AH_ADV_CENTRE_PUNCH]);

    /* An app with no saved chain keeps the current one. */
    set_per_app(&core, false, "firefox");
    ah_core_set_profile(&core, AH_PROFILE_MUSIC);
    set_per_app(&core, true, "steam");
    CHECK(core.advanced.on[AH_ADV_CENTRE_PUNCH]);

    /* A profile picked while per-app is on belongs to that app. */
    ah_core_set_profile(&core, AH_PROFILE_MOVIE);
    set_per_app(&core, false, "steam");
    ah_core_set_profile(&core, AH_PROFILE_MUSIC);
    set_per_app(&core, true, "steam");
    CHECK(core.advanced.on[AH_ADV_HALL]);
    ah_core_shutdown(&core);
}

/* An AppImage's own binary lives in a /tmp mount that is gone after a reboot. */
static void test_autostart_uses_appimage(void)
{
    char self[4096], path[640], line[4300], want[4300];
    const ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    CHECK(n > 0);
    self[n > 0 ? n : 0] = '\0';
    char *slash = strrchr(self, '/');
    if (slash)
        *slash = '\0';
    snprintf(path, sizeof(path), "%s/autostart/audiohawk.desktop",
             getenv("XDG_CONFIG_HOME"));

    setenv("APPIMAGE", "/opt/My Apps/AudioHawk.AppImage", 1);
    /* Ours when we run from inside APPDIR, else it was inherited from another app. */
    const char *appdirs[] = { self, "/tmp/.mount_other" };
    for (int i = 0; i < 2; ++i) {
        setenv("APPDIR", appdirs[i], 1);
        CHECK(ah_autostart_set(true) == 0);
        snprintf(want, sizeof(want), "Exec=\"%s\" --background\n", getenv("APPIMAGE"));
        bool found = false;
        FILE *f = fopen(path, "r");
        CHECK(f != NULL);
        while (f && fgets(line, sizeof(line), f))
            found = found || strcmp(line, want) == 0;
        if (f)
            fclose(f);
        CHECK(found == (i == 0));
    }
    unsetenv("APPIMAGE");
    unsetenv("APPDIR");
}

int main(void)
{
    char dir[] = "/tmp/audiohawk-config-test-XXXXXX";
    if (!mkdtemp(dir) || setenv("XDG_CONFIG_HOME", dir, 1) != 0)
        return 1;

    test_first_run_and_reset_apply_the_profile();
    test_per_app_enable_loads_saved_chain();
    test_autostart_uses_appimage();
    test_failed_save_keeps_old_file();
    test_save_follows_symlink();
    test_app_names();
    test_core_rejects_bad_values();
    test_profiles_keep_their_cuts();
    test_profile_change_keeps_custom_curve();

    static const char *files[] = {
        "audiohawk/settings.conf", "audiohawk/settings.real", "audiohawk/effects.conf",
        "audiohawk/advanced.conf", "audiohawk/equalizer.conf", "audiohawk/app_profiles.conf",
        "autostart/audiohawk.desktop", "audiohawk", "autostart", ""
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        char path[640];
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        remove(path);
    }
    return failures ? 1 : 0;
}
