#ifndef UI_TIMEZONE_H
#define UI_TIMEZONE_H

#include <stdbool.h>
#include <time.h>

typedef enum {
    TZ_SELECT_CONTINUE,
    TZ_SELECT_DONE,
    TZ_SELECT_CANCELLED,
} tz_select_result_t;

void ui_timezone_init(const char *current_tz, bool show_back);

tz_select_result_t ui_timezone_update(void);

const char *ui_timezone_get_selected(void);

const char *ui_timezone_get_name(void);

// Sets TZ to the POSIX string tz and selects the stretches in which the
// zone's tzdata transitions differ from that string (see
// tools/extract_posix.py).
void ui_timezone_apply(const char *tz);

// localtime_r() for the zone set by ui_timezone_apply(): inside one of the
// zone's stretches, the stretch's fixed UT offset is used, and otherwise
// the offset from the zone's POSIX TZ rule, evaluated in ui_timezone.c
// (picolibc's tzset() wraps negative change times).
void ui_timezone_localtime(time_t t, struct tm *tm);

#endif
