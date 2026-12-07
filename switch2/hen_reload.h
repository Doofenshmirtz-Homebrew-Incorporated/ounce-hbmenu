// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <switch.h>
#include <stdbool.h>

typedef enum {
    HbHenReload_Idle = 0,
    HbHenReload_Confirm,
    HbHenReload_Busy,
    HbHenReload_Result,
} HbHenReloadPhase;

typedef struct {
    HbHenReloadPhase phase;
    bool confirm_cancel;
    char title[64];
    char text[640];
    float fraction;
    bool locked;
    bool good;
    bool exit_home;
} HbHenReloadView;

/// Opens RO + HEN homebrew session at startup so it remains valid during reload.
void hbHenReloadInit(void);

/// Closes the HEN homebrew session on normal exit.
void hbHenReloadExit(void);

/// True when the reload confirmation, progress, or result overlay is active.
bool hbHenReloadIsActive(void);

/// Opens the "Reload kaiHEN?" confirmation overlay.
void hbHenReloadOpenConfirm(void);

/// Advances the reload state machine and handles controller input.
/// Returns true when hbmenu should exit to the HOME Menu (__nx_applet_exit_mode = 1).
bool hbHenReloadUpdate(u64 down);

/// Copies the current view state for rendering.
void hbHenReloadGetView(HbHenReloadView* out);
