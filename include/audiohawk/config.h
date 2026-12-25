#ifndef AUDIOHAWK_CONFIG_H
#define AUDIOHAWK_CONFIG_H

#include "audiohawk/profiles.h"
#include <stdbool.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool eq_enabled;
    AhProfileId profile;
    AhIntelMode intel;
    bool auto_switch_profiles;
    bool per_device_memory;
    bool start_on_startup;
} AhSettings;

void ah_settings_defaults(AhSettings *s);

/* ~/.config/audiohawk/settings.conf */
/* Returns 1 on first run (no settings.conf yet). */
int ah_settings_load(AhSettings *s);
int ah_settings_save(const AhSettings *s);

const char *ah_config_dir(void);

/* Crash-safe saves: write to the returned temp file, then ah_save_close() swaps
 * it in. A failed write returns -1 and leaves the old file as it was. */
FILE *ah_save_open(const char *path);
int ah_save_close(FILE *f, const char *path);

/* XDG autostart (~/.config/autostart/audiohawk.desktop). */
bool ah_autostart_is_installed(void);
int ah_autostart_set(bool enabled);

#ifdef __cplusplus
}
#endif

#endif /* AUDIOHAWK_CONFIG_H */
