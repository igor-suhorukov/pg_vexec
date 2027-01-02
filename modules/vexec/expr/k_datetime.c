/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * k_datetime.c
 *	  Kernels over date and timestamp (pg_vector_executor.md §3.7, H8 of
 *	  §3.14): the casts between them, and extract and date_part.
 *
 *	timestamp(date)		date2timestamp_safe(): the infinities kept, and a
 *						date past timestamp's range marked, where
 *						date_timestamp() raises "date out of range for
 *						timestamp" (PG19:src/backend/utils/adt/date.c)
 *	date(timestamp)		whole days since PostgreSQL's epoch, rounded down
 *	extract(f, date)	extract_date()'s fields (date.c), an integer each:
 *						the scaled layout at scale 0
 *	extract(f, timestamp)	timestamp_part_common()'s (timestamp.c): an
 *						integer, or for second, millisecond and epoch the
 *						microseconds at scale 6, 3 and 6, as
 *						int64_div_fast_to_numeric() makes them; hour to
 *						microsecond from the time of day alone, the
 *						calendar's fields from the whole day
 *	date_part(f, timestamp)	the same fields as float8, in the same
 *						expressions as timestamp_part_common()
 *	date_trunc(f, timestamp)	for a day and less: the timestamp less its
 *						remainder, as timestamp_trunc() zeroes the fields
 *	to_timestamp(float8)	float8_timestamptz() (timestamp.c): a NaN or
 *						seconds past the range marked, an infinity the
 *						timestamp's (W43, pg_vector_executor.md §3.35)
 *	extract(f, timestamptz), date_trunc(f, timestamptz)	under a session
 *						time zone of UTC's fixed offset alone -- the
 *						timestamp's own, its local time its UTC time --
 *						bound so as the call is (W43)
 *
 * The field is a constant, decoded when the call is bound with
 * DecodeUnits() and DecodeSpecial(), as those functions decode it; a field
 * they would refuse, or one these kernels do not compute, binds no kernel,
 * so its error stays PostgreSQL's.  An infinite date or timestamp gives
 * NULL for an oscillating field, and an infinity for a growing one, which
 * the scaled layout cannot hold: such a row is marked, and PostgreSQL's
 * evaluator computes it.  A column kept in Arrow's epoch is shifted back
 * first.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "catalog/pg_type.h"
#include "datatype/timestamp.h"
#include "nodes/nodeFuncs.h"
#include "parser/scansup.h"
#include "utils/date.h"
#include "utils/datetime.h"
#include "utils/float.h"
#include "utils/fmgroids.h"
#include "utils/timestamp.h"
#include "pgtime.h"
#include "varatt.h"

#include "vexec.h"
#include "expr/kernel.h"

typedef enum DtKind
{
	DT_DATE_TO_TS,
	DT_TS_TO_DATE,
	DT_EXTRACT_DATE,
	DT_EXTRACT_TS,
	DT_DATE_PART_TS,
	DT_TRUNC_TS,
	DT_FLOAT8_TO_TS				/* W43 */
} DtKind;

typedef struct DtInfo
{
	uint8		kind;
	bool		utc;			/* W43: a timestamptz's, bound under UTC alone */
} DtInfo;

/*
 * W43 (pg_vector_executor.md §3.35): whether the session's time zone is
 * UTC's -- a fixed offset of none, no daylight saving -- under which a
 * timestamptz's fields and truncation are its UTC time's, a timestamp's
 */
bool
vexec_session_utc(void)
{
	long		gmtoff;

	return session_timezone != NULL && pg_get_timezone_offset(session_timezone, &gmtoff) && gmtoff == 0;
}

/* A call of extract or date_part: its field, decoded. */
typedef struct DtField
{
	uint8		kind;
	int			val;			/* DTK_* */
	int			scale;			/* extract's: 0, 3 or 6 */
	VexecKernelFn fn;			/* kernel for the bound field or truncation unit */
} DtField;

/* A temporal argument in PostgreSQL's epoch (§3.4.2). */
static void
pg_epoch(VexecKernelCall *kc, VexecVec **arg)
{
	VexecShape	to;
	VexecVec   *c;

	if (!(*arg)->shape.arrow_values)
		return;
	to = (*arg)->shape;
	to.arrow_values = false;
	c = vexec_batch_alloc(kc->work, sizeof(VexecVec));
	*c = **arg;
	if (!vexec_vec_convert(kc->work, c, &to))
		elog(ERROR, "vexec: a temporal column could not return to PostgreSQL's epoch");
	*arg = c;
}

/* Mark row i of the result NULL. */
static void
set_null(VexecKernelCall *kc, int i)
{
	VexecVec   *r = kc->result;

	if (r->validity == NULL)
		r->validity = vexec_bitmap_alloc(kc->work, kc->nrows, true);
	vexec_bit_clear(r->validity, i);
}

/* ---- casts ---- */

static void
date_to_ts(VexecKernelCall *kc)
{
	const VexecVec *v = kc->args[0];
	Timestamp  *out = kc->result->values;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		DateADT		d = ((const DateADT *) v->values)[vexec_arg_row(v, i)];

		/* Same epoch and lower bound. Check before multiplying the days. */
		if (DATE_IS_NOBEGIN(d))
			TIMESTAMP_NOBEGIN(out[i]);
		else if (DATE_IS_NOEND(d))
			TIMESTAMP_NOEND(out[i]);
		else if (unlikely(d >= TIMESTAMP_END_JULIAN - POSTGRES_EPOCH_JDATE ||
						  d < DATETIME_MIN_JULIAN - POSTGRES_EPOCH_JDATE))
			vexec_fail(kc, i);
		else
			out[i] = d * USECS_PER_DAY;
	}
}

/* W43: to_timestamp(float8) as float8_timestamptz() makes it, its errors' rows marked */
static void
float8_to_ts(VexecKernelCall *kc)
{
	const VexecVec *v = kc->args[0];
	TimestampTz *out = kc->result->values;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		float8		s = ((const float8 *) v->values)[vexec_arg_row(v, i)];

		if (isnan(s))
		{
			vexec_fail(kc, i);
			continue;
		}
		if (isinf(s))
		{
			if (s < 0)
				TIMESTAMP_NOBEGIN(out[i]);
			else
				TIMESTAMP_NOEND(out[i]);
			continue;
		}
		if (s < (float8) SECS_PER_DAY * (DATETIME_MIN_JULIAN - UNIX_EPOCH_JDATE) ||
			s >= (float8) SECS_PER_DAY * (TIMESTAMP_END_JULIAN - UNIX_EPOCH_JDATE))
		{
			vexec_fail(kc, i);
			continue;
		}
		s -= ((POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * SECS_PER_DAY);
		s = rint(s * USECS_PER_SEC);
		out[i] = (TimestampTz) s;
		if (!IS_VALID_TIMESTAMP(out[i]))
			vexec_fail(kc, i);
	}
}

/*
 * The day part of timestamp2tm() without the calendar or clock fields.
 * Even INT64_MAX microseconds is less than 107 million days.  C division
 * truncates towards zero, so move negative values one microsecond towards
 * zero before subtracting a day.  This keeps exact midnights unchanged.
 */
static inline DateADT
timestamp_day(Timestamp t)
{
	int			negative = t < 0;

	return (DateADT) ((t + negative) / USECS_PER_DAY - negative);
}

static void
ts_to_date(VexecKernelCall *kc)
{
	const VexecVec *v = kc->args[0];
	DateADT    *out = kc->result->values;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		Timestamp	t = ((const Timestamp *) v->values)[vexec_arg_row(v, i)];

		if (TIMESTAMP_IS_NOBEGIN(t))
			DATE_NOBEGIN(out[i]);
		else if (TIMESTAMP_IS_NOEND(t))
			DATE_NOEND(out[i]);
		else if (unlikely(t < MIN_TIMESTAMP))
			vexec_fail(kc, i);
		else
			out[i] = timestamp_day(t);
	}
}

/* ---- fields ---- */

/*
 * Gregorian years repeat every 400 years. Keep the January offsets of
 * one cycle and two month/day calendars instead of one entry per day
 * of the cycle. Build them once per backend, on first calendar use.
 */
#define DAYS_PER_CYCLE 146097
static uint32 year_start[401];
static struct
{
	uint8		month;
	uint8		day;
} month_day[2][366];

static void
init_calendar(void)
{
	if (year_start[400] != 0)
		return;
	for (int leap = 0; leap <= 1; leap++)
	{
		int			i = 0;

		for (int m = 1; m <= MONTHS_PER_YEAR; m++)
			for (int d = 1; d <= day_tab[leap][m - 1]; d++, i++)
			{
				month_day[leap][i].month = m;
				month_day[leap][i].day = d;
			}
	}
	for (int y = 0; y <= 400; y++)
		year_start[y] = date2j(2000 + y, 1, 1) - POSTGRES_EPOCH_JDATE;
	Assert(year_start[400] == DAYS_PER_CYCLE);
}

/* extract_date()'s and timestamp_part_common()'s year-based fields. */
static int64
year_field(int val, int julian)
{
	uint32		days,
				day,
				y,
				doy;
	int			year;
	bool		leap;

	/* Julian day zero was a Monday. A week's Thursday determines its
	 * ISO year, and its ordinal among Thursdays is the week number.
	 * Both finite date limits leave room for the shift within int. */
	if (val == DTK_ISOYEAR || val == DTK_WEEK)
		julian += 3 - julian % 7;

	/* Start 17 cycles before 2000 so even Julian day zero has a
	 * nonnegative offset. The last finite date still fits uint32. */
	days = (uint32) julian + (17 * DAYS_PER_CYCLE - POSTGRES_EPOCH_JDATE);
	day = days % DAYS_PER_CYCLE;
	/* Ignoring at most 97 leap days overestimates the year by at most
	 * one. The final January offset covers an initial estimate of 400. */
	y = day / 365;
	y -= day < year_start[y];
	year = (int) (days / DAYS_PER_CYCLE * 400 + y) + (2000 - 17 * 400);
	doy = day - year_start[y];
	leap = year_start[y + 1] - year_start[y] == 366;
	switch (val)
	{
		case DTK_WEEK:
			return doy / 7 + 1;
		case DTK_ISOYEAR:
		case DTK_YEAR:
			return year > 0 ? year : year - 1;	/* no year 0 */
		case DTK_DECADE:
			return year >= 0 ? year / 10 : -((8 - (year - 1)) / 10);
		case DTK_CENTURY:
			return year > 0 ? (year + 99) / 100 : -((99 - (year - 1)) / 100);
		case DTK_MILLENNIUM:
			return year > 0 ? (year + 999) / 1000 : -((999 - (year - 1)) / 1000);
		case DTK_QUARTER:
			return (month_day[leap][doy].month - 1) / 3 + 1;
		case DTK_MONTH:
			return month_day[leap][doy].month;
		case DTK_DAY:
			return month_day[leap][doy].day;
		case DTK_DOY:
			return doy + 1;
	}
	return 0;
}

static inline int64
calendar_field(int val, int julian)
{
	/* Finite inputs have nonnegative Julian days. Shift the Monday
	 * origin before the remainder for Sunday zero, after it for ISO. */
	if (val == DTK_DOW)
		return ((uint32) julian + 1) % 7;
	if (val == DTK_ISODOW)
		return (uint32) julian % 7 + 1;
	return year_field(val, julian);
}

/* A growing field: an infinite date or timestamp gives an infinity. */
static bool
field_grows(int val)
{
	switch (val)
	{
		case DTK_YEAR:
		case DTK_DECADE:
		case DTK_CENTURY:
		case DTK_MILLENNIUM:
		case DTK_JULIAN:
		case DTK_ISOYEAR:
		case DTK_EPOCH:
			return true;
	}
	return false;
}

static void
extract_date(VexecKernelCall *kc)
{
	const DtField *f = kc->call->extra;
	const VexecVec *v = kc->args[1];
	int64	   *out = kc->result->values;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		DateADT		d = ((const DateADT *) v->values)[vexec_arg_row(v, i)];

		if (DATE_NOT_FINITE(d))
		{
			if (field_grows(f->val))
				vexec_fail(kc, i);	/* an infinity: PostgreSQL's evaluator */
			else
				set_null(kc, i);
			continue;
		}
		if (f->val == DTK_JULIAN)
		{
			out[i] = (int64) d + POSTGRES_EPOCH_JDATE;
			continue;
		}
		if (f->val == DTK_EPOCH)
		{
			out[i] = ((int64) d + POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * SECS_PER_DAY;
			continue;
		}
		out[i] = calendar_field(f->val, d + POSTGRES_EPOCH_JDATE);
	}
}

/*
 * The epoch field needs only a change of origin and, for date_part,
 * scale. Match timestamp_part_common's order of conversion near the
 * int64 limit. Numeric results outside the scaled layout go to fmgr.
 */
static void
extract_epoch(VexecKernelCall *kc)
{
	const DtField *f = kc->call->extra;
	const VexecVec *v = kc->args[1];
	const Timestamp epoch = (UNIX_EPOCH_JDATE - POSTGRES_EPOCH_JDATE) * USECS_PER_DAY;

	if (f->kind == DT_DATE_PART_TS)
	{
		float8	   *out = kc->result->values;

		VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
		{
			Timestamp	t = ((const Timestamp *) v->values)[vexec_arg_row(v, i)];

			if (TIMESTAMP_NOT_FINITE(t))
				out[i] = TIMESTAMP_IS_NOBEGIN(t) ? -get_float8_infinity() : get_float8_infinity();
			else if (unlikely(t >= PG_INT64_MAX + epoch))
				out[i] = ((float8) t - epoch) / 1000000.0;
			else
				out[i] = (t - epoch) / 1000000.0;
		}
	}
	else
	{
		int64	   *out = kc->result->values;

		VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
		{
			Timestamp	t = ((const Timestamp *) v->values)[vexec_arg_row(v, i)];

			if (unlikely(TIMESTAMP_NOT_FINITE(t) || t >= PG_INT64_MAX + epoch))
				vexec_fail(kc, i);
			else
				out[i] = t - epoch;
		}
	}
}

/*
 * MIN_TIMESTAMP is midnight on Julian day zero. Count microseconds
 * from there so the remainder is nonnegative even before 2000. The
 * difference fits uint64 across the timestamp range, but not int64.
 * Each enclosing unit divides a day for timestamps and UTC.
 */
static inline uint64
clock_offset(Timestamp t, uint64 unit)
{
	return ((uint64) t - (uint64) MIN_TIMESTAMP) % unit;
}

static void
extract_ts(VexecKernelCall *kc)
{
	const DtField *f = kc->call->extra;
	const VexecVec *v = kc->args[1];
	bool		as_float = f->kind == DT_DATE_PART_TS;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		Timestamp	t = ((const Timestamp *) v->values)[vexec_arg_row(v, i)];
		int64		ir = 0;
		float8		fr = 0;
		bool		have_float = false;

		if (TIMESTAMP_NOT_FINITE(t))
		{
			if (!field_grows(f->val))
				set_null(kc, i);
			else if (as_float)
				((float8 *) kc->result->values)[i] =
					TIMESTAMP_IS_NOBEGIN(t) ? -get_float8_infinity() : get_float8_infinity();
			else
				vexec_fail(kc, i);	/* an infinity: PostgreSQL's evaluator */
			continue;
		}
		/* As in timestamp2tm(), reject negative Julian days. */
		if (unlikely(t < MIN_TIMESTAMP))
		{
			vexec_fail(kc, i);	/* "timestamp out of range" */
			continue;
		}
		switch (f->val)
		{
			case DTK_HOUR:
				ir = clock_offset(t, USECS_PER_DAY) / USECS_PER_HOUR;
				break;
			case DTK_MINUTE:
				ir = clock_offset(t, USECS_PER_HOUR) / USECS_PER_MINUTE;
				break;
			case DTK_MICROSEC:
			case DTK_MILLISEC:
			case DTK_SECOND:
				ir = clock_offset(t, USECS_PER_MINUTE);
				if (as_float && f->val != DTK_MICROSEC)
				{
					/* Preserve timestamp_part_common's FP rounding. */
					int64		sec = ir / USECS_PER_SEC;
					int64		us = ir % USECS_PER_SEC;

					fr = f->val == DTK_SECOND ? sec + us / 1000000.0 :
						sec * 1000.0 + us / 1000.0;
					have_float = true;
				}
				break;
			default:
				ir = calendar_field(f->val, timestamp_day(t) + POSTGRES_EPOCH_JDATE);
				break;
		}
		if (as_float)
			((float8 *) kc->result->values)[i] = have_float ? fr : (float8) ir;
		else
			((int64 *) kc->result->values)[i] = ir;
	}
}

/*
 * A batch of timestamps often belongs to one calendar year. Compute the
 * first active timestamp's January-to-January interval, then use two
 * comparisons for rows in that interval. A small sample avoids this path
 * on dispersed batches; the other rows use the ordinary calendar calculation.
 */
static void
date_part_year(VexecKernelCall *kc)
{
	const VexecVec *v = kc->args[1];
	const Timestamp *values = v->values;
	float8	   *out = kc->result->values;
	int			first = vexec_bits_next(kc->active, kc->nrows, 0);
	Timestamp	start,
				end,
				t;
	int			year,
				astronomical;
	int			tested = 0,
				matched = 0;
	int128		lo,
				hi;

	if (first < 0)
		return;
	t = values[vexec_arg_row(v, first)];
	if (kc->nrows < 32 || !IS_VALID_TIMESTAMP(t))
	{
		extract_ts(kc);
		return;
	}
	year = (int) year_field(DTK_YEAR, timestamp_day(t) + POSTGRES_EPOCH_JDATE);
	astronomical = year > 0 ? year : year + 1;
	/* The first and last calendar years extend past the timestamp range. */
	lo = (int128) (date2j(astronomical, 1, 1) - POSTGRES_EPOCH_JDATE) * USECS_PER_DAY;
	hi = (int128) (date2j(astronomical + 1, 1, 1) - POSTGRES_EPOCH_JDATE) * USECS_PER_DAY;
	start = (Timestamp) Max(lo, (int128) MIN_TIMESTAMP);
	end = (Timestamp) Min(hi, (int128) END_TIMESTAMP);
	for (int i = first; i >= 0 && tested < 16;
		 i = vexec_bits_next(kc->active, kc->nrows, i + 1))
	{
		t = values[vexec_arg_row(v, i)];
		matched += t >= start && t < end;
		tested++;
	}
	if (tested < 8 || matched * 2 < tested)
	{
		extract_ts(kc);
		return;
	}
	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		t = values[vexec_arg_row(v, i)];
		if (likely(t >= start && t < end))
			out[i] = (float8) year;
		else if (TIMESTAMP_NOT_FINITE(t))
			out[i] = TIMESTAMP_IS_NOBEGIN(t) ? -get_float8_infinity() : get_float8_infinity();
		else if (unlikely(t < MIN_TIMESTAMP))
			vexec_fail(kc, i);
		else
			out[i] = (float8) year_field(DTK_YEAR, timestamp_day(t) + POSTGRES_EPOCH_JDATE);
	}
}

/*
 * The field of an extract or date_part, decoded as the function decodes it,
 * or false: not a constant, or a field these kernels do not compute.
 */
static bool
field_bind(VexecExpr *call, const void *info)
{
	const DtInfo *di = info;
	List	   *args = ((FuncExpr *) call->expr)->args;
	Const	   *c;
	text	   *units;
	char	   *lowunits;
	DtField    *f;
	int			type;
	int			val;

	if (call->kind != VE_CALL || !IsA(call->expr, FuncExpr) || list_length(args) != 2)
		return false;
	if (!IsA(linitial(args), Const) || ((Const *) linitial(args))->constisnull)
		return false;
	if (di->utc && !vexec_session_utc())
		return false;
	c = linitial_node(Const, args);
	units = DatumGetTextPP(c->constvalue);
	lowunits = downcase_truncate_identifier(VARDATA_ANY(units), VARSIZE_ANY_EXHDR(units), false);
	type = DecodeUnits(0, lowunits, &val);
	if (type == UNKNOWN_FIELD)
		type = DecodeSpecial(0, lowunits, &val);

	f = palloc0(sizeof(DtField));
	f->kind = di->kind;
	f->fn = di->kind == DT_EXTRACT_DATE ? extract_date : extract_ts;
	f->val = val;
	if (type == RESERV)
	{
		if (val != DTK_EPOCH)
			return false;
		if (di->kind != DT_EXTRACT_DATE)
			f->fn = extract_epoch;
		f->scale = di->kind == DT_EXTRACT_TS ? 6 : 0;
	}
	else if (type == UNITS)
	{
		switch (val)
		{
			case DTK_DAY:
			case DTK_MONTH:
			case DTK_QUARTER:
			case DTK_YEAR:
			case DTK_DECADE:
			case DTK_CENTURY:
			case DTK_MILLENNIUM:
			case DTK_DOY:
			case DTK_WEEK:
			case DTK_ISOYEAR:
				init_calendar();
				break;
			case DTK_DOW:
			case DTK_ISODOW:
				break;
			case DTK_JULIAN:
				/* a date's is an integer; a timestamp's has a fraction */
				if (di->kind != DT_EXTRACT_DATE)
					return false;
				break;
			case DTK_MICROSEC:
			case DTK_MILLISEC:
			case DTK_SECOND:
			case DTK_MINUTE:
			case DTK_HOUR:
				if (di->kind == DT_EXTRACT_DATE)
					return false;	/* "not supported for type date" */
				f->scale = val == DTK_SECOND ? 6 : val == DTK_MILLISEC ? 3 : 0;
				break;
			default:
				return false;
		}
	}
	else
		return false;
	if (f->kind == DT_DATE_PART_TS && f->val == DTK_YEAR)
		f->fn = date_part_year;
	call->extra = f;
	return true;
}

static bool
dt_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *v)
{
	const DtInfo *info = kc->call->extra;
	int			k = kc->call->nargs == 2 ? ((const DtField *) kc->call->extra)->kind : info->kind;

	memset(&v->result, 0, sizeof(VexecShape));
	switch (k)
	{
		case DT_DATE_TO_TS:
			pg_epoch(kc, &args[0]);
			v->result.layout = VEXEC_FIXED;
			v->result.width = v->result.stride = 8;
			v->fn = date_to_ts;
			return true;
		case DT_TS_TO_DATE:
			pg_epoch(kc, &args[0]);
			v->result.layout = VEXEC_FIXED;
			v->result.width = v->result.stride = 4;
			v->fn = ts_to_date;
			return true;
		case DT_FLOAT8_TO_TS:
			v->result.layout = VEXEC_FIXED;
			v->result.width = v->result.stride = 8;
			v->fn = float8_to_ts;
			return true;
		default:
			{
				const DtField *f = kc->call->extra;

				pg_epoch(kc, &args[1]);
				v->result.layout = k == DT_EXTRACT_DATE || k == DT_EXTRACT_TS ?
					VEXEC_SCALED : VEXEC_FIXED;
				v->result.width = v->result.stride = 8;
				v->result.scale = f->scale;
				v->fn = f->fn;
				return true;
			}
	}
}

/* ---- date_trunc ---- */

/*
 * date_trunc(unit, timestamp) for a unit of a day or less: the timestamp
 * less its remainder modulo the unit, the remainder taken upward as
 * timestamp2tm() takes a time of day, from 0 (timestamp.c:4690-4835, which
 * zeroes the fields below the unit); an infinity unchanged, as it returns
 * one.  Days are of the same length in a timestamp without time zone, and
 * both epochs begin one, so the remainder is the fields' sum.  The calendar's
 * units -- week, month and up -- keep PostgreSQL's function.
 */
static pg_always_inline void
trunc_ts(VexecKernelCall *kc, int64 u)
{
	const VexecVec *v = kc->args[1];
	Timestamp  *out = kc->result->values;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		Timestamp	t = ((const Timestamp *) v->values)[vexec_arg_row(v, i)];
		int64		r;

		if (TIMESTAMP_NOT_FINITE(t))
		{
			out[i] = t;
			continue;
		}
		r = t % u;
		if (r < 0)
			r += u;
		out[i] = t - r;
	}
}

/* Give the compiler a constant divisor for each bound unit. */
#define DEFINE_TRUNC(name, unit) \
static void \
name(VexecKernelCall *kc) \
{ \
	trunc_ts(kc, unit); \
}

DEFINE_TRUNC(trunc_day, USECS_PER_DAY)
DEFINE_TRUNC(trunc_hour, USECS_PER_HOUR)
DEFINE_TRUNC(trunc_minute, USECS_PER_MINUTE)
DEFINE_TRUNC(trunc_second, USECS_PER_SEC)
DEFINE_TRUNC(trunc_millisecond, 1000)
DEFINE_TRUNC(trunc_microsecond, 1)

static bool
trunc_bind(VexecExpr *call, const void *info)
{
	List	   *args = ((FuncExpr *) call->expr)->args;
	Const	   *c;
	text	   *units;
	char	   *lowunits;
	DtField    *f;
	int			val;

	if (call->kind != VE_CALL || !IsA(call->expr, FuncExpr) || list_length(args) != 2)
		return false;
	if (!IsA(linitial(args), Const) || ((Const *) linitial(args))->constisnull)
		return false;
	if (((const DtInfo *) info)->utc && !vexec_session_utc())
		return false;
	c = linitial_node(Const, args);
	units = DatumGetTextPP(c->constvalue);
	lowunits = downcase_truncate_identifier(VARDATA_ANY(units), VARSIZE_ANY_EXHDR(units), false);
	if (DecodeUnits(0, lowunits, &val) != UNITS)
		return false;
	f = palloc0(sizeof(DtField));
	f->kind = ((const DtInfo *) info)->kind;
	f->val = val;
	switch (val)
	{
		case DTK_DAY:
			f->fn = trunc_day;
			break;
		case DTK_HOUR:
			f->fn = trunc_hour;
			break;
		case DTK_MINUTE:
			f->fn = trunc_minute;
			break;
		case DTK_SECOND:
			f->fn = trunc_second;
			break;
		case DTK_MILLISEC:
			f->fn = trunc_millisecond;
			break;
		case DTK_MICROSEC:
			f->fn = trunc_microsecond;
			break;
		default:
			return false;
	}
	call->extra = f;
	return true;
}

static bool
cast_bind(VexecExpr *call, const void *info)
{
	call->extra = (void *) info;
	return call->kind == VE_CALL;
}

static const VexecKernelDef dt_cast_def = {"date cast", true, cast_bind, dt_variant};
static const VexecKernelDef dt_field_def = {"date field", true, field_bind, dt_variant};
static const VexecKernelDef dt_trunc_def = {"date_trunc", false, trunc_bind, dt_variant};

static const DtInfo info_date_to_ts = {DT_DATE_TO_TS};
static const DtInfo info_ts_to_date = {DT_TS_TO_DATE};
static const DtInfo info_extract_date = {DT_EXTRACT_DATE};
static const DtInfo info_extract_ts = {DT_EXTRACT_TS};
static const DtInfo info_date_part_ts = {DT_DATE_PART_TS};
static const DtInfo info_trunc_ts = {DT_TRUNC_TS};
static const DtInfo info_float8_to_ts = {DT_FLOAT8_TO_TS};
static const DtInfo info_extract_tstz = {DT_EXTRACT_TS, true};
static const DtInfo info_trunc_tstz = {DT_TRUNC_TS, true};

void
vexec_kernels_datetime(void (*add) (Oid, const VexecKernelDef *, const void *))
{
	add(F_TIMESTAMP_DATE, &dt_cast_def, &info_date_to_ts);
	add(F_DATE_TIMESTAMP, &dt_cast_def, &info_ts_to_date);
	add(F_EXTRACT_TEXT_DATE, &dt_field_def, &info_extract_date);
	add(F_EXTRACT_TEXT_TIMESTAMP, &dt_field_def, &info_extract_ts);
	add(F_DATE_PART_TEXT_TIMESTAMP, &dt_field_def, &info_date_part_ts);
	add(F_DATE_TRUNC_TEXT_TIMESTAMP, &dt_trunc_def, &info_trunc_ts);
	/* W43 (§3.35) */
	add(F_TO_TIMESTAMP_FLOAT8, &dt_cast_def, &info_float8_to_ts);
	add(F_EXTRACT_TEXT_TIMESTAMPTZ, &dt_field_def, &info_extract_tstz);
	add(F_DATE_TRUNC_TEXT_TIMESTAMPTZ, &dt_trunc_def, &info_trunc_tstz);
}
