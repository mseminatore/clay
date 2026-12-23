/*
 * date.c - Date prototype for Clay runtime
 */
#include "clay.h"
#include <time.h>
#include <stdio.h>
#include <string.h>

/* A Date made by utc() reads its fields as UTC; any other Date uses the local time zone */
static int date_is_utc(ClayObject *self) {
    return CLAY_IS_TRUE(clay_get_slot(self, "_utc"));
}

/* Helper: extract struct tm from a Date object's _timestamp slot (local time, or UTC for utc() dates) */
static struct tm date_to_tm(ClayObject *self) {
    ClayValue ts_val = clay_get_slot(self, "_timestamp");
    time_t ts = (time_t)clay_to_int(ts_val);
    struct tm *tm = date_is_utc(self) ? gmtime(&ts) : localtime(&ts);
    if (!tm) {                                   /* a time too far from 1970 for this C library */
        struct tm zero;
        memset(&zero, 0, sizeof(zero));
        zero.tm_year = 70;
        zero.tm_mday = 1;
        return zero;
    }
    return *tm;
}

/* Date now() - create a Date with current time */
static ClayValue date_now(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *d = clay_clone(self);
    clay_set_slot(d, "_timestamp", clay_int((intptr_t)time(NULL)));
    return CLAY_VAL(d);
}

/* Date nowMillis() - the current time as integer milliseconds since the Unix epoch.
 * (An integer: a 32-bit float cannot hold a timestamp to the millisecond.) */
static ClayValue date_nowMillis(ClayObject *self, int argc, ClayValue *argv) {
    (void)self; (void)argc; (void)argv;
    struct timespec ts;
#ifdef _WIN32
    timespec_get(&ts, TIME_UTC);                 /* the system clock, to well under a millisecond */
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    return clay_int((intptr_t)((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
}

/* Date fromTimestamp(ts) - create a Date from epoch seconds */
static ClayValue date_fromTimestamp(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t ts = clay_arg_integer(argc, argv, 0, "Date fromTimestamp");
    ClayObject *d = clay_clone(self);
    clay_set_slot(d, "_timestamp", clay_int(ts));
    return CLAY_VAL(d);
}

/* Date year() */
static ClayValue date_year(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    struct tm t = date_to_tm(self);
    return clay_int(t.tm_year + 1900);
}

/* Date month() - 1-12 */
static ClayValue date_month(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    struct tm t = date_to_tm(self);
    return clay_int(t.tm_mon + 1);
}

/* Date day() - 1-31 */
static ClayValue date_day(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    struct tm t = date_to_tm(self);
    return clay_int(t.tm_mday);
}

/* Date hour() - 0-23 */
static ClayValue date_hour(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    struct tm t = date_to_tm(self);
    return clay_int(t.tm_hour);
}

/* Date minute() - 0-59 */
static ClayValue date_minute(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    struct tm t = date_to_tm(self);
    return clay_int(t.tm_min);
}

/* Date second() - 0-59 */
static ClayValue date_second(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    struct tm t = date_to_tm(self);
    return clay_int(t.tm_sec);
}

/* Date weekday() - 0=Sun, 1=Mon, ..., 6=Sat */
static ClayValue date_weekday(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    struct tm t = date_to_tm(self);
    return clay_int(t.tm_wday);
}

/* Date timestamp() - epoch seconds */
static ClayValue date_timestamp(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_get_slot(self, "_timestamp");
}

/* Date utc() - the same moment, read as UTC: year, hour, format and so on then give UTC.
 * (timestamp is unchanged: epoch seconds are the same everywhere.) */
static ClayValue date_utc(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *d = clay_clone(self);
    clay_set_slot(d, "_timestamp", clay_get_slot(self, "_timestamp"));
    clay_set_slot(d, "_utc", CLAY_TRUE);
    return CLAY_VAL(d);
}

/* Date isUTC() - true for a Date made by utc() */
static ClayValue date_isUTC(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(date_is_utc(self));
}

/* Date iso8601() - "YYYY-MM-DDTHH:MM:SSZ": always UTC, whatever the Date reads as */
static ClayValue date_iso8601(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    time_t ts = (time_t)clay_to_int(clay_get_slot(self, "_timestamp"));
    struct tm *p = gmtime(&ts);
    struct tm t;
    if (p) {
        t = *p;
    } else {
        memset(&t, 0, sizeof(t));
        t.tm_year = 70;
        t.tm_mday = 1;
    }
    char buf[80];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour, t.tm_min, t.tm_sec);
    return CLAY_VAL(clay_string_new(buf));
}

/* Date toString() - "YYYY-MM-DD HH:MM:SS" */
static ClayValue date_toString(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    struct tm t = date_to_tm(self);
    char buf[80];       /* room for six ints of any size: nothing is cut */
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour, t.tm_min, t.tm_sec);
    return CLAY_VAL(clay_string_new(buf));
}

/* Date format(pattern) - strftime-style formatting */
static ClayValue date_format(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc;
    const char *pattern = clay_string_data(CLAY_OBJ(argv[0]));
    struct tm t = date_to_tm(self);
    char fixed[256];
    if (date_is_utc(self)) {
        /* %z and %Z come from the C library's idea of the zone, which differs by platform
         * (and on Windows names the local one): say "+0000" and "UTC" ourselves */
        size_t n = 0;
        for (const char *c = pattern; *c && n + 6 < sizeof(fixed); c++) {
            if (*c == '%' && c[1] == 'z') { memcpy(fixed + n, "+0000", 5); n += 5; c++; }
            else if (*c == '%' && c[1] == 'Z') { memcpy(fixed + n, "UTC", 3); n += 3; c++; }
            else if (*c == '%' && c[1] == '%') { fixed[n++] = '%'; fixed[n++] = '%'; c++; }
            else fixed[n++] = *c;
        }
        fixed[n] = '\0';
        pattern = fixed;
    }
    char buf[256];
    strftime(buf, sizeof(buf), pattern, &t);
    return CLAY_VAL(clay_string_new(buf));
}

/* Register Date methods */
void clay_date_init_methods(ClayObject *date) {
    clay_set_method_n(date, "now", date_now, 0);
    clay_set_method_n(date, "nowMillis", date_nowMillis, 0);
    clay_set_method_n(date, "fromTimestamp", date_fromTimestamp, 1);
    clay_set_method_n(date, "year", date_year, 0);
    clay_set_method_n(date, "month", date_month, 0);
    clay_set_method_n(date, "day", date_day, 0);
    clay_set_method_n(date, "hour", date_hour, 0);
    clay_set_method_n(date, "minute", date_minute, 0);
    clay_set_method_n(date, "second", date_second, 0);
    clay_set_method_n(date, "weekday", date_weekday, 0);
    clay_set_method_n(date, "timestamp", date_timestamp, 0);
    clay_set_method_n(date, "utc", date_utc, 0);
    clay_set_method_n(date, "isUTC", date_isUTC, 0);
    clay_set_method_n(date, "iso8601", date_iso8601, 0);
    clay_set_method_n(date, "toString", date_toString, 0);
    clay_set_method_n(date, "format", date_format, 1);
    clay_set_slot(date, "_timestamp", clay_int(0));
    clay_set_slot(date, "_utc", CLAY_FALSE);
}
