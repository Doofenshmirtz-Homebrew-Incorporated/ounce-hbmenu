/* SPDX-License-Identifier: ISC
 * Switch 2 kaiHEN plugin discovery, lifecycle actions (Start/Stop/Restart/Force
 * Stop), new-file detection, and flags/manual.flag boot-start control.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <kaihen.h>

#define HB_PLUGIN_FOLDER "sdmc:/kaihen/plugins"

typedef struct {
    char name[HEN_PLUGIN_NAME_SIZE];
    bool on_sd;
    bool is_nro;
    bool changed;
    bool start_at_boot;
    bool ipc_only;
    bool disabled_crash;
    u32  state; /* HenPluginState */
} HbManagedPlugin;

/// Scans sdmc:/kaihen/plugins and queries HEN for running plugins and states.
/// `hen` may be NULL if HEN is unavailable (only SD plugins are returned).
int hbPluginManagerScan(Service* hen, HbManagedPlugin* out, int max_count);

/// Human-readable status string ("Running", "Running (new file)", "Stopped", ...).
const char* hbPluginManagerStateText(const HbManagedPlugin* plugin);

/// Runs Start / Stop / Restart / ForceStop via HEN and waits for completion.
/// Writes a human-readable result into `msg` (if non-NULL).
bool hbPluginManagerRunAction(const char* name, HenPluginAction action,
                              char* msg, size_t msg_size);

/// Creates or deletes /kaihen/plugins/<name>/flags/manual.flag.
bool hbPluginManagerSetStartAtBoot(const char* name, bool enable,
                                   char* err, size_t err_size);
