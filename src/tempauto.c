#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <pdh.h>
#include <wchar.h>
#include <stdlib.h>
#include <string.h>

#include "tempauto.h"
#include "autoapp.h"
#include "fanctrl.h"

#ifndef PDH_MORE_DATA
#define PDH_MORE_DATA ((PDH_STATUS)0x800007D2L)
#endif
#ifndef PDH_CSTATUS_VALID_DATA
#define PDH_CSTATUS_VALID_DATA ((DWORD)0x00000000)
#endif
#ifndef PDH_CSTATUS_NEW_DATA
#define PDH_CSTATUS_NEW_DATA ((DWORD)0x00000001)
#endif

#define TEMPAUTO_TIMER_ID 7002
#define POLL_INTERVAL_MS  3000    /* how often the temperature is read */
#define MIN_HOLD_MS       30000   /* minimum time before the fan is slowed down again */
#define FAIL_LIMIT        3       /* failed reads in a row before the sensor counts as unavailable */

/* Defaults. They can be changed in the [Temp] section of auto.ini. */
#define DEFAULT_LOW_BELOW 30      /* below this: Low */
#define DEFAULT_HIGH_AT   40      /* this and above: High */
#define DEFAULT_HYST      2       /* degrees of margin before going back */

typedef struct {
    const wchar_t *menu;
    const wchar_t *title;
    const wchar_t *no_sensor;
} Strings;

static const Strings str_en = {
    L"Auto (Temperature)",
    L"Auto (Temperature)",
    L"No temperature sensor could be read on this laptop, so temperature-based auto mode "
    L"can't be turned on."
};

static const Strings str_zh = {
    L"自动模式（按温度）",
    L"自动模式（按温度）",
    L"无法读取此笔记本电脑的温度传感器，因此无法启用按温度自动模式。"
};

static const Strings *S = &str_en;

int tempauto_applying = 0;

static struct {
    int enabled;
    int low_below;
    int high_at;
    int hyst;
} cfg = { 0, DEFAULT_LOW_BELOW, DEFAULT_HIGH_AT, DEFAULT_HYST };

static HWND g_main = NULL;
static autoapp_apply_fn g_apply = NULL;

/* Runtime state */
static int cur_mode = -1;          /* speed this module last applied (-1 = none yet) */
static int applied = 0;            /* this module (not the user) set the current speed */
static int fail_count = 0;
static int unavailable = 0;
static int have_first = 0;
static int first_temp = 0;
static int seen_variation = 0;     /* the reading has changed at least once */
static DWORD last_change = 0;

static PDH_HQUERY g_query = NULL;
static PDH_HCOUNTER g_counter = NULL;

static wchar_t ini_path[MAX_PATH];

static void pick_strings(void) {
    S = (PRIMARYLANGID(GetUserDefaultLangID()) == LANG_CHINESE) ? &str_zh : &str_en;
}

/* ---------- Settings (%APPDATA%\LenovoFanControl\auto.ini, section [Temp]) ---------- */

static void build_ini_path(void) {
    wchar_t dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", dir, MAX_PATH);
    if (n > 0 && n + 32 < MAX_PATH) {
        wcscat(dir, L"\\LenovoFanControl");
        CreateDirectoryW(dir, NULL);
        wcscpy(ini_path, dir);
        wcscat(ini_path, L"\\auto.ini");
    } else {
        DWORD m = GetModuleFileNameW(NULL, ini_path, MAX_PATH);
        wchar_t *slash = wcsrchr(ini_path, L'\\');
        if (m > 0 && slash && (size_t)(slash - ini_path) + 10 < MAX_PATH) {
            wcscpy(slash + 1, L"auto.ini");
        } else {
            wcscpy(ini_path, L"auto.ini");
        }
    }
}

static int clamp_int(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static void load_settings(void) {
    cfg.enabled = GetPrivateProfileIntW(L"Temp", L"Enabled", 0, ini_path) ? 1 : 0;
    cfg.low_below = clamp_int((int)GetPrivateProfileIntW(L"Temp", L"LowBelow", DEFAULT_LOW_BELOW, ini_path), 10, 60);
    cfg.high_at = clamp_int((int)GetPrivateProfileIntW(L"Temp", L"HighAtOrAbove", DEFAULT_HIGH_AT, ini_path), 20, 100);
    cfg.hyst = clamp_int((int)GetPrivateProfileIntW(L"Temp", L"Hysteresis", DEFAULT_HYST, ini_path), 1, 5);
    if (cfg.high_at < cfg.low_below + 2 * cfg.hyst + 2) {
        /* keep the bands from overlapping */
        cfg.low_below = DEFAULT_LOW_BELOW;
        cfg.high_at = DEFAULT_HIGH_AT;
        cfg.hyst = DEFAULT_HYST;
    }
}

static void write_int(const wchar_t *key, int v) {
    wchar_t num[8];
    int n = 0;
    if (v >= 100) num[n++] = (wchar_t)(L'0' + v / 100);
    if (v >= 10) num[n++] = (wchar_t)(L'0' + (v / 10) % 10);
    num[n++] = (wchar_t)(L'0' + v % 10);
    num[n] = 0;
    WritePrivateProfileStringW(L"Temp", key, num, ini_path);
}

static void save_settings(void) {
    WritePrivateProfileStringW(L"Temp", L"Enabled", cfg.enabled ? L"1" : L"0", ini_path);
    write_int(L"LowBelow", cfg.low_below);
    write_int(L"HighAtOrAbove", cfg.high_at);
    write_int(L"Hysteresis", cfg.hyst);
}

/* ---------- Temperature sensor (Windows "Thermal Zone Information" counters) ---------- */

static void close_sensor(void) {
    if (g_query) {
        PdhCloseQuery(g_query);
    }
    g_query = NULL;
    g_counter = NULL;
}

static int open_sensor(void) {
    close_sensor();
    if (PdhOpenQueryW(NULL, 0, &g_query) != ERROR_SUCCESS) {
        g_query = NULL;
        return 0;
    }
    if (PdhAddEnglishCounterW(g_query, L"\\Thermal Zone Information(*)\\Temperature", 0, &g_counter) != ERROR_SUCCESS) {
        close_sensor();
        return 0;
    }
    PdhCollectQueryData(g_query);
    return 1;
}

static void wide_to_ascii(const wchar_t *w, char *out, int n) {
    int len = WideCharToMultiByte(CP_ACP, 0, w, -1, out, n, NULL, NULL);
    if (len <= 0) {
        out[0] = 0;
    }
    out[n - 1] = 0;
}

/* Reads every thermal zone and returns the hottest plausible one in degrees Celsius.
 * Returns 1 on success, 0 if no valid reading is available. */
static int read_temperature(int *out_c, int log_zones) {
    if (!g_counter && !open_sensor()) {
        return 0;
    }
    if (PdhCollectQueryData(g_query) != ERROR_SUCCESS) {
        return 0;
    }

    DWORD size = 0, count = 0;
    PDH_STATUS st = PdhGetFormattedCounterArrayW(g_counter, PDH_FMT_LONG, &size, &count, NULL);
    if (st != PDH_MORE_DATA || size == 0) {
        return 0;
    }
    PDH_FMT_COUNTERVALUE_ITEM_W *items = (PDH_FMT_COUNTERVALUE_ITEM_W *)malloc(size);
    if (!items) {
        return 0;
    }

    int found = 0;
    int best = 0;
    st = PdhGetFormattedCounterArrayW(g_counter, PDH_FMT_LONG, &size, &count, items);
    if (st == ERROR_SUCCESS) {
        for (DWORD i = 0; i < count; ++i) {
            DWORD cs = items[i].FmtValue.CStatus;
            if (cs != PDH_CSTATUS_VALID_DATA && cs != PDH_CSTATUS_NEW_DATA) {
                continue;
            }
            int c = (int)items[i].FmtValue.longValue - 273;  /* Kelvin -> Celsius */
            if (log_zones) {
                char name[64];
                wide_to_ascii(items[i].szName, name, (int)sizeof(name));
                fan_log("temp: thermal zone %s = %d C%s", name, c, (c >= 10 && c <= 110) ? "" : " (ignored)");
            }
            if (c < 10 || c > 110) {
                continue;  /* not a believable temperature */
            }
            if (!found || c > best) {
                best = c;
            }
            found = 1;
        }
    }
    free(items);

    if (found) {
        *out_c = best;
    }
    return found;
}

/* ---------- Decision logic ---------- */

static int speed_rank(int speed) {
    switch (speed) {
        case AUTOAPP_SPEED_HIGH:   return 2;
        case AUTOAPP_SPEED_NORMAL: return 1;
        default:                   return 0;
    }
}

static const char* speed_label(int speed) {
    switch (speed) {
        case AUTOAPP_SPEED_HIGH: return "HIGH";
        case AUTOAPP_SPEED_LOW:  return "LOW";
        default:                 return "NORMAL";
    }
}

/* Thresholds are used as given when the fan speeds up; the hysteresis only applies
 * when going back, so the fan doesn't flip back and forth around a threshold. */
static int decide(int t) {
    int cur = (cur_mode < 0) ? AUTOAPP_SPEED_NORMAL : cur_mode;
    int target;

    switch (cur) {
        case AUTOAPP_SPEED_LOW:
            if (t >= cfg.high_at) {
                target = AUTOAPP_SPEED_HIGH;
            } else if (t >= cfg.low_below + cfg.hyst) {
                target = AUTOAPP_SPEED_NORMAL;
            } else {
                target = AUTOAPP_SPEED_LOW;
            }
            break;
        case AUTOAPP_SPEED_HIGH:
            if (t < cfg.low_below) {
                target = AUTOAPP_SPEED_LOW;
            } else if (t < cfg.high_at - cfg.hyst) {
                target = AUTOAPP_SPEED_NORMAL;
            } else {
                target = AUTOAPP_SPEED_HIGH;
            }
            break;
        default:
            if (t >= cfg.high_at) {
                target = AUTOAPP_SPEED_HIGH;
            } else if (t < cfg.low_below) {
                target = AUTOAPP_SPEED_LOW;
            } else {
                target = AUTOAPP_SPEED_NORMAL;
            }
            break;
    }

    /* Safety: a sensor that never changes may be a fixed placeholder value rather than
     * a real temperature, so Low is only allowed once the reading has moved. */
    if (target == AUTOAPP_SPEED_LOW && !seen_variation) {
        target = AUTOAPP_SPEED_NORMAL;
    }
    return target;
}

static void do_apply(int speed) {
    if (!g_apply) {
        return;
    }
    tempauto_applying = 1;
    g_apply(speed);
    tempauto_applying = 0;
}

static void set_mode(int target, int temp_c, int has_temp) {
    if (target == cur_mode) {
        return;
    }
    DWORD now = GetTickCount();
    /* Speed up right away, but wait a while before slowing down again. */
    if (cur_mode >= 0 && speed_rank(target) < speed_rank(cur_mode) &&
        now - last_change < MIN_HOLD_MS) {
        return;
    }
    if (has_temp) {
        fan_log("temp: %d C -> %s", temp_c, speed_label(target));
    } else {
        fan_log("temp: no reading -> %s", speed_label(target));
    }
    cur_mode = target;
    last_change = now;
    applied = 1;
    do_apply(target);
}

static void poll(void) {
    if (!cfg.enabled) {
        return;
    }
    if (autoapp_is_active()) {
        /* An app trigger (Auto, app list) is in charge; take over again after it. */
        cur_mode = -1;
        return;
    }

    int t = 0;
    if (read_temperature(&t, 0)) {
        if (unavailable) {
            unavailable = 0;
            fan_log("temp: sensor readable again (%d C)", t);
        }
        fail_count = 0;
        if (!have_first) {
            have_first = 1;
            first_temp = t;
        } else if (t != first_temp) {
            seen_variation = 1;
        }
        set_mode(decide(t), t, 1);
    } else {
        if (++fail_count >= FAIL_LIMIT) {
            if (!unavailable) {
                unavailable = 1;
                fan_log("temp: sensor unavailable, using Normal/High only");
            }
            /* Never Low without a reading: keep High if it is on, otherwise Normal. */
            int target = (cur_mode == AUTOAPP_SPEED_HIGH) ? AUTOAPP_SPEED_HIGH : AUTOAPP_SPEED_NORMAL;
            set_mode(target, 0, 0);
        }
    }
}

static void CALLBACK on_timer(HWND hwnd, UINT msg, UINT_PTR id, DWORD time) {
    (void)hwnd; (void)msg; (void)id; (void)time;
    poll();
}

static void reset_state(void) {
    cur_mode = -1;
    applied = 0;
    fail_count = 0;
    unavailable = 0;
    have_first = 0;
    first_temp = 0;
    seen_variation = 0;
    last_change = 0;
}

static void start_timer(void) {
    SetTimer(g_main, TEMPAUTO_TIMER_ID, POLL_INTERVAL_MS, on_timer);
}

static void disable(int restore_normal) {
    KillTimer(g_main, TEMPAUTO_TIMER_ID);
    close_sensor();
    cfg.enabled = 0;
    save_settings();
    if (restore_normal && applied) {
        applied = 0;
        do_apply(AUTOAPP_SPEED_NORMAL);  /* undo what this module set */
    }
    reset_state();
}

/* ---------- Public API ---------- */

void tempauto_init(HWND hwnd, autoapp_apply_fn apply) {
    g_main = hwnd;
    g_apply = apply;
    pick_strings();
    build_ini_path();
    load_settings();
    reset_state();
    if (cfg.enabled) {
        open_sensor();  /* if this fails now, poll() retries and falls back to Normal */
        start_timer();
    }
}

void tempauto_toggle(void) {
    pick_strings();
    if (cfg.enabled) {
        fan_log("temp: auto (temperature) turned off");
        disable(1);
        return;
    }

    int t = 0;
    if (!open_sensor() || !read_temperature(&t, 1)) {
        close_sensor();
        fan_log("temp: no readable temperature sensor, not enabled");
        MessageBoxW(g_main, S->no_sensor, S->title, MB_OK | MB_ICONINFORMATION);
        return;
    }
    fan_log("temp: auto (temperature) turned on, reading %d C (Low below %d, High from %d, margin %d)",
            t, cfg.low_below, cfg.high_at, cfg.hyst);
    reset_state();
    cfg.enabled = 1;
    save_settings();
    start_timer();
    poll();  /* react right away */
}

void tempauto_manual_override(void) {
    if (!cfg.enabled) {
        return;
    }
    fan_log("temp: speed changed by hand, auto (temperature) turned off");
    disable(0);
}

int tempauto_is_enabled(void) {
    return cfg.enabled;
}

const wchar_t* tempauto_menu_text(void) {
    pick_strings();
    return S->menu;
}
