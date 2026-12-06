// SPDX-License-Identifier: GPL-2.0-only
// Starts, stops and restarts kaiHEN's plugins without restarting the console.
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <switch.h>
#include <kaihen.h>

#define MAX_PLUGINS 128
#define VISIBLE_ROWS 30
#define PLUGIN_FOLDER "sdmc:/kaihen/plugins"
#define PACKAGE_FOLDER "sdmc:/kaihen/plugin-packages"
/// Where the plugin's program starts in the package that HEN and the
/// bootstrap write: the PFS0 header, two entries and their names.
#define PACKAGE_MAIN_OFFSET (16 + 2 * 24 + sizeof("main") + sizeof("main.npdm"))
#define STATE_POLL_NS 1000000000ull
#define ACTION_POLL_NS 100000000ull

typedef struct {
    HenPluginName name;
    u32 state;    ///< HenPluginState
    bool on_sd;   ///< Its .nso is in the plugin folder.
    bool changed; ///< The .nso differs from the program that was last started.
} Plugin;

static Plugin g_plugins[MAX_PLUGINS];
static int g_count;
static int g_selected;
static Service g_hen;
static char g_message[256];
static bool g_dirty = true;
/// The action that a plugin still runs after, while the user chooses.
static HenPluginAction g_asking;
static u8 g_file_bytes[0x10000];
static u8 g_package_bytes[0x10000];

static void setMessage(const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(g_message, sizeof(g_message), format, arguments);
    va_end(arguments);
    g_dirty = true;
}

//-----------------------------------------------------------------------------
// The list
//-----------------------------------------------------------------------------

/// Whether the plugin's file differs from the one that it was started from.
static bool fileChanged(const char* name) {
    char path[256];
    snprintf(path, sizeof(path), PLUGIN_FOLDER "/%.63s.nso", name);
    FILE* file = fopen(path, "rb");
    snprintf(path, sizeof(path), PACKAGE_FOLDER "/%.63s.nsp", name);
    FILE* package = fopen(path, "rb");
    bool changed = false;
    if (file && package) {
        u64 packaged_size = 0;
        fseek(file, 0, SEEK_END);
        const long size = ftell(file);
        rewind(file);
        // The first entry's size field.
        fseek(package, 16 + 8, SEEK_SET);
        changed = fread(&packaged_size, sizeof(packaged_size), 1, package) != 1 ||
            size < 0 || packaged_size != (u64)size;
        fseek(package, PACKAGE_MAIN_OFFSET, SEEK_SET);
        size_t count = 0;
        while (!changed && (count = fread(g_file_bytes, 1, sizeof(g_file_bytes), file)) > 0) {
            changed = fread(g_package_bytes, 1, count, package) != count ||
                memcmp(g_file_bytes, g_package_bytes, count) != 0;
        }
    }
    if (file) fclose(file);
    if (package) fclose(package);
    return changed;
}

static Plugin* addPlugin(const char* name) {
    for (int i = 0; i < g_count; i++) {
        if (!strcmp(g_plugins[i].name.name, name)) return &g_plugins[i];
    }
    if (g_count == MAX_PLUGINS) return NULL;
    Plugin* plugin = &g_plugins[g_count++];
    memset(plugin, 0, sizeof(*plugin));
    snprintf(plugin->name.name, sizeof(plugin->name.name), "%s", name);
    return plugin;
}

static int comparePlugins(const void* a, const void* b) {
    const char* left = ((const Plugin*)a)->name.name;
    const char* right = ((const Plugin*)b)->name.name;
    const int order = strcasecmp(left, right);
    return order ? order : strcmp(left, right);
}

/// Asks HEN which plugins run.
static void updateStates(void) {
    HenPluginName name;
    // Index zero makes HEN drop the plugins that have exited.
    henGetRunningPluginName(&g_hen, 0, &name);
    for (int i = 0; i < g_count; i++) {
        HenPluginProcess process;
        if (R_FAILED(henGetPluginProcess(&g_hen, &g_plugins[i].name, &process))) continue;
        if (g_plugins[i].state != process.state) g_dirty = true;
        g_plugins[i].state = process.state;
    }
}

/// Reads the plugin folder again and keeps the selected plugin selected.
static void reloadList(void) {
    HenPluginName selected = {};
    if (g_selected < g_count) selected = g_plugins[g_selected].name;
    g_count = 0;

    DIR* folder = opendir(PLUGIN_FOLDER);
    if (folder) {
        const struct dirent* entry;
        while ((entry = readdir(folder))) {
            const size_t length = strlen(entry->d_name);
            if (length <= 4 || length - 4 >= HEN_PLUGIN_NAME_SIZE ||
                strcmp(entry->d_name + length - 4, ".nso")) continue;
            char name[HEN_PLUGIN_NAME_SIZE] = {};
            memcpy(name, entry->d_name, length - 4);
            // Part of HEN now; kaiHEN ignores an old copy.
            if (!strcmp(name, "layeredfs")) continue;
            Plugin* plugin = addPlugin(name);
            if (plugin) plugin->on_sd = true;
        }
        closedir(folder);
    }
    // Running plugins whose file is gone can still be stopped.
    HenPluginName running;
    for (u32 i = 0; R_SUCCEEDED(henGetRunningPluginName(&g_hen, i, &running)); i++) {
        addPlugin(running.name);
    }

    qsort(g_plugins, g_count, sizeof(g_plugins[0]), comparePlugins);
    updateStates();
    for (int i = 0; i < g_count; i++) {
        Plugin* plugin = &g_plugins[i];
        plugin->changed = plugin->on_sd && plugin->state != HenPluginState_Stopped &&
            fileChanged(plugin->name.name);
        if (!strcmp(plugin->name.name, selected.name)) g_selected = i;
    }
    if (g_selected >= g_count) g_selected = g_count ? g_count - 1 : 0;
    g_dirty = true;
}

//-----------------------------------------------------------------------------
// The screen
//-----------------------------------------------------------------------------

static void draw(bool busy) {
    consoleClear();
    printf("kaiHEN plugin manager\n\n");
    if (!g_count) printf("  No plugins in /kaihen/plugins.\n");

    int first = g_selected - VISIBLE_ROWS / 2;
    if (first > g_count - VISIBLE_ROWS) first = g_count - VISIBLE_ROWS;
    if (first < 0) first = 0;
    for (int i = first; i < g_count && i < first + VISIBLE_ROWS; i++) {
        const Plugin* plugin = &g_plugins[i];
        const char* state = "stopped";
        const char* color = "\x1b[37m";
        if (plugin->state == HenPluginState_Running) {
            state = "running";
            color = "\x1b[32m";
        } else if (plugin->state == HenPluginState_Unknown) {
            state = "unknown";
            color = "\x1b[33m";
        } else if (plugin->state == HenPluginState_Closing) {
            state = "closing";
            color = "\x1b[33m";
        }
        printf("%s %-40.40s %s%s\x1b[0m%s\n", i == g_selected ? ">" : " ", plugin->name.name,
               color, state,
               !plugin->on_sd ? "  (file deleted)" : plugin->changed ? "  (new file)" : "");
    }

    printf("\n%s\n\n", g_message);
    if (busy) {
        printf("Please wait...\n");
    } else if (g_asking) {
        printf("A: Force %s   X: Wait 5 more seconds   B: Leave it   +: Exit\n",
               g_asking == HenPluginAction_Restart ? "restart" : "stop");
    } else {
        const bool running = g_count && g_plugins[g_selected].state != HenPluginState_Stopped;
        printf("A: %s   X: Stop   -: Force stop   Y: Refresh list   +: Exit\n",
               running ? "Restart" : "Start");
    }
    consoleUpdate(NULL);
    g_dirty = false;
}

//-----------------------------------------------------------------------------
// Actions
//-----------------------------------------------------------------------------

static const char* stageText(u32 stage) {
    switch (stage) {
    case HenPluginStage_OpenProcessManager: return "opening the process manager";
    case HenPluginStage_Package:            return "reading the file";
    case HenPluginStage_Stop:               return "stopping the plugin";
    case HenPluginStage_Launch:             return "creating the process";
    case HenPluginStage_Restore:            return "restoring the loader";
    case HenPluginStage_Start:              return "starting the process";
    case HenPluginStage_Handoff:            return "connecting the plugin";
    case HenPluginStage_Ready:              return "waiting for the plugin";
    default:                                return "preparing";
    }
}

static void showFailure(const char* name, Result rc, u32 stage) {
    if (rc == KAIHEN_RESULT_BAD_PLUGIN_FILE)
        setMessage("%s: the .nso is damaged or not fully copied. Nothing was stopped.", name);
    else if (rc == KAIHEN_RESULT_PLUGIN_EXITED)
        setMessage("%s: the plugin closed or crashed while starting.", name);
    else if (rc == KAIHEN_RESULT_PLUGIN_BUSY)
        setMessage("%s: kaiHEN is busy. Try again in a moment.", name);
    else if (rc == KAIHEN_RESULT_PLUGIN_UNKNOWN)
        setMessage("%s: kaiHEN cannot tell which process this is. Restart the console.", name);
    else if (rc == KAIHEN_RESULT_PLUGIN_STILL_RUNNING)
        setMessage("%s is still running after 5 seconds. It may still be cleaning up.", name);
    else
        setMessage("%s: failed while %s (%04u-%04u, 0x%x).", name, stageText(stage),
                   2000 + R_MODULE(rc), R_DESCRIPTION(rc), rc);
}

static void showSuccess(const char* name, u32 outcome) {
    switch (outcome) {
    case HenPluginOutcome_Stopped:
        setMessage("%s stopped. It starts again when the console restarts.", name);
        break;
    case HenPluginOutcome_NotReady:
        setMessage("%s runs, but was not ready after 5 seconds.", name);
        break;
    case HenPluginOutcome_TooManyServices:
        setMessage("%s runs, but kaiHEN's service list is full.", name);
        break;
    default:
        setMessage("%s started.", name);
        break;
    }
}

static const char* actionText(HenPluginAction action) {
    switch (action) {
    case HenPluginAction_Start:        return "Starting";
    case HenPluginAction_Stop:         return "Stopping";
    case HenPluginAction_ForceStop:    return "Force stopping";
    case HenPluginAction_ForceRestart: return "Force restarting";
    default:                           return "Restarting";
    }
}

/// Runs the action on the plugin. Returns true when HEN accepted it.
static bool beginAction(const char* name, HenPluginAction action) {
    HenPluginName plugin = {};
    snprintf(plugin.name, sizeof(plugin.name), "%s", name);
    g_asking = 0;
    const Result rc = henRunPluginAction(&g_hen, &plugin, action);
    if (R_FAILED(rc)) {
        showFailure(name, rc, HenPluginStage_None);
        return false;
    }
    setMessage("%s %s...", actionText(action), name);
    return true;
}

/// Returns true when the action has finished. Asks the user what to do when
/// the plugin still runs.
static bool pollAction(const char* name, HenPluginAction action) {
    HenPluginActionStatus status;
    const Result rc = henGetPluginActionStatus(&g_hen, &status);
    if (R_SUCCEEDED(rc) && status.phase != HenPluginActionPhase_Finished) return false;
    if (R_FAILED(rc))
        showFailure(name, rc, HenPluginStage_None);
    else if (R_FAILED(status.result)) {
        showFailure(name, status.result, status.stage);
        if (status.result == KAIHEN_RESULT_PLUGIN_STILL_RUNNING) g_asking = action;
    }
    else
        showSuccess(name, status.outcome);
    reloadList();
    return true;
}

/// Handles the question about a plugin that still runs. It can also exit
/// while the question is shown. Returns true when an action began, and sets
/// *action to it.
static bool answerQuestion(const char* name, u64 down, HenPluginAction* action) {
    const bool restart = g_asking == HenPluginAction_Restart;
    bool gone = true;
    for (int i = 0; i < g_count; i++) {
        if (!strcmp(g_plugins[i].name.name, name))
            gone = g_plugins[i].state == HenPluginState_Stopped;
    }
    if (gone && restart) {
        *action = HenPluginAction_Start;
    } else if (gone) {
        g_asking = 0;
        setMessage("%s finished cleaning up and stopped.", name);
        return false;
    } else if (down & HidNpadButton_A) {
        *action = restart ? HenPluginAction_ForceRestart : HenPluginAction_ForceStop;
    } else if (down & HidNpadButton_X) {
        *action = g_asking;
    } else {
        if (down & HidNpadButton_B) {
            g_asking = 0;
            setMessage("%s was left to close by itself.", name);
        }
        return false;
    }
    return beginAction(name, *action);
}

/// Connects to HEN and checks that it has the plugin commands.
static Result connectToHen(void) {
    Service ro;
    Result rc = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&ro, &g_hen);
    HenPluginActionStatus status;
    if (R_SUCCEEDED(rc)) rc = henGetPluginActionStatus(&g_hen, &status);
    return rc;
}

int main(void) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    const Result connected = connectToHen();
    if (connected == KAIHEN_RESULT_UNKNOWN_COMMAND) {
        printf("This kaiHEN cannot start or stop plugins.\n\n"
               "Copy the HEN file that came with this app to\n"
               "/kaihen/bin/hen/main and restart the console.\n\n+: Exit\n");
    } else if (R_FAILED(connected)) {
        printf("Could not connect to kaiHEN (0x%x).\n\n+: Exit\n", connected);
    } else {
        reloadList();
    }

    bool busy = false;
    HenPluginName active = {};
    HenPluginAction action = HenPluginAction_Start;
    u64 next_poll = 0;
    while (appletMainLoop()) {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad);
        // HEN finishes a running action without the app.
        if (down & HidNpadButton_Plus) break;

        if (R_SUCCEEDED(connected)) {
            if (!busy && g_asking) {
                busy = answerQuestion(active.name, down, &action);
                if (busy) next_poll = 0;
            } else if (!busy) {
                if (g_count && (down & HidNpadButton_AnyDown)) {
                    g_selected = (g_selected + 1) % g_count;
                    g_dirty = true;
                }
                if (g_count && (down & HidNpadButton_AnyUp)) {
                    g_selected = (g_selected + g_count - 1) % g_count;
                    g_dirty = true;
                }
                if (down & HidNpadButton_Y) {
                    setMessage("%s", "");
                    reloadList();
                } else if (g_count && (down & (HidNpadButton_A | HidNpadButton_X |
                                               HidNpadButton_Minus))) {
                    const Plugin* plugin = &g_plugins[g_selected];
                    const bool stopped = plugin->state == HenPluginState_Stopped;
                    active = plugin->name;
                    action = (down & HidNpadButton_Minus) ? HenPluginAction_ForceStop :
                        (down & HidNpadButton_X) ? HenPluginAction_Stop :
                        stopped ? HenPluginAction_Start : HenPluginAction_Restart;
                    const bool starts = !(down & (HidNpadButton_Minus | HidNpadButton_X));
                    if (!starts && stopped)
                        setMessage("%s is not running.", active.name);
                    else if (starts && !plugin->on_sd)
                        setMessage("%s: its .nso is no longer in /kaihen/plugins.", active.name);
                    else
                        busy = beginAction(active.name, action);
                    next_poll = 0;
                }
            }
            const u64 now = armTicksToNs(armGetSystemTick());
            if (now >= next_poll) {
                if (busy)
                    busy = !pollAction(active.name, action);
                else
                    updateStates();
                next_poll = now + (busy ? ACTION_POLL_NS : STATE_POLL_NS);
            }
            if (g_dirty) draw(busy);
        }
        consoleUpdate(NULL);
    }

    if (serviceIsActive(&g_hen)) serviceClose(&g_hen);
    consoleExit(NULL);
    return 0;
}
