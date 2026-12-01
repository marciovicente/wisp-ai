/* Wisp's interface — kept apart from the networking on purpose, so the screen
 * can be exercised without depending on WiFi at all. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The same seven states the bridge emits in /state.
 * The order matters: ui_state_from_text() does a linear search by name. */
typedef enum {
    WISP_IDLE = 0,
    WISP_WORKING,
    WISP_TOOL,
    WISP_ASKING,
    WISP_WAITING,
    WISP_DONE,
    WISP_ERROR,
    WISP_OFFLINE,      /* internal: has not connected yet */
    WISP_COUNT
} wisp_state_t;

/* One subscription limit bar (comes from cachedUsageUtilization). */
typedef struct {
    char  label[24];
    char  provider[8];
    int   pct;
    char  resets_in[8];
    char  severity[10];
    bool  active;
    int   elapsed_pct;   /* marca de ritmo medio, 0-100; -1 = nao desenhar */
} wisp_limit_t;

/* How many Claude sessions fit on screen at once. Beyond that the mascots
 * would be too small to communicate anything. */
#define WISP_MAX_SESSIONS 4

/* One Claude Code session = one mascot. */
typedef struct {
    wisp_state_t state;
    char         detail[40];   /* "Bash", "approve plan", "Deploy +1"… */
    char         project[28];
    char         model[24];
    char         provider[8];
    int          age_s;
} wisp_session_t;

typedef struct {
    wisp_session_t sessions[WISP_MAX_SESSIONS];
    int            session_count;

    wisp_limit_t   limits[4];
    int            limit_count;
    int            limits_age_s;     /* -1 = unavailable */
    wisp_limit_t   extra_limits[4];
    int            extra_limit_count;
    int            extra_limits_age_s;
    int            battery_pct;      /* -1 = unknown */
    bool           battery_charging;

    /* —— rest mode ——
     * A motionless mascot tells you nothing. After `rest_s` without a single
     * Claude event, the screen turns into a clock + weather. */
    char        clock[8];       /* "18:08" — already formatted by the bridge */
    char        day[20];        /* "Fri 14 Aug" */
    int         age_s;          /* silence since the last event; -1 = none */
    int         rest_s;         /* threshold; 0 disables rest mode */
    bool        has_weather;
    int         temp, temp_max, temp_min;
    char        condition[24];  /* "partly cloudy" */
    char        icon[12];       /* "sun","moon","cloud","rain","storm","snow","cloudsun","cloudmoon" */
} wisp_data_t;

/* —— what only the single-screen layout shows ——
 *
 * The bridge sends these only to a board that asks with ?dash=1, so the
 * 480x480 boards never parse them. Kept out of wisp_data_t on purpose: that
 * struct lives in static RAM and on the network task's stack on every board,
 * and these ~600 bytes would come out of the S3's scarcest memory for nothing. */
#define WISP_MAX_ADDONS 4
#define WISP_MAX_MACROS 4
/* Side of the Spotify cover, in pixels. The bridge sends it already at this
 * size (bridge/spotify.py, ART): change both together. */
#define WISP_COVER_SIZE 128

typedef struct {
    char addons[WISP_MAX_ADDONS][10];   /* right column, top to bottom */
    int  addon_count;

    bool has_spotify;
    char sp_title[48], sp_artist[40], sp_art[12];
    bool sp_playing;
    int  sp_pos, sp_dur;                /* seconds */

    bool has_calendar;                  /* an event, or a reason there is none (cal_err) */
    char cal_title[40], cal_at[8];
    char cal_day[12];                   /* "" today, "tomorrow", or a weekday */
    char cal_err[8];                    /* "access", "off" (app silent), "google" (feed failing) */
    int  cal_in;                        /* minutes to start; negative = minutes left */

    bool has_perm;                      /* a permission prompt waiting for a tap */
    char perm_id[16], perm_tool[20], perm_what[72], perm_project[28];

    int  macro_count;
    char macro_label[WISP_MAX_MACROS][16], macro_status[WISP_MAX_MACROS][6];
    char macro_icon[WISP_MAX_MACROS][10];   /* "terminal", "lock", "awake"; "" = label */
} wisp_extras_t;

/* A button was tapped. `body` is the JSON for the bridge's POST /act. Called
 * from the LVGL task: the handler must only queue it, never do network I/O. */
typedef void (*ui_action_cb_t)(const char *body);

/* Builds the screen. Must be called with the LVGL mutex held. */
void ui_create(void);

/* True when the screen got the single-screen layout (decided by its size in
 * ui_create). Only then does main.c ask the bridge for wisp_extras_t. */
bool ui_single_screen(void);

/* Where button taps go. */
void ui_on_action(ui_action_cb_t cb);

/* Updates the single-screen extras. Takes the mutex itself. */
void ui_update_extras(const wisp_extras_t *x);

/* Album cover: w*h RGB565 pixels, or NULL to clear. The caller keeps the
 * buffer alive until the next call. Takes the mutex itself. */
void ui_set_cover(const uint8_t *rgb565, int w, int h);

/* Updates the screen. Takes the mutex itself — callable from any task. */
void ui_update(const wisp_data_t *d);

/* Slides one screen sideways: -1 left, +1 right. Stops at the ends.
 * Takes the LVGL mutex itself — callable from any task. */
void ui_swipe(int direction);

/* Converts the JSON "st" field into the enum. Unknown -> WISP_IDLE. */
wisp_state_t ui_state_from_text(const char *s);

#ifdef __cplusplus
}
#endif
