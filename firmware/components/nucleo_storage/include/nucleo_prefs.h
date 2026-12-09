// Persistent device preferences (brightness / volume / mute) that must survive a reboot, mirroring
// the way nucleo_i18n persists the system language. The single source of truth is the shared SD
// settings.json — the SAME keys the web Settings app already writes (power.display_brightness,
// power.volume) plus power.muted — so the native and web surfaces agree across a reboot.
//
// This module is a storage LEAF: it only touches the SD + cJSON and exchanges plain values by
// pointer, so it never depends on nucleo_app (brightness owner) or nucleo_audio (volume/mute owner).
// The caller reads the values at boot and pushes them into those owners' live setters, and calls the
// save function from the deliberate user-facing controls (Control Center, native settings, ANIMA).
//
// Persistence survives a SYSTEM UPDATE by construction: an OTA rewrites only the flash app image and
// never the SD, and tools/sd-sync.ps1 excludes settings.json (and all of system/config) from the SD
// payload, so a release never clobbers the user's saved prefs. Provision only creates directories +
// volume.json — it never writes settings.json. The only writer of these keys is nucleo_prefs_save.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Read the saved prefs from settings.json (call after the SD is mounted). Each out-param is written
// ONLY when its key is present and valid, so pass the current defaults in — a missing key leaves the
// default untouched. Returns true if the file parsed (even if some keys were absent), false if there
// is no readable/parseable settings.json. NULL out-params are allowed.
bool nucleo_prefs_load(int *brightness, int *volume, bool *muted);

// Persist the given prefs into settings.json under the power.* section, read-modify-write so every
// other key the web Settings app owns is preserved. Atomic-ish tmp+rename swap, same as nucleo_i18n.
void nucleo_prefs_save(int brightness, int volume, bool muted);

// External display settings (settings.json "display": external, external_controller, external_rotation,
// external_mhz, external_mirror, external_invert, external_touch, external_touch_cal, external_primary, external_fit, external_layout, external_rgb, external_diag, external_pins{cs,dc,rst,t_cs,t_irq,bl}).
// Same contract as nucleo_prefs_load: pass the defaults in, each out-param is written only when its key
// is present (invert/rgb become 0/1 from a JSON bool). pins[] order: cs, dc, rst, t_cs, t_irq, bl. Values
// are NOT validated here — the consumer (nucleo_ui's extdisp) owns the pin rules.
bool nucleo_prefs_load_extdisp(char *mode, size_t mode_len, char *ctrl, size_t ctrl_len, int *rotation, int *mhz,
                               bool *mirror, int *invert, int *rgb, bool *diag, int pins[6],
                               bool *touch_input, int touch_cal[7], bool *has_cal, bool *primary, bool *fit,
                               char *layout, size_t layout_len);

// How the last nucleo_prefs_load_extdisp() found settings.json, for the external display report: "read",
// "read, but ..." (no "display" object, or more than one: only the first is used), or why it could not be
// read: "missing", "empty", "too large (over 16 KB)", "out of memory", "invalid JSON" (then *line = the
// 1-based line where the parser stopped, else 0), "not read". Not "read..." = every display.* key at default.
const char *nucleo_prefs_extdisp_source(int *line);

// Store the touch calibration ([rotation, a, b, c, d, e, f], see extdisp_touch.h) as
// "display.external_touch_cal", preserving every other key. False if it could not be written.
bool nucleo_prefs_save_extdisp_cal(const int cal[7]);
// One "display.<key>" value (the Settings app's second-screen page), every other key preserved.
bool nucleo_prefs_save_display_bool(const char *key, bool v);
bool nucleo_prefs_save_display_int(const char *key, int v);
bool nucleo_prefs_save_display_str(const char *key, const char *v);
// Read one numeric "display.<key>": *v is written only when the key is present (pass the default in).
bool nucleo_prefs_load_display_int(const char *key, int *v);

#ifdef __cplusplus
}
#endif
