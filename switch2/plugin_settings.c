/* SPDX-License-Identifier: ISC
 * kaiHEN plugin settings exposed by the Settings menu.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <kaihen.h>

#include "plugin_settings.h"

static Result openHen(Service* hen) {
    Service ro;
    Result rc = kaihenGetRoSession(&ro);
    if (R_FAILED(rc))
        return rc;
    return kaihenOpenHomebrewSession(&ro, hen);
}

static void copyName(char* dst, size_t dst_size, const char* src) {
    if (!src || !src[0]) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_size, "%s", src);
}

static void appendSyntheticOption(HbPluginSettings* entry, const char* key,
                                  const char* label, uint8_t value) {
    if (entry->option_count >= HB_PLUGIN_OPTION_MAX)
        return;
    KaihenPluginSetting opt;
    memset(&opt, 0, sizeof(opt));
    copyName(opt.key, sizeof(opt.key), key);
    copyName(opt.label, sizeof(opt.label), label);
    opt.type = KaihenPluginSetting_Bool;
    opt.value = value;
    opt.min = 0;
    opt.max = 1;
    opt.step = 1;
    entry->options[entry->option_count++] = opt;
}

static void populateIpcOptions(Service* hen, HbPluginSettings* entry) {
    if (!hen || !serviceIsActive(hen))
        return;
    HenPluginName plugin_name;
    memset(&plugin_name, 0, sizeof(plugin_name));
    copyName(plugin_name.name, sizeof(plugin_name.name), entry->reg_name);

    Service plugin;
    if (R_FAILED(henOpenPlugin(hen, &plugin_name, &plugin)))
        return;

    KaihenPluginSettingsInfo info;
    memset(&info, 0, sizeof(info));
    Result rc = kaihenPluginSettingsGetInfo(&plugin, &info);
    if (R_SUCCEEDED(rc) && info.magic == KAIHEN_PLUGIN_SETTINGS_MAGIC &&
        info.version <= KAIHEN_PLUGIN_SETTINGS_VERSION && info.count > 0) {
        if (info.name[0])
            copyName(entry->name, sizeof(entry->name), info.name);
        u32 option_count = info.count;
        if (option_count > HB_PLUGIN_OPTION_MAX)
            option_count = HB_PLUGIN_OPTION_MAX;
        for (u32 option = 0; option < option_count && entry->option_count < HB_PLUGIN_OPTION_MAX; option++) {
            KaihenPluginSetting setting;
            memset(&setting, 0, sizeof(setting));
            if (R_FAILED(kaihenPluginSettingsGetSetting(&plugin, option, &setting)))
                continue;
            setting.key[sizeof(setting.key) - 1] = '\0';
            setting.label[sizeof(setting.label) - 1] = '\0';
            if (!setting.key[0] || !setting.label[0])
                continue;
            entry->options[entry->option_count++] = setting;
            entry->ipc_option_count++;
        }
    }
    serviceClose(&plugin);

    if (strcmp(entry->reg_name, "nupvfs") == 0 && entry->ipc_option_count > 0) {
        appendSyntheticOption(entry, HB_PLUGIN_KEY_CLEAR_CACHE, "Clear RomFS Cache", 0);
        appendSyntheticOption(entry, HB_PLUGIN_KEY_MANAGE_MODS, "Manage Game Mods", 0);
    }
}

int hbPluginSettingsLoad(HbPluginSettingsList* out) {
    if (!out)
        return 0;
    memset(out, 0, sizeof(*out));

    Service hen = {0};
    const bool hen_ok = R_SUCCEEDED(openHen(&hen));
    out->hen_available = hen_ok;

    /* 1. Discover every plugin on SD (/kaihen/plugins/) and running under HEN. */
    static HbManagedPlugin managed[HB_PLUGIN_MAX];
    int managed_count = hbPluginManagerScan(hen_ok ? &hen : NULL, managed, HB_PLUGIN_MAX);

    /* 2. Also include any published HEN IPC plugin (e.g. dynamically hosted .nro)
     *    not already in the scanned list. */
    if (hen_ok) {
        u32 pub_count = 0;
        if (R_SUCCEEDED(henGetPluginCount(&hen, &pub_count))) {
            if (pub_count > HB_PLUGIN_MAX)
                pub_count = HB_PLUGIN_MAX;
            for (u32 i = 0; i < pub_count && managed_count < HB_PLUGIN_MAX; i++) {
                HenPluginName pname;
                memset(&pname, 0, sizeof(pname));
                if (R_FAILED(henGetPluginName(&hen, i, &pname)))
                    continue;
                pname.name[sizeof(pname.name) - 1] = '\0';
                if (!pname.name[0])
                    continue;
                bool exists = false;
                for (int j = 0; j < managed_count; j++) {
                    if (strcasecmp(managed[j].name, pname.name) == 0) {
                        exists = true;
                        break;
                    }
                }
                if (!exists) {
                    HbManagedPlugin* p = &managed[managed_count++];
                    memset(p, 0, sizeof(*p));
                    copyName(p->name, sizeof(p->name), pname.name);
                    HenPluginProcess proc;
                    memset(&proc, 0, sizeof(proc));
                    if (R_SUCCEEDED(henGetPluginProcess(&hen, &pname, &proc)) &&
                        proc.state != HenPluginState_Stopped) {
                        p->state = proc.state;
                    } else {
                        p->state = HenPluginState_Running;
                        p->ipc_only = true;
                    }
                    p->start_at_boot = true;
                }
            }
        }
    }

    for (int i = 0; i < managed_count && out->count < HB_PLUGIN_MAX; i++) {
        HbPluginSettings* entry = &out->plugins[out->count];
        memset(entry, 0, sizeof(*entry));
        entry->managed = managed[i];
        copyName(entry->name, sizeof(entry->name), managed[i].name);
        copyName(entry->reg_name, sizeof(entry->reg_name), managed[i].name);

        const bool running = (managed[i].state != HenPluginState_Stopped);
        if (hen_ok && !managed[i].ipc_only) {
            if (!running && managed[i].on_sd)
                appendSyntheticOption(entry, HB_PLUGIN_KEY_START, "Start Plugin", 0);
            if (running && managed[i].on_sd)
                appendSyntheticOption(entry, HB_PLUGIN_KEY_RESTART,
                                      managed[i].changed ? "Restart to Apply Update" : "Restart Plugin", 0);
            if (running) {
                appendSyntheticOption(entry, HB_PLUGIN_KEY_STOP, "Stop Plugin", 0);
                appendSyntheticOption(entry, HB_PLUGIN_KEY_FORCE_STOP, "Force Stop Plugin", 0);
            }
        }
        if (managed[i].on_sd) {
            appendSyntheticOption(entry, HB_PLUGIN_KEY_BOOT_START, "Start at Boot",
                                  managed[i].start_at_boot ? 1 : 0);
        }

        if (hen_ok && running)
            populateIpcOptions(&hen, entry);

        if (entry->option_count > 0)
            out->count++;
        else
            memset(entry, 0, sizeof(*entry));
    }

    if (hen_ok)
        serviceClose(&hen);
    return out->count;
}

bool hbPluginSettingsSet(const HbPluginSettings* plugin, const char* key,
                         uint8_t value, char *err, size_t err_size) {
    if (err && err_size)
        err[0] = '\0';
    if (!plugin || !key || !key[0]) {
        if (err && err_size)
            snprintf(err, err_size, "bad input");
        return false;
    }

    Service hen;
    Result rc = openHen(&hen);
    if (R_FAILED(rc)) {
        if (err && err_size)
            snprintf(err, err_size, "open HEN: 0x%x", rc);
        return false;
    }

    HenPluginName plugin_name;
    memset(&plugin_name, 0, sizeof(plugin_name));
    copyName(plugin_name.name, sizeof(plugin_name.name), plugin->reg_name);

    Service service;
    bool applied = false;
    rc = henOpenPlugin(&hen, &plugin_name, &service);
    if (R_FAILED(rc)) {
        if (err && err_size)
            snprintf(err, err_size, "open plugin '%s': 0x%x", plugin->reg_name, rc);
        serviceClose(&hen);
        return false;
    }
    KaihenPluginSettingRequest request;
    memset(&request, 0, sizeof(request));
    copyName(request.key, sizeof(request.key), key);
    request.value = value;
    rc = kaihenPluginSettingsSetSetting(&service, &request);
    applied = R_SUCCEEDED(rc);
    if (!applied && err && err_size)
        snprintf(err, err_size, "set '%s'=%u: 0x%x", key, (unsigned)value, rc);
    serviceClose(&service);
    serviceClose(&hen);
    return applied;
}

static bool readCfgBoolFallback(const char* reg_name, const char* key, bool* out_val) {
    char cfg_path[128];
    snprintf(cfg_path, sizeof(cfg_path), "sdmc:/kaihen/%s.cfg", reg_name);
    FILE* f = fopen(cfg_path, "r");
    if (!f)
        return false;
    char line[256];
    const size_t klen = strlen(key);
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
            *out_val = (line[klen + 1] != '0' && line[klen + 1] != '\0' &&
                        line[klen + 1] != '\n' && line[klen + 1] != '\r');
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

bool hbPluginGetBool(const char* reg_name, const char* key, bool default_val) {
    if (!reg_name || !reg_name[0] || !key || !key[0])
        return default_val;

    Service hen;
    if (R_SUCCEEDED(openHen(&hen))) {
        HenPluginName pname;
        memset(&pname, 0, sizeof(pname));
        copyName(pname.name, sizeof(pname.name), reg_name);
        Service plugin;
        if (R_SUCCEEDED(henOpenPlugin(&hen, &pname, &plugin))) {
            KaihenPluginSettingsInfo info;
            memset(&info, 0, sizeof(info));
            if (R_SUCCEEDED(kaihenPluginSettingsGetInfo(&plugin, &info)) &&
                info.magic == KAIHEN_PLUGIN_SETTINGS_MAGIC &&
                info.version <= KAIHEN_PLUGIN_SETTINGS_VERSION) {
                u32 count = info.count > HB_PLUGIN_OPTION_MAX ? HB_PLUGIN_OPTION_MAX : info.count;
                for (u32 i = 0; i < count; i++) {
                    KaihenPluginSetting setting;
                    memset(&setting, 0, sizeof(setting));
                    if (R_SUCCEEDED(kaihenPluginSettingsGetSetting(&plugin, i, &setting))) {
                        setting.key[sizeof(setting.key) - 1] = '\0';
                        if (strcmp(setting.key, key) == 0) {
                            serviceClose(&plugin);
                            serviceClose(&hen);
                            return setting.value != 0;
                        }
                    }
                }
            }
            serviceClose(&plugin);
        }
        serviceClose(&hen);
    }

    bool cfg_val = default_val;
    if (readCfgBoolFallback(reg_name, key, &cfg_val))
        return cfg_val;
    return default_val;
}

bool hbClearRomfsCache(char* summary, size_t summary_size) {
    Service hen;
    Result rc = openHen(&hen);
    if (R_FAILED(rc)) {
        if (summary && summary_size)
            snprintf(summary, summary_size, "Clear RomFS Cache failed\nopen HEN: 0x%x", rc);
        return false;
    }
    HenPluginName pname;
    memset(&pname, 0, sizeof(pname));
    copyName(pname.name, sizeof(pname.name), "nupvfs");
    Service plugin;
    rc = henOpenPlugin(&hen, &pname, &plugin);
    if (R_FAILED(rc)) {
        serviceClose(&hen);
        if (summary && summary_size)
            snprintf(summary, summary_size, "Clear RomFS Cache failed\nopen nupvfs: 0x%x", rc);
        return false;
    }
    // NupVfsCmd_ClearCache = 4
    rc = serviceDispatch(&plugin, 4);
    serviceClose(&plugin);
    serviceClose(&hen);
    if (R_FAILED(rc)) {
        if (summary && summary_size)
            snprintf(summary, summary_size, "Clear RomFS Cache failed\ncmd 4: 0x%x", rc);
        return false;
    }
    if (summary && summary_size)
        snprintf(summary, summary_size, "Cleared nupvfs RomFS cache.\nNext launch rescans all mods.");
    return true;
}

static bool fileExistsSimple(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int hbModPacksLoad(HbModPackList* out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    DIR* md = opendir("sdmc:/kaihen/mods");
    if (!md) return 0;
    struct dirent* tid_ent;
    while ((tid_ent = readdir(md)) != NULL && out->count < HB_MOD_PACK_MAX) {
        if (tid_ent->d_name[0] == '.') continue;
        char* endp = NULL;
        u64 tid = strtoull(tid_ent->d_name, &endp, 16);
        if (!tid || !endp || *endp != '\0') continue;

        char packs_dir[320];
        snprintf(packs_dir, sizeof(packs_dir), "sdmc:/kaihen/mods/%s/packs", tid_ent->d_name);
        DIR* pd = opendir(packs_dir);
        if (!pd) continue;
        struct dirent* pent;
        while ((pent = readdir(pd)) != NULL && out->count < HB_MOD_PACK_MAX) {
            const char* nm = pent->d_name;
            if (!nm[0] || nm[0] == '.' || nm[0] == '_') continue;
            char full[256];
            snprintf(full, sizeof(full), "%s/%s", packs_dir, nm);
            struct stat st;
            if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

            char dis[300];
            snprintf(dis, sizeof(dis), "%s/.disabled", full);
            HbModPackEntry* e = &out->packs[out->count++];
            e->tid = tid;
            snprintf(e->pack_dir, sizeof(e->pack_dir), "%s", full);
            snprintf(e->label, sizeof(e->label), "[%04llx] %s",
                     (unsigned long long)(tid & 0xffffULL), nm);
            e->enabled = !fileExistsSimple(dis);
        }
        closedir(pd);
    }
    closedir(md);
    return out->count;
}

bool hbModPackToggle(HbModPackEntry* pack) {
    if (!pack || !pack->pack_dir[0]) return false;
    char dis[300];
    snprintf(dis, sizeof(dis), "%s/.disabled", pack->pack_dir);
    if (pack->enabled) {
        FILE* f = fopen(dis, "wb");
        if (!f) return false;
        fclose(f);
        pack->enabled = false;
    } else {
        remove(dis);
        pack->enabled = true;
    }
    hbClearRomfsCache(NULL, 0);
    return true;
}
