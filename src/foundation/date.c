/*
 * NSDate, NSTimeZone, NSLocale, NSCalendar, and NSDateFormatter HLE.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>

#include <psp2/apputil.h>
#include <psp2/system_param.h>

#include "objc.h"

#define REF 978307200.0                  /* seconds from 1970 to 2001 */
#define UNDEF 0x7fffffff                 /* NSUndefinedDateComponent */
#define NS_NOT_FOUND 0x7fffffffu
#define DISTANT_FUTURE 63113904000.0
#define DISTANT_PAST (-63114076800.0)
#define DAY_MS 86400000LL

/* NSCalendarUnit: field k of NSDateComponents is unit 2 << k */
enum {
	U_ERA = 2, U_YEAR = 4, U_MONTH = 8, U_DAY = 16, U_HOUR = 32, U_MINUTE = 64, U_SECOND = 128, U_WEEK = 256,
	U_WEEKDAY = 512, U_WEEKDAY_ORDINAL = 1024, U_QUARTER = 2048, U_WEEK_OF_MONTH = 4096, U_WEEK_OF_YEAR = 8192,
	U_YEAR_FOR_WEEK = 16384, U_CALENDAR = 1 << 20, U_TIME_ZONE = 1 << 21,
};
enum {
	F_ERA, F_YEAR, F_MONTH, F_DAY, F_HOUR, F_MINUTE, F_SECOND, F_WEEK, F_WEEKDAY, F_WEEKDAY_ORDINAL,
	F_QUARTER, F_WEEK_OF_MONTH, F_WEEK_OF_YEAR, F_YEAR_FOR_WEEK, NFIELDS
};
static const char *const FIELD_NAMES[NFIELDS] = { "Era", "Year", "Month", "Day", "Hour", "Minute", "Second", "Week",
	"Weekday", "WeekdayOrdinal", "Quarter", "WeekOfMonth", "WeekOfYear", "YearForWeekOfYear" };

/* ---- a growing UTF-8 buffer ---------------------------------------------------------- */

typedef struct { char *p; size_t n, cap; } sbuf;

static void sb_add(sbuf *b, const char *s, size_t n)
{
	if (b->n + n + 1 > b->cap) {
		b->cap = (b->n + n + 1) * 2;
		b->p = realloc(b->p, b->cap);
	}
	if (n)
		memcpy(b->p + b->n, s, n);
	b->n += n;
	b->p[b->n] = 0;
}

static void sb_puts(sbuf *b, const char *s) { sb_add(b, s, strlen(s)); }

static void __attribute__((format(printf, 2, 3))) sb_printf(sbuf *b, const char *fmt, ...)
{
	char tmp[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n > 0)
		sb_add(b, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
}

/* (v < 0 ? "-" : "") + |v| zero-padded to n digits */
static void sb_pad(sbuf *b, int64_t v, int n)
{
	char digits[32];
	int len = snprintf(digits, sizeof(digits), "%lld", (long long)(v < 0 ? -v : v));
	if (v < 0)
		sb_add(b, "-", 1);
	for (int i = len; i < n; i++)
		sb_add(b, "0", 1);
	sb_add(b, digits, (size_t)len);
}

static void p2(sbuf *b, int v) { sb_printf(b, "%02d", v); }

/* autoreleased NSString of the buffer; frees it */
static id sb_string(sbuf *b)
{
	id s = nsstr(b->p ? b->p : "");
	free(b->p);
	b->p = NULL;
	b->n = b->cap = 0;
	return s;
}

/* the first `count` code points of a UTF-8 string */
static void sb_prefix(sbuf *b, const char *s, int count)
{
	const char *p = s;
	for (int k = 0; *p && k < count; k++) {
		p++;
		while ((*p & 0xc0) == 0x80)
			p++;
	}
	sb_add(b, s, (size_t)(p - s));
}

/* ---- Gregorian calendar (proleptic, UTC) ------------------------------------------- */

static int64_t floor_div(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
static int64_t floor_mod(int64_t a, int64_t b) { return a - floor_div(a, b) * b; }

static int64_t days_from_civil(int64_t y, int64_t m, int64_t d)
{
	y -= m <= 2;
	int64_t era = floor_div(y, 400);
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, int *m, int *d)
{
	z += 719468;
	int64_t era = floor_div(z, 146097);
	int64_t doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;
	*d = (int)(doy - (153 * mp + 2) / 5 + 1);
	*m = (int)(mp < 10 ? mp + 3 : mp - 9);
	*y = yoe + era * 400 + (*m <= 2);
}

static int is_leap(int64_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

/* the day number (since 1970) of y-mo-d, months and days overflowing as Date.UTC */
static int64_t day_number(int64_t y, int64_t mo, int64_t d)
{
	int64_t yy = y + floor_div(mo - 1, 12), mm = floor_mod(mo - 1, 12) + 1;
	return days_from_civil(yy, mm, 1) + d - 1;
}

/* Date.UTC without the 0-99 -> 1900s rule (every field may overflow) */
static int64_t utc_ms(int64_t y, int64_t mo, int64_t d, int64_t h, int64_t mi, int64_t s, int64_t ms)
{
	return day_number(y, mo, d) * DAY_MS + h * 3600000 + mi * 60000 + s * 1000 + ms;
}

static int days_in_month(int64_t y, int mo) { return (int)(day_number(y, mo + 1, 1) - day_number(y, mo, 1)); }

/* 1 = Sunday ... 7 = Saturday */
static int weekday_of_day(int64_t days) { return (int)(((days % 7) + 11) % 7) + 1; }
static int weekday_of(int64_t y, int mo, int d) { return weekday_of_day(day_number(y, mo, d)); }

/* broken-down time (wall clock fields of a moment in a zone) */
typedef struct {
	int64_t year;
	int month, day, hour, minute, second, msec, weekday, doy, off;
} fields;

/* the UTC fields of ms since 1970 */
static void split_ms(int64_t ms, fields *f)
{
	int64_t days = floor_div(ms, DAY_MS), rem = ms - days * DAY_MS;
	civil_from_days(days, &f->year, &f->month, &f->day);
	f->hour = (int)(rem / 3600000);
	f->minute = (int)(rem / 60000 % 60);
	f->second = (int)(rem / 1000 % 60);
	f->msec = (int)(rem % 1000);
	f->weekday = weekday_of_day(days);
	f->doy = (int)(days - days_from_civil(f->year, 1, 1)) + 1;
	f->off = 0;
}

/* ICU week numbering: week 1 is the first week with at least min_days days */
static void week_of_year(int64_t year, int doy, int fw, int min_days, int *w_out, int64_t *y_out)
{
	int jan1dow = weekday_of(year, 1, 1);
	int rel = (jan1dow - fw + 7) % 7;
	int w = (doy - 1 + rel) / 7 + (7 - rel >= min_days ? 1 : 0);
	if (w == 0) {   /* the last week of the previous year */
		int64_t py = year - 1;
		week_of_year(py, (is_leap(py) ? 366 : 365) + doy, fw, min_days, w_out, y_out);
		return;
	}
	int ylen = is_leap(year) ? 366 : 365;
	int nrel = (weekday_of(year + 1, 1, 1) - fw + 7) % 7;
	if (7 - nrel >= min_days && doy > ylen - nrel) {
		*w_out = 1;
		*y_out = year + 1;
		return;
	}
	*w_out = w;
	*y_out = year;
}

static int week_of_month(int64_t year, int month, int day, int fw, int min_days)
{
	int rel = (weekday_of(year, month, 1) - fw + 7) % 7;
	return (day - 1 + rel) / 7 + (7 - rel >= min_days ? 1 : 0);
}

/* ---- the clock and the Vita's settings ---------------------------------------------------- */

static double now(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (double)tv.tv_sec - REF + tv.tv_usec / 1e6;
}

static int sys_param(unsigned int which, int fallback)
{
	int v;
	return sceAppUtilSystemParamGetInt(which, &v) < 0 ? fallback : v;
}

/* Vita system languages mapped to iOS language codes */
typedef struct {
	int sce;               /* SceSystemParamLang */
	const char *locale;    /* +currentLocale identifier */
	const char *ios;       /* +preferredLanguages[0] */
	const char *zone;      /* the zone to name the system time zone after, when it fits */
} vita_lang;

static const vita_lang LANGS[] = {
	{ 0, "ja_JP", "ja", "Asia/Tokyo" },        { 1, "en_US", "en", NULL },
	{ 2, "fr_FR", "fr", "Europe/Paris" },       { 3, "es_ES", "es", "Europe/Madrid" },
	{ 4, "de_DE", "de", "Europe/Berlin" },      { 5, "it_IT", "it", "Europe/Rome" },
	{ 6, "nl_NL", "nl", "Europe/Amsterdam" },   { 7, "pt_PT", "pt-PT", "Europe/Lisbon" },
	{ 8, "ru_RU", "ru", "Europe/Moscow" },      { 9, "ko_KR", "ko", "Asia/Seoul" },
	{ 10, "zh_TW", "zh-Hant", "Asia/Taipei" },  { 11, "zh_CN", "zh-Hans", "Asia/Shanghai" },
	{ 12, "fi_FI", "fi", "Europe/Helsinki" },   { 13, "sv_SE", "sv", "Europe/Stockholm" },
	{ 14, "da_DK", "da", "Europe/Copenhagen" }, { 15, "nb_NO", "nb", "Europe/Oslo" },
	{ 16, "pl_PL", "pl", "Europe/Warsaw" },     { 17, "pt_BR", "pt", "America/Sao_Paulo" },
	{ 18, "en_GB", "en-GB", "Europe/London" },  { 19, "tr_TR", "tr", "Europe/Istanbul" },
};

static const vita_lang *system_lang(void)
{
	static const vita_lang *lang;
	if (!lang) {
		int v = sys_param(SCE_SYSTEM_PARAM_ID_LANG, 1);
		lang = &LANGS[1];   /* English (United States) */
		for (size_t i = 0; i < sizeof(LANGS) / sizeof(LANGS[0]); i++)
			if (LANGS[i].sce == v)
				lang = &LANGS[i];
	}
	return lang;
}

static const char *current_id(void) { return system_lang()->locale; }

/* ---- time zones ------------------------------------------------------------------------ */

enum { RULE_NONE, RULE_US, RULE_EU, RULE_AU, RULE_NZ };

/* a zone of the built-in table: tzdata (2013) abbreviations where CLDR's
 * en-US names (and so Intl) only have "GMT+9" forms, else Intl's en-US short
 * names; NULL abbreviations use the offset form ("GMT+9") */
typedef struct {
	const char *name;
	int std;                          /* seconds east of GMT, standard time */
	int rule;
	const char *abbr_std, *abbr_dst;  /* abbr_dst NULL: abbr_std all year */
	const char *long_std, *long_dst;  /* English long names; NULL: the zone's name */
} zone_def;

#define H(h) ((h) * 3600)
#define CET(n) { n, H(1), RULE_EU, "CET", "CEST", "Central European Standard Time", "Central European Summer Time" }
#define EET(n) { n, H(2), RULE_EU, "EET", "EEST", "Eastern European Standard Time", "Eastern European Summer Time" }
static const zone_def ZONES[] = {
	{ "Asia/Seoul", H(9), RULE_NONE, "KST", NULL, "Korean Standard Time", NULL },
	{ "Asia/Tokyo", H(9), RULE_NONE, "JST", NULL, "Japan Standard Time", NULL },
	{ "Asia/Shanghai", H(8), RULE_NONE, "CST", NULL, "China Standard Time", NULL },
	{ "Asia/Chongqing", H(8), RULE_NONE, "CST", NULL, "China Standard Time", NULL },
	{ "Asia/Harbin", H(8), RULE_NONE, "CST", NULL, "China Standard Time", NULL },
	{ "Asia/Taipei", H(8), RULE_NONE, "CST", NULL, "Taipei Standard Time", NULL },
	{ "Asia/Macau", H(8), RULE_NONE, "CST", NULL, "China Standard Time", NULL },
	{ "Asia/Hong_Kong", H(8), RULE_NONE, "HKT", NULL, "Hong Kong Standard Time", NULL },
	{ "Asia/Singapore", H(8), RULE_NONE, "SGT", NULL, "Singapore Standard Time", NULL },
	{ "Asia/Kuala_Lumpur", H(8), RULE_NONE, "MYT", NULL, "Malaysia Time", NULL },
	{ "Asia/Manila", H(8), RULE_NONE, "PHT", NULL, "Philippine Standard Time", NULL },
	{ "Asia/Bangkok", H(7), RULE_NONE, "ICT", NULL, "Indochina Time", NULL },
	{ "Asia/Ho_Chi_Minh", H(7), RULE_NONE, "ICT", NULL, "Indochina Time", NULL },
	{ "Asia/Saigon", H(7), RULE_NONE, "ICT", NULL, "Indochina Time", NULL },
	{ "Asia/Jakarta", H(7), RULE_NONE, "WIB", NULL, "Western Indonesia Time", NULL },
	{ "Asia/Kolkata", H(5) + 1800, RULE_NONE, "IST", NULL, "India Standard Time", NULL },
	{ "Asia/Calcutta", H(5) + 1800, RULE_NONE, "IST", NULL, "India Standard Time", NULL },
	{ "Asia/Dhaka", H(6), RULE_NONE, NULL, NULL, "Bangladesh Standard Time", NULL },
	{ "Asia/Karachi", H(5), RULE_NONE, NULL, NULL, "Pakistan Standard Time", NULL },
	{ "Asia/Dubai", H(4), RULE_NONE, NULL, NULL, "Gulf Standard Time", NULL },
	{ "Asia/Riyadh", H(3), RULE_NONE, NULL, NULL, "Arabian Standard Time", NULL },
	{ "Europe/London", 0, RULE_EU, "GMT", "BST", "Greenwich Mean Time", "British Summer Time" },
	{ "Europe/Dublin", 0, RULE_EU, "GMT", "IST", "Greenwich Mean Time", "Irish Standard Time" },
	{ "Europe/Lisbon", 0, RULE_EU, "WET", "WEST", "Western European Standard Time", "Western European Summer Time" },
	{ "Atlantic/Reykjavik", 0, RULE_NONE, "GMT", NULL, "Greenwich Mean Time", NULL },
	CET("Europe/Paris"), CET("Europe/Berlin"), CET("Europe/Madrid"), CET("Europe/Rome"), CET("Europe/Amsterdam"),
	CET("Europe/Brussels"), CET("Europe/Vienna"), CET("Europe/Zurich"), CET("Europe/Stockholm"), CET("Europe/Oslo"),
	CET("Europe/Copenhagen"), CET("Europe/Prague"), CET("Europe/Warsaw"), CET("Europe/Budapest"),
	EET("Europe/Athens"), EET("Europe/Helsinki"), EET("Europe/Kiev"), EET("Europe/Bucharest"),
	{ "Europe/Istanbul", H(3), RULE_NONE, "EET", "EEST", NULL, NULL },
	{ "Europe/Moscow", H(3), RULE_NONE, "MSK", NULL, "Moscow Standard Time", NULL },
	{ "Africa/Lagos", H(1), RULE_NONE, NULL, NULL, "West Africa Standard Time", NULL },
	{ "Africa/Cairo", H(2), RULE_NONE, NULL, NULL, "Eastern European Standard Time", NULL },
	{ "Africa/Johannesburg", H(2), RULE_NONE, NULL, NULL, "South Africa Standard Time", NULL },
	{ "Africa/Nairobi", H(3), RULE_NONE, NULL, NULL, "East Africa Time", NULL },
	{ "America/New_York", -H(5), RULE_US, "EST", "EDT", "Eastern Standard Time", "Eastern Daylight Time" },
	{ "America/Toronto", -H(5), RULE_US, "EST", "EDT", "Eastern Standard Time", "Eastern Daylight Time" },
	{ "America/Chicago", -H(6), RULE_US, "CST", "CDT", "Central Standard Time", "Central Daylight Time" },
	{ "America/Mexico_City", -H(6), RULE_NONE, "CST", NULL, "Central Standard Time", NULL },
	{ "America/Denver", -H(7), RULE_US, "MST", "MDT", "Mountain Standard Time", "Mountain Daylight Time" },
	{ "America/Phoenix", -H(7), RULE_NONE, "MST", NULL, "Mountain Standard Time", NULL },
	{ "America/Los_Angeles", -H(8), RULE_US, "PST", "PDT", "Pacific Standard Time", "Pacific Daylight Time" },
	{ "America/Vancouver", -H(8), RULE_US, "PST", "PDT", "Pacific Standard Time", "Pacific Daylight Time" },
	{ "America/Anchorage", -H(9), RULE_US, "AKST", "AKDT", "Alaska Standard Time", "Alaska Daylight Time" },
	{ "America/Halifax", -H(4), RULE_US, "AST", "ADT", "Atlantic Standard Time", "Atlantic Daylight Time" },
	{ "America/Sao_Paulo", -H(3), RULE_NONE, NULL, NULL, "Brasilia Standard Time", NULL },
	{ "America/Argentina/Buenos_Aires", -H(3), RULE_NONE, NULL, NULL, "Argentina Standard Time", NULL },
	{ "America/Bogota", -H(5), RULE_NONE, NULL, NULL, "Colombia Standard Time", NULL },
	{ "America/Lima", -H(5), RULE_NONE, NULL, NULL, "Peru Standard Time", NULL },
	{ "Pacific/Honolulu", -H(10), RULE_NONE, "HST", NULL, "Hawaii-Aleutian Standard Time", NULL },
	{ "Australia/Sydney", H(10), RULE_AU, "EST", NULL, "Australian Eastern Standard Time", "Australian Eastern Daylight Time" },
	{ "Australia/Melbourne", H(10), RULE_AU, "EST", NULL, "Australian Eastern Standard Time", "Australian Eastern Daylight Time" },
	{ "Australia/Brisbane", H(10), RULE_NONE, "EST", NULL, "Australian Eastern Standard Time", NULL },
	{ "Australia/Adelaide", H(9) + 1800, RULE_AU, NULL, NULL, "Australian Central Standard Time", "Australian Central Daylight Time" },
	{ "Australia/Darwin", H(9) + 1800, RULE_NONE, NULL, NULL, "Australian Central Standard Time", NULL },
	{ "Australia/Perth", H(8), RULE_NONE, "WST", NULL, "Australian Western Standard Time", NULL },
	{ "Pacific/Guam", H(10), RULE_NONE, "ChST", NULL, "Chamorro Standard Time", NULL },
	{ "Pacific/Auckland", H(12), RULE_NZ, "NZST", "NZDT", "New Zealand Standard Time", "New Zealand Daylight Time" },
};
#undef CET
#undef EET
#undef H
#define NZONES ((int)(sizeof(ZONES) / sizeof(ZONES[0])))

/* +timeZoneWithAbbreviation: and +abbreviationDictionary */
static const char *const ABBREVIATIONS[][2] = {
	{ "GMT", "GMT" }, { "UTC", "UTC" }, { "KST", "Asia/Seoul" }, { "JST", "Asia/Tokyo" }, { "HKT", "Asia/Hong_Kong" },
	{ "SGT", "Asia/Singapore" }, { "IST", "Asia/Calcutta" }, { "CET", "Europe/Paris" }, { "CEST", "Europe/Paris" },
	{ "BST", "Europe/London" }, { "EET", "Europe/Istanbul" }, { "EST", "America/New_York" }, { "EDT", "America/New_York" },
	{ "CST", "America/Chicago" }, { "CDT", "America/Chicago" }, { "MST", "America/Denver" }, { "MDT", "America/Denver" },
	{ "PST", "America/Los_Angeles" }, { "PDT", "America/Los_Angeles" }, { "AKST", "America/Anchorage" },
	{ "HST", "Pacific/Honolulu" }, { "WET", "Europe/Lisbon" }, { "MSK", "Europe/Moscow" },
};
#define NABBR ((int)(sizeof(ABBREVIATIONS) / sizeof(ABBREVIATIONS[0])))

/* the state of an NSTimeZone: a fixed offset, a table zone, or the local zone (name NULL) */
typedef struct {
	char *name;
	int fixed;            /* off is the offset */
	int off;
	const zone_def *def;  /* a named zone */
} tz_state;

static void tz_free(void *p)
{
	tz_state *t = p;
	free(t->name);
	free(t);
}

static int local_offset(void)
{
	static int known, off;
	if (!known) {
		off = (sys_param(SCE_SYSTEM_PARAM_ID_TIME_ZONE, 0) + 60 * (sys_param(SCE_SYSTEM_PARAM_ID_DAYLIGHT_SAVINGS, 0) != 0)) * 60;
		known = 1;
	}
	return off;
}

/* the day number of the n-th (n > 0) or last (n = 0) Sunday of a month */
static int64_t sunday(int64_t y, int mo, int n)
{
	if (!n) {
		int last = days_in_month(y, mo);
		return day_number(y, mo, last) - (weekday_of(y, mo, last) - 1);
	}
	int first = weekday_of(y, mo, 1);
	return day_number(y, mo, 1 + (8 - first) % 7 + 7 * (n - 1));
}

/* is DST in force at t (seconds since 1970) under a rule (current rules only) */
static int dst_at(int rule, int std, int64_t t)
{
	int64_t y;
	int m, d;
	civil_from_days(floor_div(t + std, 86400), &y, &m, &d);
	switch (rule) {
	case RULE_US:   /* second Sunday of March 2:00 to first Sunday of November 2:00, local time */
		return t >= sunday(y, 3, 2) * 86400 + 7200 - std && t < sunday(y, 11, 1) * 86400 + 7200 - (std + 3600);
	case RULE_EU:   /* last Sunday of March to last Sunday of October, 1:00 UTC */
		return t >= sunday(y, 3, 0) * 86400 + 3600 && t < sunday(y, 10, 0) * 86400 + 3600;
	case RULE_AU:   /* first Sunday of October 2:00 to first Sunday of April 3:00 (2:00 standard) */
		return t < sunday(y, 4, 1) * 86400 + 7200 - std || t >= sunday(y, 10, 1) * 86400 + 7200 - std;
	case RULE_NZ:   /* last Sunday of September 2:00 to first Sunday of April 3:00 (2:00 standard) */
		return t < sunday(y, 4, 1) * 86400 + 7200 - std || t >= sunday(y, 9, 0) * 86400 + 7200 - std;
	default:
		return 0;
	}
}

/* seconds east of GMT of a zone at a moment (ms since 1970) */
static int zone_offset(const tz_state *tz, int64_t ms)
{
	if (tz->fixed)
		return tz->off;
	if (!tz->def)
		return local_offset();
	return tz->def->std + (dst_at(tz->def->rule, tz->def->std, floor_div(ms, 1000)) ? 3600 : 0);
}

static int named(const tz_state *tz) { return tz->name && !tz->fixed; }

/* GMT, GMT+0900 (malloc'ed) */
static char *fixed_name(int off)
{
	if (!off)
		return strdup("GMT");
	char buf[16];
	int a = off < 0 ? -off : off;
	snprintf(buf, sizeof(buf), "GMT%c%02d%02d", off < 0 ? '-' : '+', a / 3600, a % 3600 / 60);
	return strdup(buf);
}

/* GMT, GMT+9, GMT+5:30 */
static void offset_abbr(sbuf *b, int off)
{
	if (!off) {
		sb_puts(b, "GMT");
		return;
	}
	int a = off < 0 ? -off : off, h = a / 3600, mi = a % 3600 / 60;
	sb_printf(b, "GMT%c%d", off < 0 ? '-' : '+', h);
	if (mi)
		sb_printf(b, ":%02d", mi);
}

/* the smaller of the offsets on January 1 and July 1 of the (UTC) year of ms */
static int standard_offset(const tz_state *tz, int64_t ms)
{
	int64_t y;
	int m, d;
	civil_from_days(floor_div(ms, DAY_MS), &y, &m, &d);
	int a = zone_offset(tz, utc_ms(y, 1, 1, 0, 0, 0, 0)), b = zone_offset(tz, utc_ms(y, 7, 1, 0, 0, 0, 0));
	return a < b ? a : b;
}

static void tz_abbr(sbuf *b, const tz_state *tz, int64_t ms)
{
	int off = zone_offset(tz, ms);
	if (named(tz) && tz->def && tz->def->abbr_std) {
		const char *abbr = tz->def->abbr_dst && off > standard_offset(tz, ms) ? tz->def->abbr_dst : tz->def->abbr_std;
		sb_puts(b, abbr);
		return;
	}
	offset_abbr(b, off);
}

static void long_zone_name(sbuf *b, const tz_state *tz, int64_t ms)
{
	const zone_def *d = tz->def;
	const char *n = NULL;
	if (d)
		n = d->long_dst && zone_offset(tz, ms) > standard_offset(tz, ms) ? d->long_dst : d->long_std;
	sb_puts(b, n ? n : tz->name);
}

static const zone_def *find_zone(const char *name)
{
	for (int i = 0; i < NZONES; i++)
		if (!strcmp(ZONES[i].name, name))
			return &ZONES[i];
	return NULL;
}

/* zoneState: GMT / UTC, GMT+9 / GMT-09:30, a table zone; NULL otherwise (malloc'ed) */
static tz_state *zone_state(const char *name)
{
	if (!name)
		return NULL;
	tz_state *t = calloc(1, sizeof(*t));
	if (!strcmp(name, "GMT") || !strcmp(name, "UTC") || !strcmp(name, "Etc/GMT") || !strcmp(name, "Etc/UTC")) {
		t->name = strdup(name);
		t->fixed = 1;
		return t;
	}
	/* ^GMT([+-])(\d{1,2})(?::?(\d{2}))?$ */
	if (!strncmp(name, "GMT", 3) && (name[3] == '+' || name[3] == '-') && name[4] >= '0' && name[4] <= '9') {
		const char *p = name + 4;
		int h = *p++ - '0', mi = 0, ok = 1;
		if (*p >= '0' && *p <= '9')
			h = h * 10 + (*p++ - '0');
		if (*p) {
			if (*p == ':')
				p++;
			if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' && !p[2])
				mi = (p[0] - '0') * 10 + (p[1] - '0');
			else
				ok = 0;
		}
		if (ok) {
			t->fixed = 1;
			t->off = (name[3] == '-' ? -1 : 1) * (h * 3600 + mi * 60);
			t->name = fixed_name(t->off);
			return t;
		}
	}
	t->def = find_zone(name);
	if (t->def) {
		t->name = strdup(name);
		return t;
	}
	free(t);
	return NULL;
}

static tz_state *TZ(id o)
{
	static tz_state gmt = { "GMT", 1, 0, NULL };
	tz_state *t = o && objc_is_kind(o, CLS("NSTimeZone")) ? objc_state(o) : NULL;
	return t ? t : &gmt;
}

/* +1 */
static id new_zone(Class cls, tz_state *st)
{
	id z = objc_alloc(cls);
	objc_set_state(z, st, tz_free);
	return z;
}

static id system_tz, default_tz;

/* the Vita's zone: a table zone with the Vita's offset and DST state (the
 * system language's first), else the local zone */
static id system_zone(void)
{
	if (system_tz)
		return system_tz;
	int std = sys_param(SCE_SYSTEM_PARAM_ID_TIME_ZONE, 0) * 60;
	int dst = sys_param(SCE_SYSTEM_PARAM_ID_DAYLIGHT_SAVINGS, 0) != 0;
	int64_t t = (int64_t)floor(now() + REF);
	const zone_def *pick = NULL, *pref = system_lang()->zone ? find_zone(system_lang()->zone) : NULL;
	for (int i = -1; i < NZONES && !pick; i++) {
		const zone_def *z = i < 0 ? pref : &ZONES[i];
		if (z && z->std == std && dst_at(z->rule, z->std, t) == dst)
			pick = z;
	}
	tz_state *st = calloc(1, sizeof(*st));
	if (pick) {
		st->name = strdup(pick->name);
		st->def = pick;
	}
	system_tz = new_zone(CLS("NSTimeZone"), st);
	objc_make_immortal(system_tz);
	return system_tz;
}

static id default_zone(void) { return default_tz ? default_tz : system_zone(); }

static int same_zone(const tz_state *a, const tz_state *b)
{
	if (a->fixed != b->fixed || (a->fixed && a->off != b->off))
		return 0;
	return a->name && b->name ? !strcmp(a->name, b->name) : a->name == b->name;
}

/* ---- NSDate: seconds since 2001 -------------------------------------------------------- */

static double date_t(id o)
{
	double *t = o && objc_is_kind(o, CLS("NSDate")) ? objc_state(o) : NULL;
	return t ? *t : 0;
}

static void set_date(id o, double t)
{
	double *st = malloc(sizeof(double));
	*st = t;
	objc_set_state(o, st, free);
}

/* +1 */
static id date_new(Class cls, double t)
{
	id d = objc_alloc(cls);
	set_date(d, t);
	return d;
}

static id new_date(double t) { return objc_autorelease(date_new(CLS("NSDate"), t)); }

id date_m_date(id cls, SEL _cmd) { (void)_cmd; return objc_autorelease(date_new(cls, now())); }
id date_m_since_now(id cls, SEL _cmd, double d) { (void)_cmd; return objc_autorelease(date_new(cls, now() + d)); }
id date_m_since_ref(id cls, SEL _cmd, double d) { (void)_cmd; return objc_autorelease(date_new(cls, d)); }
id date_m_since_1970(id cls, SEL _cmd, double d) { (void)_cmd; return objc_autorelease(date_new(cls, d - REF)); }
id date_m_since_date(id cls, SEL _cmd, double d, id o) { (void)_cmd; return objc_autorelease(date_new(cls, date_t(o) + d)); }

static id const_date(id *slot, double t)
{
	if (!*slot) {
		*slot = date_new(CLS("NSDate"), t);
		objc_make_immortal(*slot);
	}
	return *slot;
}

id date_m_distant_future(id cls, SEL _cmd) { static id d; (void)cls; (void)_cmd; return const_date(&d, DISTANT_FUTURE); }
id date_m_distant_past(id cls, SEL _cmd) { static id d; (void)cls; (void)_cmd; return const_date(&d, DISTANT_PAST); }
double date_m_class_now(id cls, SEL _cmd) { (void)cls; (void)_cmd; return now(); }

id date_m_init(id self, SEL _cmd) { (void)_cmd; set_date(self, now()); return self; }
id date_m_init_since_now(id self, SEL _cmd, double d) { (void)_cmd; set_date(self, now() + d); return self; }
id date_m_init_since_ref(id self, SEL _cmd, double d) { (void)_cmd; set_date(self, d); return self; }
id date_m_init_since_1970(id self, SEL _cmd, double d) { (void)_cmd; set_date(self, d - REF); return self; }
id date_m_init_since_date(id self, SEL _cmd, double d, id o) { (void)_cmd; set_date(self, date_t(o) + d); return self; }

double date_m_ref(id self, SEL _cmd) { (void)_cmd; return date_t(self); }
double date_m_1970(id self, SEL _cmd) { (void)_cmd; return date_t(self) + REF; }
double date_m_now(id self, SEL _cmd) { (void)_cmd; return date_t(self) - now(); }
double date_m_since(id self, SEL _cmd, id o) { (void)_cmd; return date_t(self) - date_t(o); }
id date_m_adding(id self, SEL _cmd, double d) { (void)_cmd; return new_date(date_t(self) + d); }
id date_m_earlier(id self, SEL _cmd, id o) { (void)_cmd; return o && date_t(o) < date_t(self) ? o : self; }
id date_m_later(id self, SEL _cmd, id o) { (void)_cmd; return o && date_t(o) > date_t(self) ? o : self; }

int date_m_compare(id self, SEL _cmd, id o)
{
	(void)_cmd;
	double a = date_t(self), b = date_t(o);
	return a < b ? -1 : a > b ? 1 : 0;
}

signed char date_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return self == o || (o && objc_is_kind(o, CLS("NSDate")) && date_t(o) == date_t(self));
}

/* CFDate: the integral seconds as a float, saturated to 32 bits */
unsigned int date_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	float f = (float)floor(date_t(self));
	return f > 0 ? (f >= 4294967296.0f ? 0xffffffffu : (uint32_t)f) : 0;
}

/* UTC, whole seconds, the proleptic Gregorian calendar with the era year
 * ([NSDate distantPast] is 1 BC: "0001-12-30 00:00:00 +0000") */
id date_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	fields f;
	split_ms((int64_t)floor(date_t(self) + REF) * 1000, &f);
	char buf[64];
	snprintf(buf, sizeof(buf), "%04lld-%02d-%02d %02d:%02d:%02d +0000", (long long)(f.year > 0 ? f.year : 1 - f.year),
	         f.month, f.day, f.hour, f.minute, f.second);
	return nsstr(buf);
}

id date_m_description_locale(id self, SEL _cmd, id locale) { (void)locale; return date_m_description(self, _cmd); }

/* ---- fields of a moment in a zone -------------------------------------------------------- */

static void fields_at(double t, const tz_state *tz, fields *f)
{
	int64_t ms = (int64_t)floor((t + REF) * 1000);
	int off = zone_offset(tz, ms);
	split_ms(ms + (int64_t)off * 1000, f);
	f->off = off;
}

/* wall clock in a zone -> seconds since 2001 */
static double time_from(int64_t year, int month, int day, int hour, int minute, int second, int msec, const tz_state *tz)
{
	int64_t wall = utc_ms(year, month, day, hour, minute, second, msec);
	int64_t ms = wall - (int64_t)zone_offset(tz, wall) * 1000;
	ms = wall - (int64_t)zone_offset(tz, ms) * 1000;
	return (double)ms / 1000 - REF;
}

static double time_from_ms(int64_t wall, const tz_state *tz)
{
	fields g;
	split_ms(wall, &g);
	return time_from(g.year, g.month, g.day, g.hour, g.minute, g.second, 0, tz);
}

/* ---- NSTimeZone ---------------------------------------------------------------------------- */

static const char *tz_name(const tz_state *tz) { return tz->name ? tz->name : "Local"; }
static int64_t now_ms(void) { return (int64_t)floor((now() + REF) * 1000); }
static int64_t date_ms(id d) { return (int64_t)floor((date_t(d) + REF) * 1000); }

static id zone_or_nil(Class cls, tz_state *st) { return st ? objc_autorelease(new_zone(cls, st)) : 0; }

id date_m_tz_system(id cls, SEL _cmd) { (void)cls; (void)_cmd; return system_zone(); }
id date_m_tz_default(id cls, SEL _cmd) { (void)cls; (void)_cmd; return default_zone(); }

void date_m_tz_set_default(id cls, SEL _cmd, id tz)
{
	(void)cls;
	(void)_cmd;
	id old = default_tz;
	default_tz = objc_retain(tz);
	objc_release(old);
}

void date_m_nop(id self, SEL _cmd) { (void)self; (void)_cmd; }

id date_m_tz_with_name(id cls, SEL _cmd, id n) { (void)_cmd; return zone_or_nil(cls, zone_state(n ? nsstr_utf8(n) : "")); }
id date_m_tz_with_name_data(id cls, SEL _cmd, id n, id data) { (void)data; return date_m_tz_with_name(cls, _cmd, n); }

id date_m_tz_with_abbreviation(id cls, SEL _cmd, id a)
{
	(void)_cmd;
	const char *s = a ? nsstr_utf8(a) : NULL;
	char up[16];
	if (!s || strlen(s) >= sizeof(up))
		return 0;
	size_t n = strlen(s);
	for (size_t i = 0; i <= n; i++)
		up[i] = (char)(s[i] >= 'a' && s[i] <= 'z' ? s[i] - 32 : s[i]);
	for (int i = 0; i < NABBR; i++)
		if (!strcmp(ABBREVIATIONS[i][0], up))
			return zone_or_nil(cls, zone_state(ABBREVIATIONS[i][1]));
	return 0;
}

id date_m_tz_for_seconds(id cls, SEL _cmd, int s)
{
	(void)_cmd;
	tz_state *st = calloc(1, sizeof(*st));
	st->fixed = 1;
	st->off = s;
	st->name = fixed_name(s);
	return objc_autorelease(new_zone(cls, st));
}

static int cmp_names(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

/* an autoreleased NSArray of C strings */
static id array_of(const char *const *list, int n)
{
	id a = MSG(CLS("NSMutableArray"), S("array"));
	for (int i = 0; i < n; i++)
		MSG(a, S("addObject:"), nsstr(list[i]));
	return MSG(CLS("NSArray"), S("arrayWithArray:"), a);
}

id date_m_tz_known_names(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	const char *names[NZONES + 1];
	names[0] = "GMT";
	for (int i = 0; i < NZONES; i++)
		names[i + 1] = ZONES[i].name;
	qsort(names, NZONES + 1, sizeof(names[0]), cmp_names);
	return array_of(names, NZONES + 1);
}

id date_m_tz_abbreviations(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	id d = MSG(CLS("NSMutableDictionary"), S("dictionary"));
	for (int i = 0; i < NABBR; i++)
		MSG(d, S("setObject:forKey:"), nsstr(ABBREVIATIONS[i][1]), nsstr(ABBREVIATIONS[i][0]));
	return MSG(CLS("NSDictionary"), S("dictionaryWithDictionary:"), d);
}

id date_m_tz_init_name(id self, SEL _cmd, id n)
{
	(void)_cmd;
	tz_state *st = zone_state(n ? nsstr_utf8(n) : "");
	if (!st) {
		objc_release(self);
		return 0;
	}
	objc_set_state(self, st, tz_free);
	return self;
}

id date_m_tz_name(id self, SEL _cmd) { (void)_cmd; return nsstr(tz_name(TZ(self))); }

id date_m_tz_abbreviation(id self, SEL _cmd)
{
	(void)_cmd;
	sbuf b = { 0 };
	tz_abbr(&b, TZ(self), now_ms());
	return sb_string(&b);
}

id date_m_tz_abbreviation_for(id self, SEL _cmd, id d)
{
	(void)_cmd;
	sbuf b = { 0 };
	tz_abbr(&b, TZ(self), date_ms(d));
	return sb_string(&b);
}

int date_m_tz_seconds(id self, SEL _cmd) { (void)_cmd; return zone_offset(TZ(self), now_ms()); }
int date_m_tz_seconds_for(id self, SEL _cmd, id d) { (void)_cmd; return zone_offset(TZ(self), date_ms(d)); }

signed char date_m_tz_is_dst(id self, SEL _cmd)
{
	(void)_cmd;
	tz_state *tz = TZ(self);
	int64_t t = now_ms();
	return zone_offset(tz, t) > standard_offset(tz, t);
}

id date_m_tz_description(id self, SEL _cmd)
{
	(void)_cmd;
	tz_state *tz = TZ(self);
	int64_t t = now_ms();
	sbuf b = { 0 };
	sb_printf(&b, "%s (", tz_name(tz));
	tz_abbr(&b, tz, t);
	sb_printf(&b, ") offset %d", zone_offset(tz, t));
	return sb_string(&b);
}

signed char date_m_tz_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (self == o)
		return 1;
	tz_state *b = o && objc_is_kind(o, CLS("NSTimeZone")) ? objc_state(o) : NULL;
	return b && same_zone(TZ(self), b);
}

id date_m_retain_copy(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_retain(self); }

/* ---- locales ---------------------------------------------------------------------------- */

static const char *const COUNTRY[][2] = {
	{ "de", "DE" }, { "en", "US" }, { "es", "ES" }, { "fr", "FR" }, { "id", "ID" }, { "it", "IT" }, { "ja", "JP" },
	{ "ko", "KR" }, { "pt", "BR" }, { "ru", "RU" }, { "th", "TH" }, { "vi", "VN" }, { "zh", "CN" },
};
static const char *const CURRENCY[][2] = {
	{ "AT", "EUR" }, { "AU", "AUD" }, { "BE", "EUR" }, { "BR", "BRL" }, { "CA", "CAD" }, { "CH", "CHF" }, { "CN", "CNY" },
	{ "DE", "EUR" }, { "ES", "EUR" }, { "FI", "EUR" }, { "FR", "EUR" }, { "GB", "GBP" }, { "GR", "EUR" }, { "HK", "HKD" },
	{ "ID", "IDR" }, { "IE", "EUR" }, { "IN", "INR" }, { "IT", "EUR" }, { "JP", "JPY" }, { "KR", "KRW" }, { "NL", "EUR" },
	{ "PT", "EUR" }, { "RU", "RUB" }, { "SG", "SGD" }, { "TH", "THB" }, { "TW", "TWD" }, { "US", "USD" }, { "VN", "VND" },
};
#define NCOUNTRY ((int)(sizeof(COUNTRY) / sizeof(COUNTRY[0])))
#define NCURRENCY ((int)(sizeof(CURRENCY) / sizeof(CURRENCY[0])))

static int is_alpha(int c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

/* the region of a locale identifier: ^[a-z]{2,3}(?:_[A-Za-z]{4})?_([A-Z]{2}) (into out[3]) */
static int region_of(const char *id_, char *out)
{
	const char *p = id_;
	int n = 0;
	while (p[n] >= 'a' && p[n] <= 'z')
		n++;
	if (n < 2 || n > 3 || p[n] != '_')
		return 0;
	p += n + 1;
	int k = 0;
	while (k < 4 && is_alpha((unsigned char)p[k]))
		k++;
	if (k == 4 && p[4] == '_')
		p += 5;
	if (p[0] >= 'A' && p[0] <= 'Z' && p[1] >= 'A' && p[1] <= 'Z') {
		out[0] = p[0];
		out[1] = p[1];
		out[2] = 0;
		return 1;
	}
	return 0;
}

static const char *currency_of(const char *id_)
{
	char r[3];
	if (region_of(id_, r))
		for (int i = 0; i < NCURRENCY; i++)
			if (!strcmp(CURRENCY[i][0], r))
				return CURRENCY[i][1];
	return "USD";
}

/* the language of an identifier or tag (into out[8]): "ko" of "ko_KR" */
static void lang_of(const char *id_, char *out)
{
	size_t n = strcspn(id_, "_-@");
	if (n > 7)
		n = 7;
	for (size_t i = 0; i < n; i++)
		out[i] = (char)(id_[i] >= 'A' && id_[i] <= 'Z' ? id_[i] + 32 : id_[i]);
	out[n] = 0;
}

/* Traditional Chinese: a Hant script or a TW / HK / MO region */
static int is_hant(const char *id_)
{
	for (const char *p = id_; (p = strpbrk(p, "_-")) != NULL;) {
		p++;
		size_t n = strcspn(p, "_-@");
		if ((n == 4 && !strncasecmp(p, "hant", 4)) ||
		    (n == 2 && (!strncasecmp(p, "tw", 2) || !strncasecmp(p, "hk", 2) || !strncasecmp(p, "mo", 2))))
			return 1;
	}
	return 0;
}

static int is_lang(const char *id_, const char *const *langs)
{
	char l[8];
	lang_of(id_, l);
	for (; *langs; langs++)
		if (!strcmp(l, *langs))
			return 1;
	return 0;
}

/* Intl.NumberFormat's separators of 12345.5 */
static const char *decimal_separator(const char *id_)
{
	static const char *const COMMA[] = { "de", "fr", "es", "it", "pt", "ru", "nl", "fi", "sv", "da", "nb", "pl", "tr", "id", "vi", NULL };
	return is_lang(id_, COMMA) ? "," : ".";
}

static const char *grouping_separator(const char *id_)
{
	static const char *const DOT[] = { "de", "es", "it", "nl", "da", "tr", "id", "vi", NULL };
	static const char *const NBSP[] = { "ru", "fi", "sv", "nb", "pl", NULL };
	if (!strncmp(id_, "pt_PT", 5))
		return "\xc2\xa0";
	if (is_lang(id_, DOT) || !strncmp(id_, "pt", 2))
		return ".";
	if (!strncmp(id_, "fr", 2))
		return "\xe2\x80\xaf";   /* U+202F */
	return is_lang(id_, NBSP) ? "\xc2\xa0" : ",";
}

static const char *currency_symbol(const char *id_)
{
	static const char *const SYMBOLS[][2] = {
		{ "USD", "$" }, { "KRW", "\xe2\x82\xa9" }, { "GBP", "\xc2\xa3" }, { "EUR", "\xe2\x82\xac" }, { "CNY", "\xc2\xa5" },
		{ "INR", "\xe2\x82\xb9" }, { "RUB", "\xe2\x82\xbd" }, { "BRL", "R$" }, { "HKD", "HK$" }, { "TWD", "$" },
		{ "CAD", "$" }, { "AUD", "$" }, { "SGD", "$" },
	};
	const char *code = currency_of(id_);
	if (!strcmp(code, "JPY"))
		return !strncmp(id_, "ja", 2) ? "\xef\xbf\xa5" : "\xc2\xa5";   /* ja: the full-width yen sign */
	for (size_t i = 0; i < sizeof(SYMBOLS) / sizeof(SYMBOLS[0]); i++)
		if (!strcmp(SYMBOLS[i][0], code))
			return SYMBOLS[i][1];
	return code;
}

/* ---- NSLocale: {id} --------------------------------------------------------------------- */

static id current_locale(void)
{
	static id loc;
	if (!loc) {
		loc = objc_alloc(CLS("NSLocale"));
		objc_set_state(loc, strdup(current_id()), free);
		objc_make_immortal(loc);
	}
	return loc;
}

static const char *loc_id(id o)
{
	const char *s = o && objc_is_kind(o, CLS("NSLocale")) ? objc_state(o) : NULL;
	return s ? s : current_id();
}

/* +1 */
static id locale_new(Class cls, const char *id_)
{
	id l = objc_alloc(cls);
	objc_set_state(l, strdup(id_), free);
	return l;
}

static id cal_new(Class cls, const char *ident);

id date_m_loc_current(id cls, SEL _cmd) { (void)cls; (void)_cmd; return current_locale(); }
id date_m_loc_system(id cls, SEL _cmd) { (void)_cmd; return objc_autorelease(locale_new(cls, "")); }

id date_m_loc_with_id(id cls, SEL _cmd, id s)
{
	(void)_cmd;
	const char *v = s ? nsstr_utf8(s) : NULL;
	return objc_autorelease(locale_new(cls, v ? v : ""));
}

id date_m_loc_preferred(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	const char *l = system_lang()->ios;
	return array_of(&l, 1);
}

id date_m_loc_available(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	static const char *const L[] = { "en_US", "en_GB", "ko_KR", "ja_JP", "zh_CN", "zh_TW", "fr_FR", "de_DE", "es_ES", "it_IT", "pt_BR", "ru_RU" };
	return array_of(L, (int)(sizeof(L) / sizeof(L[0])));
}

id date_m_loc_countries(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	const char *l[NCURRENCY];
	for (int i = 0; i < NCURRENCY; i++)
		l[i] = CURRENCY[i][0];
	return array_of(l, NCURRENCY);
}

id date_m_loc_languages(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	const char *l[NCOUNTRY];
	for (int i = 0; i < NCOUNTRY; i++)
		l[i] = COUNTRY[i][0];
	return array_of(l, NCOUNTRY);
}

id date_m_loc_currencies(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	const char *l[NCURRENCY];
	int n = 0;
	for (int i = 0; i < NCURRENCY; i++) {
		int seen = 0;
		for (int k = 0; k < n; k++)
			seen |= !strcmp(l[k], CURRENCY[i][1]);
		if (!seen)
			l[n++] = CURRENCY[i][1];
	}
	qsort(l, (size_t)n, sizeof(l[0]), cmp_names);
	return array_of(l, n);
}

/* ko-kr -> ko_KR, zh-hant-tw -> zh_Hant_TW (malloc'ed) */
static char *canonical_id(const char *s)
{
	char *out = strdup(s);
	for (char *p = out; *p; p++)
		if (*p == '-')
			*p = '_';
	size_t first = strcspn(out, "_");
	if (!first) {
		out[0] = 0;
		return out;
	}
	for (size_t i = 0; i < first; i++)
		if (out[i] >= 'A' && out[i] <= 'Z')
			out[i] += 32;
	for (char *p = out + first; *p == '_';) {
		p++;
		size_t n = strcspn(p, "_");
		for (size_t i = 0; i < n; i++) {
			int up = n != 4 || i == 0;
			if (up && p[i] >= 'a' && p[i] <= 'z')
				p[i] -= 32;
			else if (!up && p[i] >= 'A' && p[i] <= 'Z')
				p[i] += 32;
		}
		p += n;
	}
	return out;
}

/* the iOS 7 preferred-language identifier of a tag ('ko-KR' -> 'ko'; zh -> zh-Hans / zh-Hant) */
static char *ios_language(const char *tag)
{
	char l[8];
	lang_of(tag, l);
	if (!l[0])
		return strdup("");
	if (!strcmp(l, "zh"))
		return strdup(is_hant(tag) ? "zh-Hant" : "zh-Hans");
	char r[3] = { 0 };
	for (const char *p = tag; (p = strpbrk(p, "_-")) != NULL;) {
		p++;
		size_t n = strcspn(p, "_-@");
		if (n == 2 && !r[0] && is_alpha((unsigned char)p[0]) && is_alpha((unsigned char)p[1])) {
			r[0] = (char)(p[0] & ~0x20);
			r[1] = (char)(p[1] & ~0x20);
		}
	}
	if (!strcmp(l, "en") && !strcmp(r, "GB"))
		return strdup("en-GB");
	if (!strcmp(l, "pt") && !strcmp(r, "PT"))
		return strdup("pt-PT");
	return strdup(l);
}

id date_m_loc_canonical(id cls, SEL _cmd, id s)
{
	(void)cls;
	(void)_cmd;
	const char *v = s ? nsstr_utf8(s) : NULL;
	char *c = canonical_id(v ? v : "");
	id r = nsstr(c);
	free(c);
	return r;
}

id date_m_loc_canonical_language(id cls, SEL _cmd, id s)
{
	(void)cls;
	(void)_cmd;
	const char *v = s ? nsstr_utf8(s) : NULL;
	char *c = ios_language(v ? v : "");
	id r = nsstr(c);
	free(c);
	return r;
}

id date_m_loc_components(id cls, SEL _cmd, id s)
{
	(void)cls;
	(void)_cmd;
	const char *v = s ? nsstr_utf8(s) : NULL;
	char *c = canonical_id(v ? v : "");
	id d = MSG(CLS("NSMutableDictionary"), S("dictionary"));
	char *part = c;
	for (int k = 0; part; k++) {
		char *e = strchr(part, '_');
		if (e)
			*e = 0;
		const char *key = !k ? "kCFLocaleLanguageCodeKey" : strlen(part) == 4 ? "kCFLocaleScriptCodeKey" : "kCFLocaleCountryCodeKey";
		MSG(d, S("setObject:forKey:"), nsstr(part), nsstr_const(key));
		part = e ? e + 1 : NULL;
	}
	free(c);
	return MSG(CLS("NSDictionary"), S("dictionaryWithDictionary:"), d);
}

id date_m_loc_from_components(id cls, SEL _cmd, id d)
{
	(void)cls;
	(void)_cmd;
	static const char *const KEYS[] = { "kCFLocaleLanguageCodeKey", "kCFLocaleScriptCodeKey", "kCFLocaleCountryCodeKey" };
	sbuf b = { 0 };
	int any = 0;
	for (int i = 0; i < 3; i++) {
		const char *v = d ? nsstr_utf8(MSG(d, S("objectForKey:"), nsstr_const(KEYS[i]))) : NULL;
		if (!v || !v[0])
			continue;
		if (any)
			sb_puts(&b, "_");
		sb_puts(&b, v);
		any = 1;
	}
	return sb_string(&b);
}

id date_m_loc_init(id self, SEL _cmd, id s)
{
	(void)_cmd;
	const char *v = s ? nsstr_utf8(s) : NULL;
	objc_set_state(self, strdup(v ? v : ""), free);
	return self;
}

id date_m_loc_identifier(id self, SEL _cmd) { (void)_cmd; return nsstr(loc_id(self)); }

id date_m_loc_object_for_key(id self, SEL _cmd, id k)
{
	(void)_cmd;
	const char *key = k ? nsstr_utf8(k) : NULL, *id_ = loc_id(self);
	if (!key)
		return 0;
	char buf[16];
	if (!strcmp(key, "kCFLocaleIdentifierKey"))
		return nsstr(id_);
	if (!strcmp(key, "kCFLocaleLanguageCodeKey")) {
		size_t n = strcspn(id_, "_");
		snprintf(buf, sizeof(buf), "%.*s", (int)(n < 15 ? n : 15), id_);
		return nsstr(buf);
	}
	if (!strcmp(key, "kCFLocaleCountryCodeKey"))
		return region_of(id_, buf) ? nsstr(buf) : 0;
	if (!strcmp(key, "kCFLocaleScriptCodeKey")) {   /* ^[a-z]+_([A-Z][a-z]{3}) */
		const char *p = id_;
		while (*p >= 'a' && *p <= 'z')
			p++;
		if (p > id_ && *p == '_' && p[1] >= 'A' && p[1] <= 'Z' && p[2] >= 'a' && p[2] <= 'z' && p[3] >= 'a' && p[3] <= 'z' &&
		    p[4] >= 'a' && p[4] <= 'z') {
			snprintf(buf, sizeof(buf), "%.4s", p + 1);
			return nsstr(buf);
		}
		return 0;
	}
	if (!strcmp(key, "kCFLocaleCurrencyCodeKey"))
		return nsstr(currency_of(id_));
	if (!strcmp(key, "kCFLocaleCurrencySymbolKey"))
		return nsstr(currency_symbol(id_));
	if (!strcmp(key, "kCFLocaleDecimalSeparatorKey"))
		return nsstr(decimal_separator(id_));
	if (!strcmp(key, "kCFLocaleGroupingSeparatorKey"))
		return nsstr(grouping_separator(id_));
	int us = region_of(id_, buf) && !strcmp(buf, "US");
	if (!strcmp(key, "kCFLocaleUsesMetricSystemKey"))
		return MSG(CLS("NSNumber"), S("numberWithBool:"), (uint32_t)!us);
	if (!strcmp(key, "kCFLocaleMeasurementSystemKey"))
		return nsstr(us ? "U.S." : "Metric");
	if (!strcmp(key, "kCFLocaleCalendarKey"))
		return objc_autorelease(cal_new(CLS("NSCalendar"), "gregorian"));
	if (!strcmp(key, "kCFLocaleCalendarIdentifierKey"))
		return nsstr("gregorian");
	return 0;   /* kCFLocaleVariantCodeKey and unknown keys */
}

/* English display names */
static const char *const LANGUAGE_NAMES[][2] = {
	{ "ko", "Korean" }, { "ja", "Japanese" }, { "en", "English" }, { "zh", "Chinese" }, { "fr", "French" },
	{ "de", "German" }, { "es", "Spanish" }, { "it", "Italian" }, { "pt", "Portuguese" }, { "ru", "Russian" },
	{ "nl", "Dutch" }, { "fi", "Finnish" }, { "sv", "Swedish" }, { "da", "Danish" }, { "nb", "Norwegian Bokm\xc3\xa5l" },
	{ "pl", "Polish" }, { "tr", "Turkish" }, { "th", "Thai" }, { "vi", "Vietnamese" }, { "id", "Indonesian" },
};
static const char *const REGION_NAMES[][2] = {
	{ "KR", "South Korea" }, { "JP", "Japan" }, { "US", "United States" }, { "GB", "United Kingdom" }, { "CN", "China" },
	{ "TW", "Taiwan" }, { "HK", "Hong Kong SAR China" }, { "FR", "France" }, { "DE", "Germany" }, { "ES", "Spain" },
	{ "IT", "Italy" }, { "BR", "Brazil" }, { "PT", "Portugal" }, { "RU", "Russia" }, { "NL", "Netherlands" },
	{ "FI", "Finland" }, { "SE", "Sweden" }, { "DK", "Denmark" }, { "NO", "Norway" }, { "PL", "Poland" },
	{ "TR", "Turkey" }, { "CA", "Canada" }, { "AU", "Australia" }, { "SG", "Singapore" }, { "TH", "Thailand" },
	{ "VN", "Vietnam" }, { "ID", "Indonesia" }, { "IN", "India" },
};
static const char *const CURRENCY_NAMES[][2] = {
	{ "KRW", "South Korean Won" }, { "JPY", "Japanese Yen" }, { "USD", "US Dollar" }, { "EUR", "Euro" },
	{ "GBP", "British Pound" }, { "CNY", "Chinese Yuan" }, { "TWD", "New Taiwan Dollar" },
};

static const char *lookup2(const char *const (*table)[2], size_t n, const char *key)
{
	for (size_t i = 0; i < n; i++)
		if (!strcmp(table[i][0], key))
			return table[i][1];
	return NULL;
}

#define LOOKUP(table, key) lookup2(table, sizeof(table) / sizeof(table[0]), key)

id date_m_loc_display_name(id self, SEL _cmd, id k, id v)
{
	(void)self;
	(void)_cmd;
	const char *key = k ? nsstr_utf8(k) : NULL;
	const char *value = v ? nsstr_utf8(MSG(v, S("description"))) : NULL;
	if (!key || !value)
		return 0;
	if (!strcmp(key, "kCFLocaleIdentifierKey") || !strcmp(key, "kCFLocaleLanguageCodeKey")) {
		char l[8], r[3];
		lang_of(value, l);
		const char *ln = LOOKUP(LANGUAGE_NAMES, l);
		if (!ln)
			return 0;
		const char *rn = region_of(value, r) ? LOOKUP(REGION_NAMES, r) : NULL;
		sbuf b = { 0 };
		sb_puts(&b, ln);
		if (rn)
			sb_printf(&b, " (%s)", rn);
		return sb_string(&b);
	}
	const char *n = NULL;
	if (!strcmp(key, "kCFLocaleCountryCodeKey"))
		n = LOOKUP(REGION_NAMES, value);
	else if (!strcmp(key, "kCFLocaleCurrencyCodeKey"))
		n = LOOKUP(CURRENCY_NAMES, value);
	return n ? nsstr(n) : 0;
}

id date_m_loc_description(id self, SEL _cmd)
{
	(void)_cmd;
	char buf[96];
	snprintf(buf, sizeof(buf), "<__NSCFLocale: 0x%x> %s", (unsigned)self, loc_id(self));
	return nsstr(buf);
}

signed char date_m_loc_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	return self == o || (o && objc_is_kind(o, CLS("NSLocale")) && !strcmp(loc_id(o), loc_id(self)));
}

/* ---- NSCalendar: {id, tz, locale, fw, minDays} ---------------------------------------------- */

typedef struct {
	char ident[24];
	id tz, locale;
	int fw, min_days;
} cal_state;

static const char *const KNOWN_CALENDARS[] = { "gregorian", "buddhist", "chinese", "hebrew", "islamic", "islamic-civil",
	"japanese", "republic-of-china", "persian", "indian", "iso8601" };

static int known_calendar(const char *s)
{
	for (size_t i = 0; s && i < sizeof(KNOWN_CALENDARS) / sizeof(KNOWN_CALENDARS[0]); i++)
		if (!strcmp(KNOWN_CALENDARS[i], s))
			return 1;
	return 0;
}

static cal_state *cal_init_state(const char *ident)
{
	cal_state *c = calloc(1, sizeof(*c));
	snprintf(c->ident, sizeof(c->ident), "%s", ident);
	int iso = !strcmp(ident, "iso8601");
	c->fw = iso ? 2 : 1;
	c->min_days = iso ? 4 : 1;
	return c;
}

/* +1 */
static id cal_new(Class cls, const char *ident)
{
	id c = objc_alloc(cls);
	objc_set_state(c, cal_init_state(ident), free);
	return c;
}

static cal_state *CAL(id o)
{
	cal_state *c = objc_state(o);
	if (!c) {
		c = cal_init_state("gregorian");
		objc_set_state(o, c, free);
	}
	return c;
}

static tz_state *cal_zone(const cal_state *c) { return TZ(c->tz ? c->tz : default_zone()); }

/* ---- NSDateComponents: 14 fields, calendar and time zone ------------------------------------ */

typedef struct {
	int v[NFIELDS];
	id calendar, time_zone;
} comps_state;

static void comps_clear(int *v)
{
	for (int k = 0; k < NFIELDS; k++)
		v[k] = UNDEF;
}

/* the state of an NSDateComponents (made when missing), NULL for anything else */
static comps_state *COMPS(id o)
{
	if (!o || !objc_is_kind(o, CLS("NSDateComponents")))
		return NULL;
	comps_state *s = objc_state(o);
	if (!s) {
		s = calloc(1, sizeof(*s));
		comps_clear(s->v);
		objc_set_state(o, s, free);
	}
	return s;
}

/* +1 */
static id comps_new(const int *v, id calendar, id tz)
{
	id o = objc_alloc(CLS("NSDateComponents"));
	comps_state *s = calloc(1, sizeof(*s));
	memcpy(s->v, v, sizeof(s->v));
	s->calendar = objc_retain(calendar);
	s->time_zone = objc_retain(tz);
	objc_set_state(o, s, free);
	return o;
}

static void comps_of(const fields *f, unsigned units, const cal_state *c, int *out)
{
	comps_clear(out);
	if (units & U_ERA)
		out[F_ERA] = f->year > 0 ? 1 : 0;
	if (units & U_YEAR)
		out[F_YEAR] = (int)(f->year > 0 ? f->year : 1 - f->year);
	if (units & U_MONTH)
		out[F_MONTH] = f->month;
	if (units & U_DAY)
		out[F_DAY] = f->day;
	if (units & U_HOUR)
		out[F_HOUR] = f->hour;
	if (units & U_MINUTE)
		out[F_MINUTE] = f->minute;
	if (units & U_SECOND)
		out[F_SECOND] = f->second;
	if (units & U_WEEKDAY)
		out[F_WEEKDAY] = f->weekday;
	if (units & U_WEEKDAY_ORDINAL)
		out[F_WEEKDAY_ORDINAL] = (f->day - 1) / 7 + 1;
	if (units & U_QUARTER)
		out[F_QUARTER] = (f->month - 1) / 3 + 1;
	if (units & (U_WEEK | U_WEEK_OF_YEAR | U_YEAR_FOR_WEEK)) {
		int w;
		int64_t wy;
		week_of_year(f->year, f->doy, c->fw, c->min_days, &w, &wy);
		if (units & U_WEEK)
			out[F_WEEK] = w;
		if (units & U_WEEK_OF_YEAR)
			out[F_WEEK_OF_YEAR] = w;
		if (units & U_YEAR_FOR_WEEK)
			out[F_YEAR_FOR_WEEK] = (int)wy;
	}
	if (units & U_WEEK_OF_MONTH)
		out[F_WEEK_OF_MONTH] = week_of_month(f->year, f->month, f->day, c->fw, c->min_days);
}

static int def_(int v, int d) { return v == UNDEF ? d : v; }

/* components -> seconds since 2001 (unset fields take the start of their unit;
 * overflowing fields such as month 13 or day 0 carry, as in ICU) */
static double time_of_comps(const int *cs, id cs_tz, const cal_state *c)
{
	const tz_state *tz = cs_tz ? TZ(cs_tz) : cal_zone(c);
	int64_t year = def_(cs[F_YEAR], cs[F_YEAR_FOR_WEEK] != UNDEF ? cs[F_YEAR_FOR_WEEK] : 1);
	if (cs[F_ERA] == 0)
		year = 1 - year;
	int64_t wall = utc_ms(year, def_(cs[F_MONTH], 1), def_(cs[F_DAY], 1), def_(cs[F_HOUR], 0), def_(cs[F_MINUTE], 0),
	                      def_(cs[F_SECOND], 0), 0);
	if (cs[F_WEEKDAY] != UNDEF && cs[F_DAY] == UNDEF) {
		fields w;
		split_ms(wall, &w);
		int64_t tod = wall - floor_div(wall, DAY_MS) * DAY_MS;
		if (cs[F_WEEKDAY_ORDINAL] != UNDEF) {
			int first = weekday_of(year, def_(cs[F_MONTH], 1), 1);
			int64_t day = 1 + ((cs[F_WEEKDAY] - first + 7) % 7) + 7 * ((int64_t)cs[F_WEEKDAY_ORDINAL] - 1);
			wall = day_number(w.year, w.month, day) * DAY_MS + tod;   /* setUTCDate */
		} else if (cs[F_WEEK_OF_YEAR] != UNDEF || cs[F_WEEK] != UNDEF) {
			int64_t wk = def_(cs[F_WEEK_OF_YEAR], cs[F_WEEK]);
			int rel = (weekday_of(year, 1, 1) - c->fw + 7) % 7;
			int64_t start = (7 - rel >= c->min_days ? 1 - rel : 8 - rel) + 7 * (wk - 1);
			wall = day_number(w.year, 1, start + ((cs[F_WEEKDAY] - c->fw + 7) % 7)) * DAY_MS + tod;   /* setUTCMonth(0, d) */
		}
	}
	return time_from_ms(wall, tz);
}

/* add calendar components to a time (months clamp the day, as NSCalendar does) */
static double add_comps(double t, const int *cs, const cal_state *c)
{
	const tz_state *tz = cal_zone(c);
	fields f;
	fields_at(t, tz, &f);
	double frac = t - floor(t);
#define V(k) ((int64_t)(cs[k] == UNDEF ? 0 : cs[k]))
	int64_t y = f.year + V(F_YEAR), mo = f.month + V(F_MONTH) + 3 * V(F_QUARTER);
	y += floor_div(mo - 1, 12);
	mo = floor_mod(mo - 1, 12) + 1;
	int dim = days_in_month(y, (int)mo);
	int64_t base = utc_ms(y, mo, f.day < dim ? f.day : dim, f.hour, f.minute, f.second, 0);
	base += (V(F_DAY) + 7 * (V(F_WEEK) + V(F_WEEK_OF_YEAR) + V(F_WEEK_OF_MONTH)) + V(F_WEEKDAY)) * DAY_MS;
	return time_from_ms(base, tz) + (frac > 0 ? frac : 0) + (double)(V(F_HOUR) * 3600 + V(F_MINUTE) * 60 + V(F_SECOND));
#undef V
}

static double add_one(double t, int field, int64_t k, const cal_state *c)
{
	int cs[NFIELDS];
	comps_clear(cs);
	cs[field] = (int)k;
	return add_comps(t, cs, c);
}

/* the difference in the requested units, largest first (a binary search per unit) */
static void diff_comps(double t0, double t1, unsigned units, const cal_state *c, int *out)
{
	static const struct { int unit_field; unsigned mask; int key; } STEPS[] = {
		{ F_YEAR, U_YEAR, F_YEAR }, { F_MONTH, U_MONTH, F_MONTH }, { F_WEEK, U_WEEK_OF_YEAR, F_WEEK_OF_YEAR },
		{ F_WEEK, U_WEEK_OF_MONTH, F_WEEK_OF_MONTH }, { F_WEEK, U_WEEK, F_WEEK }, { F_DAY, U_DAY, F_DAY },
		{ F_DAY, U_WEEKDAY, F_WEEKDAY },
	};
	static const struct { int field; unsigned mask; int secs; } TIME[] = {
		{ F_HOUR, U_HOUR, 3600 }, { F_MINUTE, U_MINUTE, 60 }, { F_SECOND, U_SECOND, 1 } };
	comps_clear(out);
	double t = t0;
	int sign = t1 >= t0 ? 1 : -1, used[NFIELDS] = { 0 };
	for (size_t i = 0; i < sizeof(STEPS) / sizeof(STEPS[0]); i++) {
		int u = STEPS[i].unit_field;
		if (!(units & STEPS[i].mask) || used[u])
			continue;
		used[u] = 1;
#define PASSES(k) (sign > 0 ? add_one(t, u, (k) * sign, c) > t1 : add_one(t, u, (k) * sign, c) < t1)
		int64_t lo = 0, hi = 1;
		while (!PASSES(hi) && hi < (1 << 24)) {
			lo = hi;
			hi *= 2;
		}
		while (hi - lo > 1) {
			int64_t mid = (lo + hi) / 2;
			if (PASSES(mid))
				hi = mid;
			else
				lo = mid;
		}
#undef PASSES
		if (lo)
			t = add_one(t, u, lo * sign, c);
		out[STEPS[i].key] = (int)(lo * sign);
	}
	double rest = t1 - t;
	for (int i = 0; i < 3; i++) {
		if (!(units & TIME[i].mask))
			continue;
		double n = trunc(rest / TIME[i].secs);
		out[TIME[i].field] = (int)n;
		rest -= n * TIME[i].secs;
	}
	if (units & U_ERA)
		out[F_ERA] = 0;
}

static int range_of(unsigned small, unsigned large, double t, const cal_state *c, NSRange *r)
{
	fields f;
	fields_at(t, cal_zone(c), &f);
	int weekish = large == U_WEEK || large == U_WEEK_OF_YEAR || large == U_WEEK_OF_MONTH;
	switch (small) {
	case U_DAY:
		r->location = 1;
		if (large == U_MONTH)
			r->length = (uint32_t)days_in_month(f.year, f.month);
		else if (large == U_YEAR)
			r->length = is_leap(f.year) ? 366 : 365;
		else if (weekish)
			r->length = 7;
		else
			return 0;
		return 1;
	case U_MONTH:
		if (large == U_YEAR) {
			*r = (NSRange){ 1, 12 };
			return 1;
		}
		if (large == U_QUARTER) {
			*r = (NSRange){ (uint32_t)(1 + 3 * ((f.month - 1) / 3)), 3 };
			return 1;
		}
		return 0;
	case U_HOUR:
		*r = (NSRange){ 0, 24 };
		return large == U_DAY;
	case U_MINUTE:
		*r = (NSRange){ 0, 60 };
		return large == U_HOUR;
	case U_SECOND:
		*r = (NSRange){ 0, 60 };
		return large == U_MINUTE;
	case U_WEEKDAY:
		*r = (NSRange){ 1, 7 };
		return weekish || large == U_MONTH;
	case U_WEEK_OF_MONTH:
	case U_WEEK:
		if (large == U_MONTH) {
			int a = week_of_month(f.year, f.month, 1, c->fw, c->min_days);
			int b = week_of_month(f.year, f.month, days_in_month(f.year, f.month), c->fw, c->min_days);
			*r = (NSRange){ (uint32_t)a, (uint32_t)(b - a + 1) };
			return 1;
		}
		*r = (NSRange){ 1, 53 };
		return large == U_YEAR;
	default:
		return 0;
	}
}

static unsigned ordinality_of(unsigned small, unsigned large, double t, const cal_state *c)
{
	fields f;
	fields_at(t, cal_zone(c), &f);
	int weekish = large == U_WEEK || large == U_WEEK_OF_YEAR || large == U_WEEK_OF_MONTH;
	if (small == U_DAY && large == U_MONTH)
		return (unsigned)f.day;
	if (small == U_DAY && large == U_YEAR)
		return (unsigned)f.doy;
	if ((small == U_DAY || small == U_WEEKDAY) && weekish)
		return (unsigned)(((f.weekday - c->fw + 7) % 7) + 1);
	if (small == U_MONTH && large == U_YEAR)
		return (unsigned)f.month;
	if (small == U_HOUR && large == U_DAY)
		return (unsigned)f.hour + 1;
	if (small == U_MINUTE && large == U_HOUR)
		return (unsigned)f.minute + 1;
	if (small == U_SECOND && large == U_MINUTE)
		return (unsigned)f.second + 1;
	if ((small == U_WEEK || small == U_WEEK_OF_YEAR) && large == U_YEAR) {
		int w;
		int64_t wy;
		week_of_year(f.year, f.doy, c->fw, c->min_days, &w, &wy);
		return (unsigned)w;
	}
	if ((small == U_WEEK || small == U_WEEK_OF_MONTH) && large == U_MONTH)
		return (unsigned)week_of_month(f.year, f.month, f.day, c->fw, c->min_days);
	if (small == U_WEEKDAY_ORDINAL && large == U_MONTH)
		return (unsigned)((f.day - 1) / 7 + 1);
	if (small == U_QUARTER && large == U_YEAR)
		return (unsigned)((f.month - 1) / 3 + 1);
	return NS_NOT_FOUND;
}

/* ---- NSCalendar methods --------------------------------------------------------------------- */

static void set_retained(id *slot, id v)
{
	objc_retain(v);
	objc_release(*slot);
	*slot = v;
}

id date_m_cal_current(id cls, SEL _cmd)
{
	(void)_cmd;
	id c = cal_new(cls, "gregorian");
	CAL(c)->locale = objc_retain(current_locale());
	return objc_autorelease(c);
}

id date_m_cal_autoupdating(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	static id auto_cal;
	if (!auto_cal) {
		auto_cal = cal_new(CLS("NSCalendar"), "gregorian");
		CAL(auto_cal)->locale = current_locale();
		objc_make_immortal(auto_cal);
	}
	return auto_cal;
}

id date_m_cal_with_identifier(id cls, SEL _cmd, id ident)
{
	(void)_cmd;
	const char *s = ident ? nsstr_utf8(ident) : NULL;
	return known_calendar(s) ? objc_autorelease(cal_new(cls, s)) : 0;
}

id date_m_cal_init(id self, SEL _cmd, id ident)
{
	(void)_cmd;
	const char *s = ident ? nsstr_utf8(ident) : NULL;
	if (!known_calendar(s)) {
		objc_release(self);
		return 0;
	}
	objc_set_state(self, cal_init_state(s), free);
	return self;
}

void date_m_cal_dealloc(id self, SEL _cmd)
{
	cal_state *c = objc_state(self);
	if (c) {
		objc_release(c->tz);
		objc_release(c->locale);
	}
	SUPER("NSCalendar", self, _cmd);
}

id date_m_cal_identifier(id self, SEL _cmd) { (void)_cmd; return nsstr_const(CAL(self)->ident); }

id date_m_cal_locale(id self, SEL _cmd)
{
	(void)_cmd;
	id l = CAL(self)->locale;
	return l ? l : current_locale();
}

void date_m_cal_set_locale(id self, SEL _cmd, id l) { (void)_cmd; set_retained(&CAL(self)->locale, l); }

id date_m_cal_time_zone(id self, SEL _cmd)
{
	(void)_cmd;
	id tz = CAL(self)->tz;
	return tz ? tz : default_zone();
}

void date_m_cal_set_time_zone(id self, SEL _cmd, id tz) { (void)_cmd; set_retained(&CAL(self)->tz, tz); }
unsigned int date_m_cal_first_weekday(id self, SEL _cmd) { (void)_cmd; return (unsigned)CAL(self)->fw; }
unsigned int date_m_cal_min_days(id self, SEL _cmd) { (void)_cmd; return (unsigned)CAL(self)->min_days; }

static int clamp7(unsigned v) { return v < 1 ? 1 : v > 7 ? 7 : (int)v; }

void date_m_cal_set_first_weekday(id self, SEL _cmd, unsigned int v) { (void)_cmd; CAL(self)->fw = clamp7(v); }
void date_m_cal_set_min_days(id self, SEL _cmd, unsigned int v) { (void)_cmd; CAL(self)->min_days = clamp7(v); }

id date_m_cal_components(id self, SEL _cmd, unsigned int units, id d)
{
	(void)_cmd;
	cal_state *c = CAL(self);
	fields f;
	fields_at(date_t(d), cal_zone(c), &f);
	int v[NFIELDS];
	comps_of(&f, units, c, v);
	id tz = units & U_TIME_ZONE ? (c->tz ? c->tz : default_zone()) : 0;
	return objc_autorelease(comps_new(v, units & U_CALENDAR ? self : 0, tz));
}

id date_m_cal_components_diff(id self, SEL _cmd, unsigned int units, id a, id b, unsigned int opts)
{
	(void)_cmd;
	(void)opts;
	int v[NFIELDS];
	diff_comps(date_t(a), date_t(b), units, CAL(self), v);
	return objc_autorelease(comps_new(v, 0, 0));
}

id date_m_cal_date_from_components(id self, SEL _cmd, id comps)
{
	(void)_cmd;
	comps_state *s = COMPS(comps);
	return s ? new_date(time_of_comps(s->v, s->time_zone, CAL(self))) : 0;
}

id date_m_cal_adding_components(id self, SEL _cmd, id comps, id d, unsigned int opts)
{
	(void)_cmd;
	(void)opts;
	int none[NFIELDS];
	comps_clear(none);
	comps_state *s = COMPS(comps);
	return new_date(add_comps(date_t(d), s ? s->v : none, CAL(self)));
}

/* calendar and timeZone units add nothing */
id date_m_cal_adding_unit(id self, SEL _cmd, unsigned int unit, int value, id d, unsigned int opts)
{
	(void)_cmd;
	(void)opts;
	int cs[NFIELDS];
	comps_clear(cs);
	int known = unit == U_CALENDAR || unit == U_TIME_ZONE;
	for (int k = 0; k < NFIELDS; k++)
		if (unit == (2u << k)) {
			cs[k] = value;
			known = 1;
		}
	return known ? new_date(add_comps(date_t(d), cs, CAL(self))) : 0;
}

NSRange date_m_cal_range(id self, SEL _cmd, unsigned int small, unsigned int large, id d)
{
	(void)_cmd;
	NSRange r = { 0, 0 };
	if (!range_of(small, large, date_t(d), CAL(self), &r))
		r = (NSRange){ NS_NOT_FOUND, 0 };
	return r;
}

unsigned int date_m_cal_ordinality(id self, SEL _cmd, unsigned int small, unsigned int large, id d)
{
	(void)_cmd;
	return ordinality_of(small, large, date_t(d), CAL(self));
}

static NSRange unit_range(unsigned u, int max)
{
	switch (u) {
	case U_ERA: return (NSRange){ 0, 2 };
	case U_YEAR: return (NSRange){ 1, max ? 144683 : 140742 };
	case U_MONTH: return (NSRange){ 1, 12 };
	case U_DAY: return (NSRange){ 1, max ? 31 : 28 };
	case U_HOUR: return (NSRange){ 0, 24 };
	case U_MINUTE: case U_SECOND: return (NSRange){ 0, 60 };
	case U_WEEKDAY: return (NSRange){ 1, 7 };
	case U_QUARTER: return (NSRange){ 1, 4 };
	default: return (NSRange){ NS_NOT_FOUND, 0 };
	}
}

NSRange date_m_cal_min_range(id self, SEL _cmd, unsigned int u) { (void)self; (void)_cmd; return unit_range(u, 0); }
NSRange date_m_cal_max_range(id self, SEL _cmd, unsigned int u) { (void)self; (void)_cmd; return unit_range(u, 1); }

signed char date_m_cal_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (self == o)
		return 1;
	cal_state *a = CAL(self), *b = o && objc_is_kind(o, CLS("NSCalendar")) ? objc_state(o) : NULL;
	return b && !strcmp(a->ident, b->ident) && a->fw == b->fw;
}

id date_m_cal_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	cal_state *c = CAL(self);
	id o = cal_new(CLS("NSCalendar"), c->ident);
	cal_state *n = CAL(o);
	n->tz = objc_retain(c->tz);
	n->locale = objc_retain(c->locale);
	n->fw = c->fw;
	n->min_days = c->min_days;
	return o;
}

/* ---- NSDateComponents methods --------------------------------------------------------------- */

id date_m_comps_init(id self, SEL _cmd) { (void)_cmd; COMPS(self); return self; }

void date_m_comps_dealloc(id self, SEL _cmd)
{
	comps_state *s = objc_state(self);
	if (s) {
		objc_release(s->calendar);
		objc_release(s->time_zone);
	}
	SUPER("NSDateComponents", self, _cmd);
}

id date_m_comps_calendar(id self, SEL _cmd) { (void)_cmd; return COMPS(self)->calendar; }
void date_m_comps_set_calendar(id self, SEL _cmd, id c) { (void)_cmd; set_retained(&COMPS(self)->calendar, c); }
id date_m_comps_time_zone(id self, SEL _cmd) { (void)_cmd; return COMPS(self)->time_zone; }
void date_m_comps_set_time_zone(id self, SEL _cmd, id tz) { (void)_cmd; set_retained(&COMPS(self)->time_zone, tz); }
signed char date_m_no(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
void date_m_ignore_bool(id self, SEL _cmd, signed char v) { (void)self; (void)_cmd; (void)v; }

id date_m_comps_date(id self, SEL _cmd)
{
	(void)_cmd;
	comps_state *s = COMPS(self);
	cal_state plain = { "gregorian", 0, 0, 1, 1 };
	const cal_state *c = s->calendar && objc_is_kind(s->calendar, CLS("NSCalendar")) ? CAL(s->calendar) : &plain;
	return new_date(time_of_comps(s->v, s->time_zone, c));
}

id date_m_comps_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	comps_state *s = COMPS(self);
	return comps_new(s->v, s->calendar, s->time_zone);
}

signed char date_m_comps_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (self == o)
		return 1;
	comps_state *a = COMPS(self), *b = o && objc_is_kind(o, CLS("NSDateComponents")) ? objc_state(o) : NULL;
	return b && !memcmp(a->v, b->v, sizeof(a->v));
}

id date_m_comps_description(id self, SEL _cmd)
{
	(void)_cmd;
	comps_state *s = COMPS(self);
	sbuf b = { 0 };
	sb_printf(&b, "<NSDateComponents: 0x%x>", (unsigned)self);
	for (int k = 0; k < NFIELDS; k++)
		if (s->v[k] != UNDEF)
			sb_printf(&b, "\n    %s: %d", FIELD_NAMES[k], s->v[k]);
	return sb_string(&b);
}

#define COMP_FIELD(name, k) \
	int date_m_comps_##name(id self, SEL _cmd) { (void)_cmd; return COMPS(self)->v[k]; } \
	void date_m_comps_set_##name(id self, SEL _cmd, int v) { (void)_cmd; COMPS(self)->v[k] = v; }
COMP_FIELD(era, F_ERA)
COMP_FIELD(year, F_YEAR)
COMP_FIELD(month, F_MONTH)
COMP_FIELD(day, F_DAY)
COMP_FIELD(hour, F_HOUR)
COMP_FIELD(minute, F_MINUTE)
COMP_FIELD(second, F_SECOND)
COMP_FIELD(week, F_WEEK)
COMP_FIELD(weekday, F_WEEKDAY)
COMP_FIELD(weekday_ordinal, F_WEEKDAY_ORDINAL)
COMP_FIELD(quarter, F_QUARTER)
COMP_FIELD(week_of_month, F_WEEK_OF_MONTH)
COMP_FIELD(week_of_year, F_WEEK_OF_YEAR)
COMP_FIELD(year_for_week, F_YEAR_FOR_WEEK)
#undef COMP_FIELD

/* ---- names and patterns of the formatter's locale ------------------------------------------ */

typedef struct {
	const char *M3[12], *M4[12], *E3[7], *E4[7], *ampm[2];
} names_t;

static const names_t EN = {
	{ "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" },
	{ "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" },
	{ "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" },
	{ "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" },
	{ "AM", "PM" },
};
#define KO_MONTHS { "1월", "2월", "3월", "4월", "5월", "6월", "7월", "8월", "9월", "10월", "11월", "12월" }
static const names_t KO = {
	KO_MONTHS, KO_MONTHS,
	{ "일", "월", "화", "수", "목", "금", "토" },
	{ "일요일", "월요일", "화요일", "수요일", "목요일", "금요일", "토요일" },
	{ "오전", "오후" },   /* iOS 7's ICU 51 (CLDR 23); current CLDR has AM / PM */
};
#define CJK_MONTHS { "1月", "2月", "3月", "4月", "5月", "6月", "7月", "8月", "9月", "10月", "11月", "12月" }
static const names_t JA = {
	CJK_MONTHS, CJK_MONTHS,
	{ "日", "月", "火", "水", "木", "金", "土" },
	{ "日曜日", "月曜日", "火曜日", "水曜日", "木曜日", "金曜日", "土曜日" },
	{ "午前", "午後" },
};
static const names_t ZH = {
	CJK_MONTHS,
	{ "一月", "二月", "三月", "四月", "五月", "六月", "七月", "八月", "九月", "十月", "十一月", "十二月" },
	{ "周日", "周一", "周二", "周三", "周四", "周五", "周六" },
	{ "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六" },
	{ "上午", "下午" },
};
static const names_t ZH_HANT = {
	CJK_MONTHS, CJK_MONTHS,
	{ "週日", "週一", "週二", "週三", "週四", "週五", "週六" },
	{ "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六" },
	{ "上午", "下午" },
};
#undef KO_MONTHS
#undef CJK_MONTHS

/* "" (the system locale) defaults to en-US */
static const names_t *names_for(const char *id_)
{
	char l[8];
	lang_of(id_, l);
	if (!strcmp(l, "ko"))
		return &KO;
	if (!strcmp(l, "ja"))
		return &JA;
	if (!strcmp(l, "zh"))
		return is_hant(id_) ? &ZH_HANT : &ZH;
	return &EN;
}

/* date and time style patterns (iOS 7 / CLDR for en, ko, ja) */
typedef struct { const char *d[5], *t[5], *join; } styles_t;
static const styles_t STYLES_EN = {
	{ NULL, "M/d/yy", "MMM d, y", "MMMM d, y", "EEEE, MMMM d, y" },
	{ NULL, "h:mm a", "h:mm:ss a", "h:mm:ss a z", "h:mm:ss a zzzz" }, ", " };
static const styles_t STYLES_KO = {
	{ NULL, "yy. M. d.", "yyyy. M. d.", "yyyy년 M월 d일", "yyyy년 M월 d일 EEEE" },
	{ NULL, "a h:mm", "a h:mm:ss", "a h시 m분 s초 z", "a h시 m분 s초 zzzz" }, " " };
static const styles_t STYLES_JA = {
	{ NULL, "yy/MM/dd", "yyyy/MM/dd", "yyyy年M月d日", "yyyy年M月d日EEEE" },
	{ NULL, "H:mm", "H:mm:ss", "H:mm:ss z", "H時mm分ss秒 zzzz" }, " " };

/* malloc'ed */
static char *style_pattern(unsigned ds, unsigned ts, const char *id_)
{
	char l[8];
	lang_of(id_, l);
	const styles_t *st = !strcmp(l, "ko") ? &STYLES_KO : !strcmp(l, "ja") ? &STYLES_JA : &STYLES_EN;
	const char *d = ds < 5 && st->d[ds] ? st->d[ds] : "", *t = ts < 5 && st->t[ts] ? st->t[ts] : "";
	sbuf b = { 0 };
	sb_puts(&b, d);
	if (d[0] && t[0])
		sb_puts(&b, st->join);
	sb_puts(&b, t);
	return b.p ? b.p : strdup("");
}

/* ---- LDML patterns ------------------------------------------------------------------------- */

typedef struct { char f; int n; size_t off, len; } token;     /* f 0: a literal at lits[off] */
typedef struct { token *t; int n; sbuf lits; } tokens;

static void push_token(tokens *k, char f, int n, const char *lit, size_t len)
{
	k->t = realloc(k->t, (size_t)(k->n + 1) * sizeof(token));
	token *t = &k->t[k->n++];
	t->f = f;
	t->n = n;
	t->off = k->lits.n;
	t->len = len;
	sb_add(&k->lits, lit ? lit : "", len);
}

/* LDML pattern -> literals ('' and quoted text) and fields (runs of one letter) */
static void tokenize(const char *p, tokens *out)
{
	memset(out, 0, sizeof(*out));
	size_t n = strlen(p);
	for (size_t i = 0; i < n;) {
		char c = p[i];
		if (c == '\'') {
			if (p[i + 1] == '\'') {
				push_token(out, 0, 0, "'", 1);
				i += 2;
				continue;
			}
			sbuf s = { 0 };
			size_t j = i + 1;
			while (j < n) {
				if (p[j] == '\'') {
					if (p[j + 1] == '\'') {
						sb_add(&s, "'", 1);
						j += 2;
						continue;
					}
					break;
				}
				sb_add(&s, p + j, 1);
				j++;
			}
			push_token(out, 0, 0, s.p, s.n);
			free(s.p);
			i = j + 1;
			continue;
		}
		if (is_alpha((unsigned char)c)) {
			size_t j = i;
			while (p[j] == c)
				j++;
			push_token(out, c, (int)(j - i), NULL, 0);
			i = j;
			continue;
		}
		push_token(out, 0, 0, p + i, 1);
		i++;
	}
}

static void tokens_free(tokens *k)
{
	free(k->t);
	free(k->lits.p);
}

static const char *lit_of(const tokens *k, const token *t) { return k->lits.p ? k->lits.p + t->off : ""; }

/* +HHMM; GMT+HH:MM; +HH:MM / Z */
static void offset_text(sbuf *b, int off, int n)
{
	int a = off < 0 ? -off : off, h = a / 3600, mi = a % 3600 / 60;
	char sign = off < 0 ? '-' : '+';
	if (n <= 3)
		sb_printf(b, "%c%02d%02d", sign, h, mi);
	else if (!off)
		sb_puts(b, n == 4 ? "GMT" : "Z");
	else
		sb_printf(b, n == 4 ? "GMT%c%02d:%02d" : "%c%02d:%02d", sign, h, mi);
}

static void format_date(sbuf *b, double t, const char *pattern, const tz_state *tz, const char *id_)
{
	static const char *const QUARTERS[] = { "1st", "2nd", "3rd", "4th" };
	const int fw = 1;
	fields f;
	fields_at(t, tz, &f);
	const names_t *nm = names_for(id_);
	int64_t ms = (int64_t)floor((t + REF) * 1000);
	tokens toks;
	tokenize(pattern, &toks);
	for (int k = 0; k < toks.n; k++) {
		const token *tk = &toks.t[k];
		int n = tk->n;
		if (!tk->f) {
			sb_add(b, lit_of(&toks, tk), tk->len);
			continue;
		}
		switch (tk->f) {
		case 'G':
			sb_puts(b, n == 4 ? (f.year > 0 ? "Anno Domini" : "Before Christ") : n == 5 ? (f.year > 0 ? "A" : "B")
			        : (f.year > 0 ? "AD" : "BC"));
			break;
		case 'y': case 'u': {
			int64_t y = tk->f == 'y' && f.year <= 0 ? 1 - f.year : f.year;
			if (n == 2)
				p2(b, (int)(((y % 100) + 100) % 100));
			else
				sb_pad(b, y, n);
			break;
		}
		case 'Y': {
			int w;
			int64_t y;
			week_of_year(f.year, f.doy, fw, 1, &w, &y);
			sb_pad(b, n == 2 ? y % 100 : y, n);
			break;
		}
		case 'Q': case 'q': {
			int q = (f.month - 1) / 3 + 1;
			if (n <= 2)
				sb_pad(b, q, n);
			else if (n == 3)
				sb_printf(b, "Q%d", q);
			else
				sb_printf(b, "%s quarter", QUARTERS[q - 1]);
			break;
		}
		case 'M': case 'L':
			if (n <= 2)
				sb_pad(b, f.month, n);
			else if (n == 3)
				sb_puts(b, nm->M3[f.month - 1]);
			else if (n == 4)
				sb_puts(b, nm->M4[f.month - 1]);
			else
				sb_prefix(b, nm->M4[f.month - 1], 1);
			break;
		case 'w': {
			int w;
			int64_t y;
			week_of_year(f.year, f.doy, fw, 1, &w, &y);
			sb_pad(b, w, n);
			break;
		}
		case 'W': sb_pad(b, week_of_month(f.year, f.month, f.day, fw, 1), n); break;
		case 'd': sb_pad(b, f.day, n); break;
		case 'D': sb_pad(b, f.doy, n); break;
		case 'F': sb_pad(b, (f.day - 1) / 7 + 1, n); break;
		case 'E':
			if (n <= 3)
				sb_puts(b, nm->E3[f.weekday - 1]);
			else if (n == 4)
				sb_puts(b, nm->E4[f.weekday - 1]);
			else if (n == 5)
				sb_prefix(b, nm->E4[f.weekday - 1], 1);
			else
				sb_prefix(b, nm->E3[f.weekday - 1], 2);
			break;
		case 'e': case 'c':
			if (n <= 2)
				sb_pad(b, ((f.weekday - fw + 7) % 7) + 1, n);
			else if (n == 3)
				sb_puts(b, nm->E3[f.weekday - 1]);
			else if (n == 4)
				sb_puts(b, nm->E4[f.weekday - 1]);
			else
				sb_prefix(b, nm->E4[f.weekday - 1], 1);
			break;
		case 'a': sb_puts(b, nm->ampm[f.hour < 12 ? 0 : 1]); break;
		case 'h': sb_pad(b, f.hour % 12 ? f.hour % 12 : 12, n); break;
		case 'H': sb_pad(b, f.hour, n); break;
		case 'K': sb_pad(b, f.hour % 12, n); break;
		case 'k': sb_pad(b, f.hour ? f.hour : 24, n); break;
		case 'm': sb_pad(b, f.minute, n); break;
		case 's': sb_pad(b, f.second, n); break;
		case 'S': {
			/* fractional seconds, truncated to n digits */
			double frac = (t + REF) - floor(t + REF);
			char digits[48];
			int len = snprintf(digits, sizeof(digits), "%.0f", floor(frac * pow(10, n > 30 ? 30 : n) + 1e-7));
			for (int i = len; i < n; i++)
				sb_add(b, "0", 1);
			sb_add(b, digits, (size_t)(len < n ? len : n));
			break;
		}
		case 'A': sb_pad(b, ((f.hour * 60 + f.minute) * 60 + f.second) * 1000LL + f.msec, n); break;
		case 'z':
			if (n != 4)
				tz_abbr(b, tz, ms);
			else if (named(tz))
				long_zone_name(b, tz, ms);
			else
				offset_text(b, f.off, 4);
			break;
		case 'Z': offset_text(b, f.off, n); break;
		case 'O':
			if (n == 4)
				offset_text(b, f.off, 4);
			else
				offset_abbr(b, f.off);
			break;
		case 'v': case 'V':
			if (!named(tz))
				offset_abbr(b, f.off);
			else if (n == 4)
				long_zone_name(b, tz, ms);
			else
				sb_puts(b, tz->name);
			break;
		case 'x': case 'X': {
			/* ISO 8601: x +09 (+0530), xx / xxxx +0900, xxx / xxxxx +09:00; X gives Z for UTC */
			if (tk->f == 'X' && !f.off) {
				sb_puts(b, "Z");
				break;
			}
			int a = f.off < 0 ? -f.off : f.off, hh = a / 3600, mm = a % 3600 / 60;
			char sign = f.off < 0 ? '-' : '+';
			if (n == 1 && !mm)
				sb_printf(b, "%c%02d", sign, hh);
			else if (n <= 2 || n == 4)
				sb_printf(b, "%c%02d%02d", sign, hh, mm);
			else
				sb_printf(b, "%c%02d:%02d", sign, hh, mm);
			break;
		}
		default:
			for (int i = 0; i < n; i++)
				sb_add(b, &tk->f, 1);
		}
	}
	tokens_free(&toks);
}

/* ---- parsing (dateFromString:) ---------------------------------------------------------------- */

static int is_numeric(const token *tk)
{
	if (!tk->f)
		return 0;
	if (strchr("yYudDhHkKmsSwWF", tk->f))
		return 1;
	return strchr("MLQqe", tk->f) && tk->n <= 2;
}

static int is_space(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
static int lower_ascii(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

typedef struct { const char *s; size_t i, n; } scan;

/* ^[+-]?\d+ within max characters */
static int read_num(scan *sc, int max, int64_t *out)
{
	size_t j = sc->i, end = sc->i + (size_t)max < sc->n ? sc->i + (size_t)max : sc->n;
	int neg = 0;
	if (j < end && (sc->s[j] == '+' || sc->s[j] == '-')) {
		neg = sc->s[j] == '-';
		j++;
	}
	size_t d0 = j;
	int64_t v = 0;
	while (j < end && sc->s[j] >= '0' && sc->s[j] <= '9') {
		if (v < 100000000000LL)
			v = v * 10 + (sc->s[j] - '0');
		j++;
	}
	if (j == d0)
		return 0;
	sc->i = j;
	*out = neg ? -v : v;
	return 1;
}

/* the longest of the names at the scan position, case-insensitively; its index or -1 */
static int read_name(scan *sc, const char *const *list, int count)
{
	int best = -1;
	size_t len = 0;
	for (int k = 0; k < count; k++) {
		size_t n = strlen(list[k]);
		if (!n || n <= len || sc->i + n > sc->n)
			continue;
		size_t q = 0;
		while (q < n && lower_ascii((unsigned char)sc->s[sc->i + q]) == lower_ascii((unsigned char)list[k][q]))
			q++;
		if (q == n) {
			best = k;
			len = n;
		}
	}
	if (best >= 0)
		sc->i += len;
	return best;
}

/* ^(GMT|UTC)?([+-])(\d{1,2})(?::?(\d{2}))?: an offset when prefixed or written +HH(:)MM */
static int read_offset(const char *s, int *off, size_t *len)
{
	size_t i = 0;
	int prefix = 0;
	if (!strncmp(s, "GMT", 3) || !strncmp(s, "UTC", 3)) {
		i = 3;
		prefix = 1;
	}
	if (s[i] != '+' && s[i] != '-')
		return 0;
	int sg = s[i] == '-' ? -1 : 1;
	i++;
	if (s[i] < '0' || s[i] > '9')
		return 0;
	int h = s[i++] - '0', hd = 1, m = 0, hasm = 0;
	if (s[i] >= '0' && s[i] <= '9') {
		h = h * 10 + (s[i++] - '0');
		hd = 2;
	}
	size_t j = i + (s[i] == ':');
	if (s[j] >= '0' && s[j] <= '9' && s[j + 1] >= '0' && s[j + 1] <= '9') {
		m = (s[j] - '0') * 10 + (s[j + 1] - '0');
		i = j + 2;
		hasm = 1;
	}
	if (!prefix && !(hd == 2 && hasm))
		return 0;
	*off = sg * (h * 3600 + m * 60);
	*len = i;
	return 1;
}

/* dateFromString: -> seconds since 2001; 0 when the text does not match */
static int parse_date(const char *text, const char *pattern, const tz_state *tz, const char *id_, int lenient, double *out)
{
	static const char *const ERAS[] = { "BC", "AD" };
	const names_t *nm = names_for(id_);
	int64_t year = 1970;
	int month = 1, day = 1, hour = 0, minute = 0, second = 0, msec = 0, pm = -1, h12 = -1, era = 1;
	int off_kind = 0, off = 0;            /* 1: a fixed offset, 2: a zone of the abbreviation table */
	tz_state *abbr_zone = NULL;
	scan sc = { text, 0, strlen(text) };
	tokens toks;
	tokenize(pattern, &toks);
	int ok = 1;
	for (int k = 0; k < toks.n && ok; k++) {
		const token *tk = &toks.t[k];
		if (!tk->f) {
			const char *lit = lit_of(&toks, tk);
			if (sc.i + tk->len <= sc.n && !memcmp(sc.s + sc.i, lit, tk->len)) {
				sc.i += tk->len;
				continue;
			}
			int blank = tk->len > 0;
			for (size_t q = 0; q < tk->len; q++)
				blank &= is_space((unsigned char)lit[q]);
			if (blank && lenient) {
				while (sc.i < sc.n && is_space((unsigned char)sc.s[sc.i]))
					sc.i++;
				continue;
			}
			ok = 0;
			break;
		}
		/* a numeric field followed by another numeric field takes exactly its width */
		int max = is_numeric(tk) && k + 1 < toks.n && is_numeric(&toks.t[k + 1]) ? tk->n : tk->f == 'S' ? tk->n : 10;
		int64_t v;
		int r;
		size_t start = sc.i;
		switch (tk->f) {
		case 'y': case 'u': case 'Y':
			if ((ok = read_num(&sc, max, &v)))
				year = tk->n == 2 && sc.i - start == 2 ? (v < 69 ? 2000 + v : 1900 + v) : v;
			break;
		case 'M': case 'L':
			if (tk->n <= 2) {
				if ((ok = read_num(&sc, max, &v)))
					month = (int)v;
				break;
			}
			r = read_name(&sc, tk->n == 3 ? nm->M3 : nm->M4, 12);
			if (r < 0)
				r = read_name(&sc, tk->n == 3 ? nm->M4 : nm->M3, 12);
			if ((ok = r >= 0))
				month = r + 1;
			break;
		case 'd':
			if ((ok = read_num(&sc, max, &v)))
				day = (int)v;
			break;
		case 'D':
			if ((ok = read_num(&sc, max, &v))) {
				month = 1;
				day = (int)v;
			}
			break;
		case 'E': case 'c':
			r = read_name(&sc, nm->E4, 7);
			if (r < 0)
				r = read_name(&sc, nm->E3, 7);
			ok = r >= 0;
			break;
		case 'e':
			if (tk->n <= 2) {
				ok = read_num(&sc, max, &v);
				break;
			}
			r = read_name(&sc, nm->E4, 7);
			if (r < 0)
				r = read_name(&sc, nm->E3, 7);
			ok = r >= 0;
			break;
		case 'a':
			r = read_name(&sc, nm->ampm, 2);
			if ((ok = r >= 0))
				pm = r == 1;
			break;
		case 'h': case 'K':
			if ((ok = read_num(&sc, max, &v)))
				h12 = (int)(v % 12);
			break;
		case 'H':
			if ((ok = read_num(&sc, max, &v)))
				hour = (int)v;
			break;
		case 'k':
			if ((ok = read_num(&sc, max, &v)))
				hour = (int)(v % 24);
			break;
		case 'm':
			if ((ok = read_num(&sc, max, &v)))
				minute = (int)v;
			break;
		case 's':
			if ((ok = read_num(&sc, max, &v)))
				second = (int)v;
			break;
		case 'S':
			if ((ok = read_num(&sc, max, &v)))
				msec = (int)lround((double)v * 1000 / pow(10, (double)(sc.i - start)));
			break;
		case 'G':
			r = read_name(&sc, ERAS, 2);
			if ((ok = r >= 0))
				era = r;
			break;
		case 'z': case 'Z': case 'O': case 'v': case 'V': case 'x': case 'X': {
			const char *rest = sc.s + sc.i;
			size_t len;
			if (read_offset(rest, &off, &len)) {
				off_kind = 1;
				sc.i += len;
				break;
			}
			/* ^(GMT|UTC|Z)(?![A-Za-z]) */
			len = !strncmp(rest, "GMT", 3) || !strncmp(rest, "UTC", 3) ? 3 : rest[0] == 'Z' ? 1 : 0;
			if (len && !is_alpha((unsigned char)rest[len])) {
				off_kind = 1;
				off = 0;
				sc.i += len;
				break;
			}
			/* ^[A-Z]{3,5}(?![A-Za-z]) of the abbreviation table */
			size_t up = 0;
			while (rest[up] >= 'A' && rest[up] <= 'Z')
				up++;
			ok = 0;
			if (up >= 3 && up <= 5 && !is_alpha((unsigned char)rest[up])) {
				for (int i = 0; i < NABBR && !ok; i++)
					if (strlen(ABBREVIATIONS[i][0]) == up && !strncmp(ABBREVIATIONS[i][0], rest, up)) {
						if (abbr_zone)
							tz_free(abbr_zone);
						abbr_zone = zone_state(ABBREVIATIONS[i][1]);
						off_kind = 2;
						sc.i += up;
						ok = abbr_zone != NULL;
					}
			}
			break;
		}
		default:
			ok = read_num(&sc, max, &v);
		}
	}
	tokens_free(&toks);
	if (ok && sc.i < sc.n && !lenient)
		ok = 0;
	if (ok) {
		if (h12 >= 0)
			hour = h12 + (pm > 0 ? 12 : 0);
		else if (pm > 0 && hour < 12)
			hour += 12;
		if (!era)
			year = 1 - year;
		if (!lenient && (month < 1 || month > 12 || day < 1 || day > days_in_month(year, month) || hour > 23 ||
		                 minute > 59 || second > 59))
			ok = 0;
	}
	if (ok) {
		tz_state fixed = { NULL, 1, off, NULL };
		const tz_state *zone = off_kind == 1 ? &fixed : off_kind == 2 ? abbr_zone : tz;
		*out = time_from(year, month, day, hour, minute, second, msec, zone);
	}
	if (abbr_zone)
		tz_free(abbr_zone);
	return ok;
}

/* ---- NSDateFormatter: {fmt, dateStyle, timeStyle, locale, tz, lenient, relative} ----------------- */

typedef struct {
	char *fmt;           /* NULL: the date and time styles */
	unsigned ds, ts, behavior;
	id locale, tz;
	int lenient, relative, has_behavior;
} fmt_state;

static void fmt_free(void *p)
{
	fmt_state *s = p;
	free(s->fmt);
	free(s);
}

static fmt_state *FMT(id o)
{
	fmt_state *s = objc_state(o);
	if (!s) {
		s = calloc(1, sizeof(*s));
		objc_set_state(o, s, fmt_free);
	}
	return s;
}

/* malloc'ed */
static char *pattern_of(fmt_state *s)
{
	return s->fmt ? strdup(s->fmt) : style_pattern(s->ds, s->ts, loc_id(s->locale));
}

static const tz_state *fmt_zone(fmt_state *s) { return TZ(s->tz ? s->tz : default_zone()); }

static id format_with(fmt_state *s, double t)
{
	char *p = pattern_of(s);
	sbuf b = { 0 };
	format_date(&b, t, p, fmt_zone(s), loc_id(s->locale));
	free(p);
	return sb_string(&b);
}

static void set_format(fmt_state *s, id f)
{
	const char *v = f ? nsstr_utf8(f) : NULL;
	free(s->fmt);
	s->fmt = v ? strdup(v) : NULL;
}

id date_m_fmt_init(id self, SEL _cmd) { (void)_cmd; FMT(self); return self; }

id date_m_fmt_init_format(id self, SEL _cmd, id f, signed char natural)
{
	(void)_cmd;
	(void)natural;
	set_format(FMT(self), f);
	return self;
}

void date_m_fmt_dealloc(id self, SEL _cmd)
{
	fmt_state *s = objc_state(self);
	if (s) {
		objc_release(s->locale);
		objc_release(s->tz);
	}
	SUPER("NSDateFormatter", self, _cmd);
}

void date_m_fmt_set_format(id self, SEL _cmd, id f) { (void)_cmd; set_format(FMT(self), f); }

id date_m_fmt_format(id self, SEL _cmd)
{
	(void)_cmd;
	char *p = pattern_of(FMT(self));
	id r = nsstr(p);
	free(p);
	return r;
}

void date_m_fmt_set_date_style(id self, SEL _cmd, unsigned int v)
{
	(void)_cmd;
	fmt_state *s = FMT(self);
	s->ds = v;
	free(s->fmt);
	s->fmt = NULL;
}

void date_m_fmt_set_time_style(id self, SEL _cmd, unsigned int v)
{
	(void)_cmd;
	fmt_state *s = FMT(self);
	s->ts = v;
	free(s->fmt);
	s->fmt = NULL;
}

unsigned int date_m_fmt_date_style(id self, SEL _cmd) { (void)_cmd; return FMT(self)->ds; }
unsigned int date_m_fmt_time_style(id self, SEL _cmd) { (void)_cmd; return FMT(self)->ts; }
void date_m_fmt_set_locale(id self, SEL _cmd, id l) { (void)_cmd; set_retained(&FMT(self)->locale, l); }

id date_m_fmt_locale(id self, SEL _cmd)
{
	(void)_cmd;
	id l = FMT(self)->locale;
	return l ? l : current_locale();
}

void date_m_fmt_set_time_zone(id self, SEL _cmd, id tz) { (void)_cmd; set_retained(&FMT(self)->tz, tz); }

id date_m_fmt_time_zone(id self, SEL _cmd)
{
	(void)_cmd;
	id tz = FMT(self)->tz;
	return tz ? tz : default_zone();
}

void date_m_ignore_obj(id self, SEL _cmd, id o) { (void)self; (void)_cmd; (void)o; }

void date_m_fmt_set_behavior(id self, SEL _cmd, unsigned int v)
{
	(void)_cmd;
	fmt_state *s = FMT(self);
	s->behavior = v;
	s->has_behavior = 1;
}

unsigned int date_m_fmt_behavior(id self, SEL _cmd)
{
	(void)_cmd;
	fmt_state *s = FMT(self);
	return s->has_behavior ? s->behavior : 1040;   /* NSDateFormatterBehavior10_4 */
}

void date_m_fmt_set_lenient(id self, SEL _cmd, signed char v) { (void)_cmd; FMT(self)->lenient = v != 0; }
signed char date_m_fmt_lenient(id self, SEL _cmd) { (void)_cmd; return (signed char)FMT(self)->lenient; }
void date_m_fmt_set_relative(id self, SEL _cmd, signed char v) { (void)_cmd; FMT(self)->relative = v != 0; }
signed char date_m_fmt_relative(id self, SEL _cmd) { (void)_cmd; return (signed char)FMT(self)->relative; }

id date_m_fmt_string_from_date(id self, SEL _cmd, id d)
{
	(void)_cmd;
	return d ? format_with(FMT(self), date_t(d)) : 0;
}

id date_m_fmt_string_for_object(id self, SEL _cmd, id d)
{
	(void)_cmd;
	return d && objc_is_kind(d, CLS("NSDate")) ? format_with(FMT(self), date_t(d)) : 0;
}

id date_m_fmt_date_from_string(id self, SEL _cmd, id str)
{
	(void)_cmd;
	const char *text = str ? nsstr_utf8(str) : NULL;
	if (!text)
		return 0;
	fmt_state *s = FMT(self);
	char *p = pattern_of(s);
	double t = 0;
	int ok = parse_date(text, p, fmt_zone(s), loc_id(s->locale), s->lenient, &t);
	free(p);
	return ok && !isnan(t) ? new_date(t) : 0;
}

id date_m_fmt_localized(id cls, SEL _cmd, id d, unsigned int ds, unsigned int ts)
{
	(void)cls;
	(void)_cmd;
	char *p = style_pattern(ds, ts, current_id());
	sbuf b = { 0 };
	format_date(&b, date_t(d), p, TZ(default_zone()), current_id());
	free(p);
	return sb_string(&b);
}

id date_m_fmt_from_template(id cls, SEL _cmd, id tmpl, unsigned int opts, id locale)
{
	(void)cls;
	(void)_cmd;
	(void)opts;
	(void)locale;
	return tmpl;
}

void date_m_ignore_uint(id self, SEL _cmd, unsigned int v) { (void)self; (void)_cmd; (void)v; }
unsigned int date_m_default_behavior(id cls, SEL _cmd) { (void)cls; (void)_cmd; return 1040; }

/* ---- constants (X lines in date.def) ---------------------------------------------------- */

uint32_t hle_NSGregorianCalendar, hle_NSLocaleCountryCode;

void date_init(void)
{
	hle_NSGregorianCalendar = nsstr_const("gregorian");
	hle_NSLocaleCountryCode = nsstr_const("kCFLocaleCountryCodeKey");
}
