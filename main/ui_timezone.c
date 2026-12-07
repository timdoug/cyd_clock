#include "ui_timezone.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "display.h"
#include "nvs_config.h"
#include "touch.h"
#include "i18n.h"
#include "ui_common.h"

static const char *TAG = "ui_timezone";

// Timezone definitions: {region, city, POSIX_TZ_string}
typedef struct {
    const char *region;
    const char *city;
    const char *tz;
} timezone_entry_t;

// A stretch [from, to) of UTC seconds in which a zone's local time is UTC
// plus utoff seconds instead of the time from its POSIX TZ string tz. The
// string holds only the zone's current rule, and tzdata can list
// transitions that differ from it for some years (Cuba staying on UTC-4
// from 2026 until November 2027, say).
typedef struct {
    const char *tz;
    uint32_t    from, to;
    int32_t     utoff;
} tz_override_t;

// Generated from tzdata 2026f zone1970.tab - deduplicated within each region by
// functional POSIX equivalence, largest city by population as representative.

static const char *regions[] = {
    "Africa",
    "America",
    "Antarctica",
    "Asia",
    "Atlantic",
    "Australia",
    "Europe",
    "Indian",
    "Pacific",
    "UTC",
};
#define NUM_REGIONS 10

static const timezone_entry_t timezones[] = {
    {"Africa",       "Abidjan (UTC+0, no DST)",              "GMT0"},
    {"Africa",       "Ceuta (UTC+1, DST)",                   "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Africa",       "Lagos (UTC+1, no DST)",                "WAT-1"},
    {"Africa",       "Cairo (UTC+2, DST)",                   "EET-2EEST,M4.5.5/0,M10.5.4/24"},
    {"Africa",       "Khartoum (UTC+2, no DST)",             "CAT-2"},
    {"Africa",       "Nairobi (UTC+3, no DST)",              "EAT-3"},
    {"America",      "Adak (UTC-10, DST)",                   "HST10HDT,M3.2.0,M11.1.0"},
    {"America",      "Anchorage (UTC-9, DST)",               "AKST9AKDT,M3.2.0,M11.1.0"},
    {"America",      "Los Angeles (UTC-8, DST)",             "PST8PDT,M3.2.0,M11.1.0"},
    {"America",      "Denver (UTC-7, DST)",                  "MST7MDT,M3.2.0,M11.1.0"},
    {"America",      "Phoenix (UTC-7, no DST)",              "MST7"},
    {"America",      "Chicago (UTC-6, DST)",                 "CST6CDT,M3.2.0,M11.1.0"},
    {"America",      "Mexico City (UTC-6, no DST)",          "CST6"},
    {"America",      "Havana (UTC-5, DST)",                  "CST5CDT,M3.2.0/0,M11.1.0/1"},
    {"America",      "Lima (UTC-5, no DST)",                 "<-05>5"},
    {"America",      "New York (UTC-5, DST)",                "EST5EDT,M3.2.0,M11.1.0"},
    {"America",      "Halifax (UTC-4, DST)",                 "AST4ADT,M3.2.0,M11.1.0"},
    {"America",      "Santiago (UTC-4, DST)",                "<-04>4<-03>,M9.1.6/24,M4.1.6/24"},
    {"America",      "Santo Domingo (UTC-4, no DST)",        "AST4"},
    {"America",      "St Johns (UTC-3:30, DST)",             "NST3:30NDT,M3.2.0,M11.1.0"},
    {"America",      "Miquelon (UTC-3, DST)",                "<-03>3<-02>,M3.2.0,M11.1.0"},
    {"America",      "Sao Paulo (UTC-3, no DST)",            "<-03>3"},
    {"America",      "Noronha (UTC-2, no DST)",              "<-02>2"},
    {"America",      "Nuuk (UTC-2, DST)",                    "<-02>2<-01>,M3.5.0/-1,M10.5.0/0"},
    {"America",      "Danmarkshavn (UTC+0, no DST)",         "GMT0"},
    {"Antarctica",   "Rothera (UTC-3, no DST)",              "<-03>3"},
    {"Antarctica",   "Troll (UTC+0, DST)",                   "<+00>0<+02>-2,M3.5.0/1,M10.5.0/3"},
    {"Antarctica",   "Mawson (UTC+5, no DST)",               "<+05>-5"},
    {"Antarctica",   "Davis (UTC+7, no DST)",                "<+07>-7"},
    {"Antarctica",   "Casey (UTC+8, no DST)",                "<+08>-8"},
    {"Antarctica",   "Macquarie (UTC+10, DST)",              "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Asia",         "Beirut (UTC+2, DST)",                  "EET-2EEST,M3.5.0/0,M10.5.0/0"},
    {"Asia",         "Gaza (UTC+2, DST)",                    "EET-2EEST,M3.4.4/50,M10.4.4/50"},
    {"Asia",         "Jerusalem (UTC+2, DST)",               "IST-2IDT,M3.4.4/26,M10.5.0"},
    {"Asia",         "Nicosia (UTC+2, DST)",                 "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Asia",         "Baghdad (UTC+3, no DST)",              "<+03>-3"},
    {"Asia",         "Tehran (UTC+3:30, no DST)",            "<+0330>-3:30"},
    {"Asia",         "Dubai (UTC+4, no DST)",                "<+04>-4"},
    {"Asia",         "Kabul (UTC+4:30, no DST)",             "<+0430>-4:30"},
    {"Asia",         "Karachi (UTC+5, no DST)",              "PKT-5"},
    {"Asia",         "Kolkata (UTC+5:30, no DST)",           "IST-5:30"},
    {"Asia",         "Kathmandu (UTC+5:45, no DST)",         "<+0545>-5:45"},
    {"Asia",         "Dhaka (UTC+6, no DST)",                "<+06>-6"},
    {"Asia",         "Yangon (UTC+6:30, no DST)",            "<+0630>-6:30"},
    {"Asia",         "Jakarta (UTC+7, no DST)",              "WIB-7"},
    {"Asia",         "Shanghai (UTC+8, no DST)",             "CST-8"},
    {"Asia",         "Tokyo (UTC+9, no DST)",                "JST-9"},
    {"Asia",         "Vladivostok (UTC+10, no DST)",         "<+10>-10"},
    {"Asia",         "Sakhalin (UTC+11, no DST)",            "<+11>-11"},
    {"Asia",         "Kamchatka (UTC+12, no DST)",           "<+12>-12"},
    {"Atlantic",     "Bermuda (UTC-4, DST)",                 "AST4ADT,M3.2.0,M11.1.0"},
    {"Atlantic",     "Stanley (UTC-3, no DST)",              "<-03>3"},
    {"Atlantic",     "South Georgia (UTC-2, no DST)",        "<-02>2"},
    {"Atlantic",     "Azores (UTC-1, DST)",                  "<-01>1<+00>,M3.5.0/0,M10.5.0/1"},
    {"Atlantic",     "Cape Verde (UTC-1, no DST)",           "<-01>1"},
    {"Atlantic",     "Canary (UTC+0, DST)",                  "WET0WEST,M3.5.0/1,M10.5.0"},
    {"Australia",    "Perth (UTC+8, no DST)",                "AWST-8"},
    {"Australia",    "Eucla (UTC+8:45, no DST)",             "<+0845>-8:45"},
    {"Australia",    "Adelaide (UTC+9:30, DST)",             "ACST-9:30ACDT,M10.1.0,M4.1.0/3"},
    {"Australia",    "Darwin (UTC+9:30, no DST)",            "ACST-9:30"},
    {"Australia",    "Brisbane (UTC+10, no DST)",            "AEST-10"},
    {"Australia",    "Sydney (UTC+10, DST)",                 "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Australia",    "Lord Howe (UTC+10:30, DST)",           "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0"},
    {"Europe",       "Dublin (UTC+0, DST)",                  "IST-1GMT0,M10.5.0,M3.5.0/1"},
    {"Europe",       "London (UTC+0, DST)",                  "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Europe",       "Paris (UTC+1, DST)",                   "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe",       "Athens (UTC+2, DST)",                  "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe",       "Kaliningrad (UTC+2, no DST)",          "EET-2"},
    {"Europe",       "Istanbul (UTC+3, no DST)",             "<+03>-3"},
    {"Europe",       "Samara (UTC+4, no DST)",               "<+04>-4"},
    {"Indian",       "Mauritius (UTC+4, no DST)",            "<+04>-4"},
    {"Indian",       "Maldives (UTC+5, no DST)",             "<+05>-5"},
    {"Indian",       "Chagos (UTC+6, no DST)",               "<+06>-6"},
    {"Pacific",      "Pago Pago (UTC-11, no DST)",           "SST11"},
    {"Pacific",      "Honolulu (UTC-10, no DST)",            "HST10"},
    {"Pacific",      "Marquesas (UTC-9:30, no DST)",         "<-0930>9:30"},
    {"Pacific",      "Gambier (UTC-9, no DST)",              "<-09>9"},
    {"Pacific",      "Pitcairn (UTC-8, no DST)",             "<-08>8"},
    {"Pacific",      "Easter (UTC-6, DST)",                  "<-06>6<-05>,M9.1.6/22,M4.1.6/22"},
    {"Pacific",      "Galapagos (UTC-6, no DST)",            "<-06>6"},
    {"Pacific",      "Palau (UTC+9, no DST)",                "<+09>-9"},
    {"Pacific",      "Guam (UTC+10, no DST)",                "ChST-10"},
    {"Pacific",      "Norfolk (UTC+11, DST)",                "<+11>-11<+12>,M10.1.0,M4.1.0/3"},
    {"Pacific",      "Noumea (UTC+11, no DST)",              "<+11>-11"},
    {"Pacific",      "Auckland (UTC+12, DST)",               "NZST-12NZDT,M9.5.0,M4.1.0/3"},
    {"Pacific",      "Fiji (UTC+12, no DST)",                "<+12>-12"},
    {"Pacific",      "Chatham (UTC+12:45, DST)",             "<+1245>-12:45<+1345>,M9.5.0/2:45,M4.1.0/3:45"},
    {"Pacific",      "Tongatapu (UTC+13, no DST)",           "<+13>-13"},
    {"Pacific",      "Kiritimati (UTC+14, no DST)",          "<+14>-14"},
    {"UTC",          "UTC (UTC+0)",                          "UTC0"},
};
#define NUM_TIMEZONES ((int)(sizeof(timezones) / sizeof(timezones[0])))

static const tz_override_t tz_overrides[] = {
    {"CST5CDT,M3.2.0/0,M11.1.0/1", 1772946000u, 1825563600u, -14400},  // 2026-03-08 05:00 to 2027-11-07 05:00 UTC, CDT
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2107897200u, 2121811200u, 7200},  // 2036-10-17 23:00 to 2037-03-28 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2138742000u, 2153260800u, 7200},  // 2037-10-09 23:00 to 2038-03-27 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2168982000u, 2184710400u, 7200},  // 2038-09-24 23:00 to 2039-03-26 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2199826800u, 2216160000u, 7200},  // 2039-09-16 23:00 to 2040-03-24 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2230066800u, 2234304000u, 7200},  // 2040-08-31 23:00 to 2040-10-20 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2260911600u, 2264544000u, 7200},  // 2041-08-23 23:00 to 2041-10-05 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2291756400u, 2295388800u, 7200},  // 2042-08-15 23:00 to 2042-09-27 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2321996400u, 2326233600u, 7200},  // 2043-07-31 23:00 to 2043-09-19 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2352841200u, 2356473600u, 7200},  // 2044-07-22 23:00 to 2044-09-03 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2383686000u, 2387318400u, 7200},  // 2045-07-14 23:00 to 2045-08-26 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2413926000u, 2418163200u, 7200},  // 2046-06-29 23:00 to 2046-08-18 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2444770800u, 2448403200u, 7200},  // 2047-06-21 23:00 to 2047-08-03 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2475010800u, 2479248000u, 7200},  // 2048-06-05 23:00 to 2048-07-25 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2505855600u, 2509488000u, 7200},  // 2049-05-28 23:00 to 2049-07-10 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2536700400u, 2540332800u, 7200},  // 2050-05-20 23:00 to 2050-07-02 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2566940400u, 2571177600u, 7200},  // 2051-05-05 23:00 to 2051-06-24 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2597785200u, 2601417600u, 7200},  // 2052-04-26 23:00 to 2052-06-08 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2628025200u, 2632262400u, 7200},  // 2053-04-11 23:00 to 2053-05-31 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2658870000u, 2663107200u, 7200},  // 2054-04-03 23:00 to 2054-05-23 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2676409200u, 2693347200u, 7200},  // 2054-10-23 23:00 to 2055-05-08 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2708463600u, 2724192000u, 7200},  // 2055-10-29 23:00 to 2056-04-29 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2739913200u, 2754432000u, 7200},  // 2056-10-27 23:00 to 2057-04-14 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 2771362800u, 2785276800u, 7200},  // 2057-10-26 23:00 to 2058-04-06 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3117913200u, 3131827200u, 7200},  // 2068-10-19 23:00 to 2069-03-30 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3148758000u, 3163276800u, 7200},  // 2069-10-11 23:00 to 2070-03-29 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3179602800u, 3194726400u, 7200},  // 2070-10-03 23:00 to 2071-03-28 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3209842800u, 3226176000u, 7200},  // 2071-09-18 23:00 to 2072-03-26 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3240687600u, 3244320000u, 7200},  // 2072-09-09 23:00 to 2072-10-22 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3271532400u, 3275164800u, 7200},  // 2073-09-01 23:00 to 2073-10-14 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3301772400u, 3306009600u, 7200},  // 2074-08-17 23:00 to 2074-10-06 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3332617200u, 3336249600u, 7200},  // 2075-08-09 23:00 to 2075-09-21 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3362857200u, 3367094400u, 7200},  // 2076-07-24 23:00 to 2076-09-12 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3393702000u, 3397939200u, 7200},  // 2077-07-16 23:00 to 2077-09-04 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3424546800u, 3428179200u, 7200},  // 2078-07-08 23:00 to 2078-08-20 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3454786800u, 3459024000u, 7200},  // 2079-06-23 23:00 to 2079-08-12 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3485631600u, 3489264000u, 7200},  // 2080-06-14 23:00 to 2080-07-27 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3516476400u, 3520108800u, 7200},  // 2081-06-06 23:00 to 2081-07-19 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3546716400u, 3550953600u, 7200},  // 2082-05-22 23:00 to 2082-07-11 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3577561200u, 3581193600u, 7200},  // 2083-05-14 23:00 to 2083-06-26 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3607801200u, 3612038400u, 7200},  // 2084-04-28 23:00 to 2084-06-17 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3638646000u, 3642883200u, 7200},  // 2085-04-20 23:00 to 2085-06-09 00:00 UTC, EET
    {"EET-2EEST,M3.4.4/50,M10.4.4/50", 3669490800u, 3673123200u, 7200},  // 2086-04-12 23:00 to 2086-05-25 00:00 UTC, EET
    {NULL, 0, 0, 0},
};

typedef enum {
    TZ_STATE_REGION,
    TZ_STATE_CITY,
} tz_ui_state_t;

static tz_ui_state_t ui_state = TZ_STATE_REGION;
static int selected_region = 0;
static int selected_tz = 0;
static int list_scroll = 0;
static bool selection_made = false;
static bool show_back_button = false;
static ui_list_touch_t list_touch;

static int city_indices[30];
static int city_count = 0;

static void draw_region_list(void);
static void draw_city_list(void);

static void build_city_list(int region_idx) {
    const char *region = regions[region_idx];
    city_count = 0;
    for (int i = 0; i < NUM_TIMEZONES; i++) {
        if (strcmp(timezones[i].region, region) == 0) {
            if (city_count >= (int)(sizeof(city_indices) / sizeof(city_indices[0]))) break;
            city_indices[city_count++] = i;
        }
    }
}

static int list_count(void) {
    return (ui_state == TZ_STATE_REGION) ? NUM_REGIONS : city_count;
}

static void draw_current_list(void) {
    if (ui_state == TZ_STATE_REGION) draw_region_list();
    else draw_city_list();
}

static void draw_region_list(void) {
    const char *labels[NUM_REGIONS];
    for (int i = 0; i < NUM_REGIONS; i++) {
        labels[i] = regions[i];
    }
    ui_draw_list(labels, NUM_REGIONS, list_scroll, selected_region);
}

// Replace the generated English DST annotation with the translated
// term at render time: "Cairo (UTC+2, DST)" -> "Cairo (UTC+2, <tr>)".
// The table and the persisted timezone name stay English, so stored
// selections keep matching across language changes. Sized for the
// longest prefix plus a shaped/multi-byte phrase.
static char city_labels[sizeof(city_indices) / sizeof(city_indices[0])][96];

static const char *localize_city_label(const char *city, char *out, size_t len) {
    size_t cl = strlen(city);
    str_id_t id;
    size_t tail;
    if (cl >= 6 && strcmp(city + cl - 6, ", DST)") == 0) {
        id = STR_DST;
        tail = 6;
    } else if (cl >= 9 && strcmp(city + cl - 9, ", no DST)") == 0) {
        id = STR_NO_DST;
        tail = 9;
    } else {
        return city;    // "UTC (UTC+0)" and friends
    }
    snprintf(out, len, "%.*s, %s)", (int)(cl - tail), city, tr(id));
    return out;
}

static void draw_city_list(void) {
    const char *labels[city_count];
    int selected_city = -1;
    for (int i = 0; i < city_count; i++) {
        labels[i] = localize_city_label(timezones[city_indices[i]].city,
                                        city_labels[i], sizeof(city_labels[i]));
        if (city_indices[i] == selected_tz) {
            selected_city = i;
        }
    }
    ui_draw_list(labels, city_count, list_scroll, selected_city);
}

static void enter_region_view(void) {
    ui_state = TZ_STATE_REGION;
    list_scroll = ui_list_scroll_to_item(selected_region, NUM_REGIONS);
    // Composed header + self-contained list rows cover everything but
    // the band between them; no full clear, no black flash.
    display_fill_rect(0, UI_HEADER_HEIGHT, DISPLAY_WIDTH,
                      UI_LIST_START_Y - UI_HEADER_HEIGHT, COLOR_BLACK);
    ui_draw_header(tr(STR_SELECT_REGION), show_back_button);
    draw_region_list();
}

static void enter_city_view(void) {
    ui_state = TZ_STATE_CITY;
    build_city_list(selected_region);
    list_scroll = 0;

    for (int i = 0; i < city_count; i++) {
        if (city_indices[i] == selected_tz) {
            list_scroll = ui_list_scroll_to_item(i, city_count);
            break;
        }
    }
    list_scroll = ui_list_clamp_scroll(list_scroll, city_count);

    display_fill_rect(0, UI_HEADER_HEIGHT, DISPLAY_WIDTH,
                      UI_LIST_START_Y - UI_HEADER_HEIGHT, COLOR_BLACK);
    ui_draw_header(regions[selected_region], true);
    draw_city_list();
}

void ui_timezone_init(const char *current_tz, bool show_back) {
    ESP_LOGI(TAG, "Initializing timezone selector");
    selection_made = false;
    show_back_button = show_back;
    ui_list_touch_reset(&list_touch);

    selected_tz = 0;
    selected_region = 0;
    if (current_tz) {
        // Several zones share one POSIX string (Paris and Ceuta, Halifax and
        // Bermuda, ...), so a string match alone restores the first table
        // entry rather than the city the user picked. Prefer the persisted
        // display name when it still resolves to the active POSIX string
        // (a tzdata update may have changed an entry's string, in which case
        // the name no longer describes what the clock is running).
        char stored_name[MAX_TIMEZONE_NAME_LEN];
        bool have_name = nvs_config_get_timezone_name(stored_name);
        int match = -1;
        for (int i = 0; i < NUM_TIMEZONES && match < 0; i++) {
            if (strcmp(timezones[i].tz, current_tz) != 0) continue;
            if (have_name) {
                char name[MAX_TIMEZONE_NAME_LEN];
                snprintf(name, sizeof(name), "%s/%s",
                         timezones[i].region, timezones[i].city);
                if (strcmp(name, stored_name) == 0) match = i;
            }
        }
        for (int i = 0; i < NUM_TIMEZONES && match < 0; i++) {
            if (strcmp(timezones[i].tz, current_tz) == 0) match = i;
        }
        if (match >= 0) {
            selected_tz = match;
            for (int r = 0; r < NUM_REGIONS; r++) {
                if (strcmp(timezones[match].region, regions[r]) == 0) {
                    selected_region = r;
                    break;
                }
            }
        }
    }

    enter_region_view();
}

tz_select_result_t ui_timezone_update(void) {
    if (selection_made) {
        return TZ_SELECT_DONE;
    }

    touch_point_t touch;
    bool pressed = touch_read(&touch);
    ui_list_touch_result_t touch_result =
        ui_list_touch_update(&list_touch, &touch, pressed, list_count(), &list_scroll);

    if (touch_result == UI_LIST_TOUCH_SCROLLED) {
        draw_current_list();
        return TZ_SELECT_CONTINUE;
    }

    if (touch_result != UI_LIST_TOUCH_TAPPED) {
        return TZ_SELECT_CONTINUE;
    }

    const touch_point_t *tap_start = &list_touch.tap_start;

    if (ui_back_button_hit(tap_start)) {
        if (ui_state == TZ_STATE_CITY) {
            enter_region_view();
            return TZ_SELECT_CONTINUE;
        } else if (show_back_button) {
            return TZ_SELECT_CANCELLED;
        }
    }

    int item = ui_list_tap_to_item(tap_start, list_scroll, list_count());
    if (item >= 0) {
        if (ui_state == TZ_STATE_REGION) {
            selected_region = item;
            enter_city_view();
        } else {
            selected_tz = city_indices[item];
            selection_made = true;
            return TZ_SELECT_DONE;
        }
    }

    return TZ_SELECT_CONTINUE;
}

const char *ui_timezone_get_selected(void) {
    return timezones[selected_tz].tz;
}

const char *ui_timezone_get_name(void) {
    static char name_buf[64];
    snprintf(name_buf, sizeof(name_buf), "%s/%s",
             timezones[selected_tz].region, timezones[selected_tz].city);
    return name_buf;
}

// POSIX TZ rules, evaluated here instead of by the C library: picolibc's
// tzset() parses a change time with sscanf("%hu"), so the negative hours
// of RFC 9636 wrap ("M3.5.0/-1", America/Nuuk, becomes 65535 h) and DST
// then runs from January to the end of October.

typedef struct {
    char    kind;     // 'M' (month.week.weekday), 'J' (1-365, no Feb 29), 'D' (0-365)
    uint8_t m, w, d;  // for 'M'
    int16_t day;      // for 'J' and 'D'
    int32_t secs;     // local time of the change, -167 to 167 hours
} tz_change_t;

static struct {
    bool        valid;
    bool        has_dst;
    int32_t     std_utoff, dst_utoff;  // seconds east of UTC
    tz_change_t start, end;
} rule;

static bool parse_name(const char **p) {
    const char *s = *p;
    int n = 0;
    if (*s == '<') {
        for (s++; isalnum((unsigned char)*s) || *s == '+' || *s == '-'; s++) n++;
        if (*s++ != '>') return false;
    } else {
        for (; isalpha((unsigned char)*s); s++) n++;
    }
    if (n < 3) return false;
    *p = s;
    return true;
}

static bool parse_num(const char **p, int lo, int hi, int *out) {
    const char *s = *p;
    int v = 0;
    if (!isdigit((unsigned char)*s)) return false;
    while (isdigit((unsigned char)*s)) {
        v = v * 10 + (*s++ - '0');
        if (v > hi) return false;
    }
    if (v < lo) return false;
    *out = v;
    *p = s;
    return true;
}

// [+-]hh[:mm[:ss]] in seconds, hh at most max_h
static bool parse_hms(const char **p, int max_h, int32_t *out) {
    const char *s = *p;
    int sign = 1, h, m = 0, sec = 0;
    if (*s == '+' || *s == '-') sign = *s++ == '-' ? -1 : 1;
    if (!parse_num(&s, 0, max_h, &h)) return false;
    if (*s == ':') {
        s++;
        if (!parse_num(&s, 0, 59, &m)) return false;
        if (*s == ':') {
            s++;
            if (!parse_num(&s, 0, 59, &sec)) return false;
        }
    }
    *out = sign * (h * 3600 + m * 60 + sec);
    *p = s;
    return true;
}

static bool parse_change(const char **p, tz_change_t *c) {
    const char *s = *p;
    int a, b, d;
    if (*s == 'M') {
        s++;
        if (!parse_num(&s, 1, 12, &a) || *s++ != '.' || !parse_num(&s, 1, 5, &b) ||
            *s++ != '.' || !parse_num(&s, 0, 6, &d))
            return false;
        c->kind = 'M';
        c->m = a;
        c->w = b;
        c->d = d;
    } else if (*s == 'J') {
        s++;
        if (!parse_num(&s, 1, 365, &a)) return false;
        c->kind = 'J';
        c->day = a;
    } else {
        if (!parse_num(&s, 0, 365, &a)) return false;
        c->kind = 'D';
        c->day = a;
    }
    c->secs = 2 * 3600;
    if (*s == '/') {
        s++;
        if (!parse_hms(&s, 167, &c->secs)) return false;
    }
    *p = s;
    return true;
}

static bool parse_rule(const char *s) {
    int32_t off;
    if (!parse_name(&s) || !parse_hms(&s, 24, &off)) return false;
    rule.std_utoff = -off;
    rule.has_dst = false;
    if (*s == '\0') return true;
    if (!parse_name(&s)) return false;
    rule.dst_utoff = rule.std_utoff + 3600;
    if (*s != ',') {
        if (!parse_hms(&s, 24, &off)) return false;
        rule.dst_utoff = -off;
    }
    if (*s != ',') return false;
    s++;
    if (!parse_change(&s, &rule.start) || *s != ',') return false;
    s++;
    if (!parse_change(&s, &rule.end) || *s != '\0') return false;
    rule.has_dst = true;
    return true;
}

static bool is_leap(int64_t y) {
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

// Days from 1970-01-01 to y-m-d in the proleptic Gregorian calendar
static int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

// UTC time of a change in year y, with UTC offset utoff in force before it
static int64_t change_time(const tz_change_t *c, int64_t y, int32_t utoff) {
    static const uint8_t month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int64_t days;
    if (c->kind == 'M') {
        int64_t first = days_from_civil(y, c->m, 1);
        int wday = (int)(((first + 4) % 7 + 7) % 7);  // 1970-01-01 was a Thursday
        int len = month_days[c->m - 1] + (c->m == 2 && is_leap(y));
        int day = (c->d - wday + 7) % 7 + (c->w - 1) * 7;
        while (day >= len) day -= 7;
        days = first + day;
    } else if (c->kind == 'J') {
        days = days_from_civil(y, 1, 1) + c->day - 1 + (is_leap(y) && c->day >= 60);
    } else {
        days = days_from_civil(y, 1, 1) + c->day;
    }
    return days * 86400 + c->secs - utoff;
}

static int32_t rule_utoff(time_t t) {
    if (!rule.has_dst) return rule.std_utoff;
    struct tm tm;
    time_t local = t + rule.std_utoff;
    gmtime_r(&local, &tm);
    int64_t y = tm.tm_year + 1900LL;
    int64_t start = change_time(&rule.start, y, rule.std_utoff);
    int64_t end = change_time(&rule.end, y, rule.dst_utoff);
    bool dst = start < end ? (t >= start && t < end) : (t >= start || t < end);
    return dst ? rule.dst_utoff : rule.std_utoff;
}

// The applied zone's stretches: overrides[0 .. num_overrides - 1].
static const tz_override_t *overrides;
static int num_overrides;

void ui_timezone_apply(const char *tz) {
    ESP_LOGI(TAG, "Setting timezone: %s", tz);
    // For any other user of the C library's local time
    setenv("TZ", tz, 1);
    tzset();

    rule.valid = parse_rule(tz);
    if (!rule.valid) ESP_LOGW(TAG, "Not a POSIX TZ rule; local time from localtime_r()");

    overrides = NULL;
    num_overrides = 0;
    for (const tz_override_t *o = tz_overrides; o->tz; o++) {
        if (strcmp(o->tz, tz) != 0) continue;
        if (!overrides) overrides = o;
        num_overrides++;
    }
    if (num_overrides) ESP_LOGI(TAG, "%d tzdata override(s)", num_overrides);
}

void ui_timezone_localtime(time_t t, struct tm *tm) {
    int32_t utoff;
    int i = 0;
    // Sorted by start: the stretches that ended by t are skipped, and t is
    // inside the next one if that one has started.
    while (i < num_overrides && t >= (time_t)overrides[i].from && t >= (time_t)overrides[i].to)
        i++;
    if (i < num_overrides && t >= (time_t)overrides[i].from) {
        utoff = overrides[i].utoff;
    } else if (rule.valid) {
        utoff = rule_utoff(t);
    } else {
        localtime_r(&t, tm);
        return;
    }
    time_t local = t + utoff;
    gmtime_r(&local, tm);
    tm->tm_isdst = rule.valid && rule.has_dst && utoff != rule.std_utoff;
}
