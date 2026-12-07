// SPDX-License-Identifier: GPL-2.0-only
// Native kaiHEN hot-reload state machine for ounce-hbmenu Settings.
#include "hen_reload.h"

#include <kaihen.h>
#include <switch/arm/counter.h>

#include <stdio.h>
#include <string.h>

extern u32 __nx_applet_exit_mode;

#define BEGIN_SECONDS 15
#define RELOAD_SECONDS 120

typedef struct {
    char title[64];
    char text[640];
    float fraction;
    bool locked;
    u64 reload_start;
    bool finished;
    bool good;
    bool exit_home;
} WorkerState;

static Service s_hen;
static Result s_hen_result = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
static Mutex s_lock;
static bool s_lock_init;
static WorkerState s_worker;
static Thread s_thread;
static bool s_thread_active;
static HbHenReloadPhase s_phase = HbHenReload_Idle;
static bool s_confirm_cancel;
static bool s_home_blocked;

void hbHenReloadInit(void) {
    if (!s_lock_init) {
        mutexInit(&s_lock);
        s_lock_init = true;
    }
    Service ro = {0};
    s_hen_result = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(s_hen_result))
        s_hen_result = kaihenOpenHomebrewSession(&ro, &s_hen);
}

static void setHomeBlocked(bool block) {
    if (block == s_home_blocked)
        return;
    s_home_blocked = block;
    if (block)
        appletBeginBlockingHomeButtonShortAndLongPressed(0);
    else
        appletEndBlockingHomeButtonShortAndLongPressed();
}

void hbHenReloadExit(void) {
    setHomeBlocked(false);
    if (s_hen.session) {
        svcCloseHandle(s_hen.session);
        memset(&s_hen, 0, sizeof(s_hen));
    }
}

bool hbHenReloadIsActive(void) {
    return s_phase != HbHenReload_Idle;
}

void hbHenReloadOpenConfirm(void) {
    if (s_phase != HbHenReload_Idle)
        return;
    s_phase = HbHenReload_Confirm;
    s_confirm_cancel = false;
}

static void showProgress(const char* title, const char* text, float fraction) {
    mutexLock(&s_lock);
    snprintf(s_worker.title, sizeof(s_worker.title), "%s", title);
    snprintf(s_worker.text, sizeof(s_worker.text), "%s", text);
    s_worker.fraction = fraction;
    mutexUnlock(&s_lock);
}

static void lockHome(void) {
    mutexLock(&s_lock);
    s_worker.locked = true;
    mutexUnlock(&s_lock);
}

static void finishWorker(bool good, bool exit_home, const char* title, const char* text) {
    mutexLock(&s_lock);
    if (!s_worker.finished) {
        snprintf(s_worker.title, sizeof(s_worker.title), "%s", title);
        snprintf(s_worker.text, sizeof(s_worker.text), "%s", text);
        s_worker.good = good;
        s_worker.exit_home = exit_home;
        s_worker.finished = true;
    }
    mutexUnlock(&s_lock);
}

static const char* stageText(u32 stage) {
    switch (stage) {
    case HenReloadStage_CheckRo:
    case HenReloadStage_StartProcess:
    case HenReloadStage_HandOver:
        return "Starting the new kaiHEN";
    case HenReloadStage_CheckIdle:
    case HenReloadStage_LayeredFs:
        return "Taking out LayeredFS";
    case HenReloadStage_Plugins:
        return "Closing the plugins";
    case HenReloadStage_SwitchRo:
    case HenReloadStage_Finish:
        return "Switching to the new kaiHEN";
    default:
        return "Preparing";
    }
}

static bool followOldHen(void) {
    char text[640];
    const u64 deadline = armGetSystemTick() + armNsToTicks(BEGIN_SECONDS * 1000000000ull);
    HenReloadStatus status = {0};
    while (R_SUCCEEDED(henGetReloadStatus(&s_hen, &status))) {
        const bool busy = status.phase == HenReloadPhase_Waiting &&
            armGetSystemTick() > deadline && R_SUCCEEDED(henCancelReload(&s_hen));
        if (busy || status.phase == HenReloadPhase_Failed) {
            if (busy) {
                snprintf(text, sizeof(text),
                         "kaiHEN is busy. Nothing was reloaded. Try again.");
            } else {
                snprintf(text, sizeof(text),
                         "The old kaiHEN is still running (step %u, 0x%x). "
                         "/kaihen/hen-reload.txt says more.",
                         status.stage, status.result);
            }
            finishWorker(false, false, "The reload failed", text);
            return false;
        }
        showProgress("Reloading kaiHEN", stageText(status.stage),
                     0.05f + 0.07f * (float)status.stage);
        svcSleepThread(50000000);
    }
    return true;
}

static void workerMain(void* arg) {
    (void)arg;
    char text[640];

    if (R_FAILED(s_hen_result) || !s_hen.session) {
        snprintf(text, sizeof(text),
                 "Could not connect to kaiHEN (0x%x). Restart the console.",
                 (unsigned)s_hen_result);
        finishWorker(false, false, "The reload failed", text);
        return;
    }

    lockHome();
    showProgress("Reloading kaiHEN", "Preparing", 0.0f);
    Service next = {0};
    Result rc = henReloadFromApplication(&s_hen, &next);
    if (rc == KAIHEN_RESULT_UNKNOWN_COMMAND) {
        snprintf(text, sizeof(text),
                 "The running kaiHEN cannot reload itself. Restart the console once.");
        finishWorker(false, false, "Restart needed", text);
        return;
    }
    if (R_FAILED(rc)) {
        snprintf(text, sizeof(text),
                 "kaiHEN cannot reload now (0x%x). Try again; if it stays so, "
                 "restart the console.", (unsigned)rc);
        finishWorker(false, false, "The reload failed", text);
        return;
    }

    mutexLock(&s_lock);
    s_worker.reload_start = armGetSystemTick();
    mutexUnlock(&s_lock);

    if (!followOldHen()) {
        svcCloseHandle(next.session);
        return;
    }

    HenReloadStatus status = {0};
    while (R_SUCCEEDED(rc = henGetReloadStatus(&next, &status)) &&
           status.phase != HenReloadPhase_Finished &&
           status.phase != HenReloadPhase_Failed) {
        const char* msg = status.stage == HenReloadStage_ReplaceRo
            ? "Reloading RO"
            : status.phase == HenReloadPhase_Plugins
                  ? "Setting up LayeredFS and starting the plugins"
                  : "Waiting for the new kaiHEN";
        showProgress("Reloading kaiHEN", msg,
                     status.phase == HenReloadPhase_Plugins ? 0.8f : 0.7f);
        svcSleepThread(50000000);
    }

    if (R_SUCCEEDED(rc) && status.phase == HenReloadPhase_Failed) {
        svcCloseHandle(next.session);
        snprintf(text, sizeof(text),
                 "The new RO does not answer (0x%x). Restart the console.",
                 (unsigned)status.result);
        finishWorker(false, true, "The reload failed", text);
        return;
    }

    HenLayeredFsStatus layeredfs = {0};
    if (R_SUCCEEDED(rc))
        rc = henGetLayeredFsStatus(&next, &layeredfs);
    svcCloseHandle(next.session);
    if (R_FAILED(rc)) {
        snprintf(text, sizeof(text),
                 "The new kaiHEN does not answer (0x%x). Restart the console.",
                 (unsigned)rc);
        finishWorker(false, true, "The reload failed", text);
        return;
    }

    const bool mods_lost = layeredfs.phase != HenLayeredFsPhase_Ready &&
        !(layeredfs.phase == HenLayeredFsPhase_Disabled &&
          layeredfs.disabled_reason == HenLayeredFsDisabledReason_UserSwitch);
    char failed[48] = "";
    if (status.plugins_failed)
        snprintf(failed, sizeof(failed), ", %u failed", status.plugins_failed);
    char ro_kept[80] = "";
    if (status.stage == HenReloadStage_ReplaceRo) {
        snprintf(ro_kept, sizeof(ro_kept),
                 "\nRO was not reloaded (0x%x): restart the console.",
                 (unsigned)status.result);
    }
    snprintf(text, sizeof(text), "Plugins: %u started%s.%s%s",
             status.plugins_started, failed,
             mods_lost ? "\nMods are off until the console restarts." : "", ro_kept);
    finishWorker(!ro_kept[0], true, "kaiHEN reload complete", text);
}

static void startWorker(void) {
    if (!s_lock_init) {
        mutexInit(&s_lock);
        s_lock_init = true;
    }
    memset(&s_worker, 0, sizeof(s_worker));
    s_worker.fraction = -1.0f;
    snprintf(s_worker.title, sizeof(s_worker.title), "Reloading kaiHEN");
    snprintf(s_worker.text, sizeof(s_worker.text), "Preparing");

    if (R_FAILED(threadCreate(&s_thread, workerMain, NULL, NULL, 0x20000, 0x2c, -2))) {
        finishWorker(false, false, "The reload failed", "Could not start the reload thread.");
        s_phase = HbHenReload_Result;
        return;
    }
    if (R_FAILED(threadStart(&s_thread))) {
        threadClose(&s_thread);
        finishWorker(false, false, "The reload failed", "Could not start the reload thread.");
        s_phase = HbHenReload_Result;
        return;
    }
    s_thread_active = true;
    appletSetAutoSleepDisabled(true);
    s_phase = HbHenReload_Busy;
}

bool hbHenReloadUpdate(u64 down) {
    if (s_phase == HbHenReload_Confirm) {
        if (down & HidNpadButton_AnyLeft)
            s_confirm_cancel = false;
        else if (down & HidNpadButton_AnyRight)
            s_confirm_cancel = true;
        else if (down & HidNpadButton_B)
            s_phase = HbHenReload_Idle;
        else if (down & HidNpadButton_A) {
            if (s_confirm_cancel)
                s_phase = HbHenReload_Idle;
            else
                startWorker();
        }
        return false;
    }

    if (s_phase == HbHenReload_Busy) {
        mutexLock(&s_lock);
        const u64 start = s_worker.reload_start;
        if (!s_worker.finished && start &&
            armGetSystemTick() - start > armNsToTicks(RELOAD_SECONDS * 1000000000ull)) {
            snprintf(s_worker.title, sizeof(s_worker.title), "The reload is stuck");
            snprintf(s_worker.text, sizeof(s_worker.text),
                     "kaiHEN did not finish. Restart the console.");
            s_worker.exit_home = true;
            s_worker.finished = true;
            s_worker.good = false;
            // Worker still waits on HEN: leave it detached.
            s_thread_active = false;
        }
        const bool locked = s_worker.locked;
        const bool finished = s_worker.finished;
        mutexUnlock(&s_lock);

        setHomeBlocked(locked && !finished);
        if (finished) {
            if (s_thread_active) {
                threadWaitForExit(&s_thread);
                threadClose(&s_thread);
                s_thread_active = false;
            }
            appletSetAutoSleepDisabled(false);
            s_phase = HbHenReload_Result;
        }
        return false;
    }

    if (s_phase == HbHenReload_Result) {
        mutexLock(&s_lock);
        const bool exit_home = s_worker.exit_home;
        mutexUnlock(&s_lock);
        if (down & HidNpadButton_A) {
            if (exit_home) {
                __nx_applet_exit_mode = 1;
                s_phase = HbHenReload_Idle;
                return true;
            }
            s_phase = HbHenReload_Idle;
        } else if (!exit_home && (down & HidNpadButton_B)) {
            s_phase = HbHenReload_Idle;
        }
    }
    return false;
}

void hbHenReloadGetView(HbHenReloadView* out) {
    memset(out, 0, sizeof(*out));
    out->phase = s_phase;
    out->confirm_cancel = s_confirm_cancel;
    if (s_lock_init) {
        mutexLock(&s_lock);
        snprintf(out->title, sizeof(out->title), "%s", s_worker.title);
        snprintf(out->text, sizeof(out->text), "%s", s_worker.text);
        out->fraction = s_worker.fraction;
        out->locked = s_worker.locked;
        out->good = s_worker.good;
        out->exit_home = s_worker.exit_home;
        mutexUnlock(&s_lock);
    }
}
