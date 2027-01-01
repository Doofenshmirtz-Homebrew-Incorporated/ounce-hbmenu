/* SPDX-License-Identifier: ISC
 * Switch 2 kaiHEN plugin discovery, lifecycle actions, and manual.flag control.
 */
#include "plugin_manager.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <switch/arm/counter.h>

#define NAME_LENGTH (HEN_PLUGIN_NAME_SIZE - 1)
#define PACKAGE_MAIN_OFFSET (16 + 2 * 24 + sizeof("main") + sizeof("main.npdm"))
#define ACTION_POLL_NS 50000000ull
#define ACTION_TIMEOUT_NS 20000000000ull

static bool getSdEntryType(const char* path, FsDirEntryType* out_type) {
    if (strncmp(path, "sdmc:", 5) == 0) {
        FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
        if (sd && serviceIsActive(&sd->s)) {
            char rel[FS_MAX_PATH];
            snprintf(rel, sizeof(rel), "%s", path + 5);
            if (R_SUCCEEDED(fsFsGetEntryType(sd, rel, out_type)))
                return true;
            return false;
        }
    }
    struct stat st;
    if (stat(path, &st) != 0)
        return false;
    *out_type = S_ISDIR(st.st_mode) ? FsDirEntryType_Dir : FsDirEntryType_File;
    return true;
}

static bool fileExists(const char* path) {
    FsDirEntryType type = FsDirEntryType_Dir;
    return getSdEntryType(path, &type) && type == FsDirEntryType_File;
}

static void pluginFilePath(char* out, size_t cap, const char* name, const char* ext) {
    snprintf(out, cap, HB_PLUGIN_FOLDER "/%.*s/%.*s.%s",
             NAME_LENGTH, name, NAME_LENGTH, name, ext);
}

static void manualFlagPath(char* out, size_t cap, const char* name) {
    snprintf(out, cap, HB_PLUGIN_FOLDER "/%.*s/flags/manual.flag", NAME_LENGTH, name);
}

static HenPluginName makePluginName(const char* name) {
    HenPluginName p;
    memset(&p, 0, sizeof(p));
    snprintf(p.name, sizeof(p.name), "%.*s", NAME_LENGTH, name);
    return p;
}

static FILE* openPluginNso(const char* name) {
    char path[256];
    pluginFilePath(path, sizeof(path), name, "nso");
    FILE* f = fopen(path, "rb");
    if (f) return f;
    snprintf(path, sizeof(path), HB_PLUGIN_FOLDER "/%.*s.nso", NAME_LENGTH, name);
    return fopen(path, "rb");
}

static bool packageDiffers(FILE* file, FILE* package) {
    static u8 file_buf[0x8000];
    static u8 pkg_buf[0x8000];
    u64 packaged_size = 0;

    if (fseek(file, 0, SEEK_END) != 0) return true;
    const long size = ftell(file);
    rewind(file);

    if (fseek(package, 16 + 8, SEEK_SET) != 0) return true;
    if (fread(&packaged_size, sizeof(packaged_size), 1, package) != 1) return true;
    if (size < 0 || packaged_size != (u64)size) return true;

    if (fseek(package, PACKAGE_MAIN_OFFSET, SEEK_SET) != 0) return true;
    size_t count = 0;
    while ((count = fread(file_buf, 1, sizeof(file_buf), file)) > 0) {
        if (fread(pkg_buf, 1, count, package) != count) return true;
        if (memcmp(file_buf, pkg_buf, count) != 0) return true;
    }
    return false;
}

static bool nsoFileChanged(const char* name) {
    FILE* file = openPluginNso(name);
    char pkg_path[256];
    pluginFilePath(pkg_path, sizeof(pkg_path), name, "nsp");
    FILE* pkg = fopen(pkg_path, "rb");
    bool changed = false;
    if (file && pkg)
        changed = packageDiffers(file, pkg);
    if (file) fclose(file);
    if (pkg) fclose(pkg);
    return changed;
}

static void addFound(HbManagedPlugin* list, int* count, int max_count,
                     const char* name, size_t len, bool on_sd, bool is_nro) {
    if (!len || len >= HEN_PLUGIN_NAME_SIZE)
        return;
    if (len == 9 && strncasecmp(name, "layeredfs", 9) == 0)
        return;

    for (int i = 0; i < *count; i++) {
        if (strlen(list[i].name) == len && strncasecmp(list[i].name, name, len) == 0) {
            if (on_sd) {
                if (!list[i].on_sd || !is_nro)
                    list[i].is_nro = is_nro;
                list[i].on_sd = true;
            }
            return;
        }
    }
    if (*count >= max_count)
        return;

    HbManagedPlugin* p = &list[(*count)++];
    memset(p, 0, sizeof(*p));
    memcpy(p->name, name, len);
    p->name[len] = '\0';
    p->on_sd = on_sd;
    p->is_nro = is_nro;
    p->state = HenPluginState_Stopped;
    p->start_at_boot = true;
}

static int compareManaged(const void* a, const void* b) {
    const HbManagedPlugin* la = (const HbManagedPlugin*)a;
    const HbManagedPlugin* rb = (const HbManagedPlugin*)b;
    const int c = strcasecmp(la->name, rb->name);
    return c ? c : strcmp(la->name, rb->name);
}

int hbPluginManagerScan(Service* hen, HbManagedPlugin* out, int max_count) {
    if (!out || max_count <= 0)
        return 0;

    int count = 0;
    DIR* dir = opendir(HB_PLUGIN_FOLDER);
    if (dir) {
        const struct dirent* ent;
        while ((ent = readdir(dir)) != NULL) {
            const char* name = ent->d_name;
            if (name[0] == '.' || strcasecmp(name, "__MACOSX") == 0)
                continue;
            const size_t len = strlen(name);
            char path[320];
            snprintf(path, sizeof(path), HB_PLUGIN_FOLDER "/%s", name);
            FsDirEntryType entry_type = FsDirEntryType_File;
            if (!getSdEntryType(path, &entry_type))
                continue;
            if (entry_type == FsDirEntryType_Dir) {
                if (len > NAME_LENGTH)
                    continue;
                char bin_path[320];
                pluginFilePath(bin_path, sizeof(bin_path), name, "nso");
                if (fileExists(bin_path)) {
                    addFound(out, &count, max_count, name, len, true, false);
                    continue;
                }
                pluginFilePath(bin_path, sizeof(bin_path), name, "nro");
                if (fileExists(bin_path)) {
                    addFound(out, &count, max_count, name, len, true, true);
                    continue;
                }
                pluginFilePath(bin_path, sizeof(bin_path), name, "nso.disabled");
                if (fileExists(bin_path)) {
                    addFound(out, &count, max_count, name, len, false, false);
                    for (int k = 0; k < count; k++) {
                        if (strlen(out[k].name) == len && strncasecmp(out[k].name, name, len) == 0)
                            out[k].disabled_crash = true;
                    }
                }
            } else if (len > 4 && strcasecmp(name + len - 4, ".nso") == 0) {
                addFound(out, &count, max_count, name, len - 4, true, false);
            } else if (len > 4 && strcasecmp(name + len - 4, ".nro") == 0) {
                addFound(out, &count, max_count, name, len - 4, true, true);
            }
        }
        closedir(dir);
    }

    if (hen && serviceIsActive(hen)) {
        HenPluginName running;
        for (u32 i = 0; ; i++) {
            memset(&running, 0, sizeof(running));
            if (R_FAILED(henGetRunningPluginName(hen, i, &running)))
                break;
            const size_t len = strnlen(running.name, sizeof(running.name));
            addFound(out, &count, max_count, running.name, len, false, false);
        }
    }

    if (count > 1)
        qsort(out, (size_t)count, sizeof(out[0]), compareManaged);

    for (int i = 0; i < count; i++) {
        char flag[320];
        manualFlagPath(flag, sizeof(flag), out[i].name);
        out[i].start_at_boot = !fileExists(flag);

        if (hen && serviceIsActive(hen)) {
            const HenPluginName pname = makePluginName(out[i].name);
            HenPluginProcess proc;
            memset(&proc, 0, sizeof(proc));
            if (R_SUCCEEDED(henGetPluginProcess(hen, &pname, &proc)))
                out[i].state = proc.state;
        }
        out[i].changed = out[i].on_sd && !out[i].is_nro &&
                         out[i].state != HenPluginState_Stopped &&
                         nsoFileChanged(out[i].name);
    }
    return count;
}

const char* hbPluginManagerStateText(const HbManagedPlugin* plugin) {
    if (!plugin) return "Stopped";
    switch (plugin->state) {
    case HenPluginState_Running:
        if (plugin->changed) return "Running - Update Ready";
        if (!plugin->on_sd && !plugin->ipc_only) return "Running - Not on SD";
        return "Running";
    case HenPluginState_Closing:
        return "Stopping...";
    case HenPluginState_Unknown:
        return "Active - Reboot Needed";
    default:
        if (plugin->disabled_crash) return "Disabled - Crashed";
        if (!plugin->start_at_boot && plugin->on_sd) return "Stopped - Manual";
        return "Stopped";
    }
}

static const char* stageText(u32 stage) {
    switch (stage) {
    case HenPluginStage_OpenProcessManager: return "opening process manager";
    case HenPluginStage_Package:            return "reading plugin file";
    case HenPluginStage_Stop:               return "stopping plugin";
    case HenPluginStage_Launch:             return "creating process";
    case HenPluginStage_Restore:            return "restoring loader";
    case HenPluginStage_Start:              return "starting process";
    case HenPluginStage_Handoff:            return "connecting plugin";
    case HenPluginStage_Ready:              return "waiting for ready";
    default:                                return "preparing";
    }
}

static const char* actionPastTense(HenPluginAction action) {
    switch (action) {
    case HenPluginAction_Start:        return "started";
    case HenPluginAction_Stop:         return "stopped";
    case HenPluginAction_ForceStop:    return "force-stopped";
    case HenPluginAction_Restart:      return "restarted";
    case HenPluginAction_ForceRestart: return "force-restarted";
    default:                           return "updated";
    }
}

bool hbPluginManagerRunAction(const char* name, HenPluginAction action,
                              char* msg, size_t msg_size) {
    if (msg && msg_size) msg[0] = '\0';
    if (!name || !name[0]) {
        if (msg && msg_size) snprintf(msg, msg_size, "Invalid plugin name.");
        return false;
    }

    Service ro = {0};
    Service hen = {0};
    Result rc = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(rc))
        rc = kaihenOpenHomebrewSession(&ro, &hen);
    if (R_FAILED(rc)) {
        if (msg && msg_size)
            snprintf(msg, msg_size, "Could not connect to kaiHEN (0x%x).", rc);
        return false;
    }

    const HenPluginName pname = makePluginName(name);
    rc = henRunPluginAction(&hen, &pname, action);
    if (R_FAILED(rc)) {
        serviceClose(&hen);
        if (msg && msg_size) {
            if (rc == KAIHEN_RESULT_UNKNOWN_COMMAND)
                snprintf(msg, msg_size, "This kaiHEN build does not support plugin actions.");
            else if (rc == KAIHEN_RESULT_PLUGIN_BUSY)
                snprintf(msg, msg_size, "HEN is busy with another action.");
            else if (rc == KAIHEN_RESULT_PLUGIN_UNKNOWN)
                snprintf(msg, msg_size, "%s has an unknown PID; reboot once to manage it.", name);
            else
                snprintf(msg, msg_size, "Plugin action failed (0x%x).", rc);
        }
        return false;
    }

    const u64 deadline = armGetSystemTick() + armNsToTicks(ACTION_TIMEOUT_NS);
    HenPluginActionStatus status;
    memset(&status, 0, sizeof(status));
    for (;;) {
        rc = henGetPluginActionStatus(&hen, &status);
        if (R_FAILED(rc) || status.phase == HenPluginActionPhase_Finished ||
            status.phase == HenPluginActionPhase_None) {
            break;
        }
        if (armGetSystemTick() >= deadline) {
            rc = KERNELRESULT(TimedOut);
            break;
        }
        svcSleepThread(ACTION_POLL_NS);
    }
    serviceClose(&hen);

    if (R_FAILED(rc)) {
        if (msg && msg_size)
            snprintf(msg, msg_size, "Lost status while managing %s (0x%x).", name, rc);
        return false;
    }
    if (R_FAILED(status.result)) {
        if (msg && msg_size) {
            if (status.result == KAIHEN_RESULT_BAD_PLUGIN_FILE)
                snprintf(msg, msg_size, "%s: file is damaged or not a complete NSO.", name);
            else if (status.result == KAIHEN_RESULT_PLUGIN_EXITED)
                snprintf(msg, msg_size, "%s exited or crashed while starting.", name);
            else if (status.result == KAIHEN_RESULT_PLUGIN_STILL_RUNNING)
                snprintf(msg, msg_size, "%s is still closing.\nUse Force Stop to end it now.", name);
            else if (status.result == KAIHEN_RESULT_PLUGIN_BUSY)
                snprintf(msg, msg_size, "%s: game launch or loader busy; try again.", name);
            else
                snprintf(msg, msg_size, "%s failed while %s (0x%x).",
                         name, stageText(status.stage), status.result);
        }
        return false;
    }

    if (msg && msg_size)
        snprintf(msg, msg_size, "%s %s.", name, actionPastTense(action));
    return true;
}

bool hbPluginManagerSetStartAtBoot(const char* name, bool enable,
                                   char* err, size_t err_size) {
    if (err && err_size) err[0] = '\0';
    if (!name || !name[0]) {
        if (err && err_size) snprintf(err, err_size, "Invalid plugin name.");
        return false;
    }

    char flag_path[320];
    manualFlagPath(flag_path, sizeof(flag_path), name);
    if (enable) {
        if (unlink(flag_path) == 0 || errno == ENOENT)
            return true;
        if (err && err_size)
            snprintf(err, err_size, "Could not remove manual.flag (errno=%d).", errno);
        return false;
    }

    char plugin_dir[320];
    char flags_dir[320];
    snprintf(plugin_dir, sizeof(plugin_dir), HB_PLUGIN_FOLDER "/%.*s", NAME_LENGTH, name);
    snprintf(flags_dir, sizeof(flags_dir), HB_PLUGIN_FOLDER "/%.*s/flags", NAME_LENGTH, name);
    mkdir(HB_PLUGIN_FOLDER, 0777);
    mkdir(plugin_dir, 0777);
    mkdir(flags_dir, 0777);

    FILE* f = fopen(flag_path, "wb");
    if (!f) {
        if (err && err_size)
            snprintf(err, err_size, "Could not create manual.flag (errno=%d).", errno);
        return false;
    }
    fclose(f);
    return true;
}
