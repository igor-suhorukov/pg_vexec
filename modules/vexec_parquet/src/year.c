/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* For an attribute read only by date_part('year', timestamp), store the
 * January 1 day number and sparse exceptions. Give the ordinary evaluator
 * valid timestamps in the requested years, including on a scalar fallback.
 * Dense, nullable and non-finite chunks keep their ordinary reads. */
#include "postgres.h"

#include <sys/stat.h>

#include "miscadmin.h"
#include "common/int.h"
#include "utils/datetime.h"
#include "utils/timestamp.h"

#include "year.h"
#include "convert.h"

#define MAX_PATCHES 256

typedef struct YearPatch
{
	int32		row;
	int32		day;
} YearPatch;

typedef struct YearData
{
	int32		day;
	int32		count;
	YearPatch	patches[MAX_PATCHES];
} YearData;

struct VpqYear
{
	VexecSourceYear *request;
	VpqFileEntry *file;
	struct stat identity;
	char	   *key;
	int			rows;
	int			next;
	int64		start;
	int64		end;
	YearData	data;
};

static Size
data_size(int count)
{
	return offsetof(YearData, patches) + count * sizeof(YearPatch);
}

/* Arrow microseconds. Avoid crossing the representable range at either
 * epoch. PostgreSQL's ordinary timestamp path handles the boundary years. */
static bool
calendar_year(int64 us, int32 *day, int64 *lo, int64 *hi)
{
	struct pg_tm tm;
	fsec_t		fsec;
	int64		pg;
	int64		next;

	if (TIMESTAMP_NOT_FINITE(us) || pg_sub_s64_overflow(us, VPQ_EPOCH_USECS, &pg) ||
		!IS_VALID_TIMESTAMP(pg) || timestamp2tm(pg, NULL, &tm, &fsec, NULL, NULL))
		return false;
	*day = date2j(tm.tm_year, 1, 1) - POSTGRES_EPOCH_JDATE;
	next = date2j(tm.tm_year + 1, 1, 1) - POSTGRES_EPOCH_JDATE;
	return !pg_mul_s64_overflow(*day, USECS_PER_DAY, lo) && IS_VALID_TIMESTAMP(*lo) &&
		!pg_add_s64_overflow(*lo, VPQ_EPOCH_USECS, lo) &&
		!pg_mul_s64_overflow(next, USECS_PER_DAY, hi) &&
		!pg_add_s64_overflow(*hi, VPQ_EPOCH_USECS, hi);
}

VpqYear *
vpq_year_begin(VexecSourceYear *request, Relation rel, VpqFileEntry *file,
			   vpq_file *handle, int rg, int col, bool *skip)
{
	int64_t		nulls;
	bool		bounds;
	bool		exact_lo;
	bool		exact_hi;
	vpq_value	lo;
	vpq_value	hi;
	VpqYear    *y;
	struct stat *id;
	char	   *cached;
	Size		len;

	*skip = false;
	if (file->unit_rows[rg] > PG_INT32_MAX || !is_absolute_path(file->path))
		return NULL;
	y = palloc0(sizeof(*y));
	y->file = file;
	y->rows = file->unit_rows[rg];
	y->request = request;
	if (vpq_file_column_stats(handle, rg, col, &nulls, &bounds, &lo, &hi, &exact_lo, &exact_hi, NULL) &&
		nulls == 0 && bounds && exact_lo && exact_hi && lo.i <= hi.i &&
		calendar_year(lo.i, &y->data.day, &y->start, &y->end) && hi.i < y->end)
	{
		request->from_stats++;
		*skip = true;
		return y;
	}
	id = &y->identity;
	if (!vpq_enable_year_cache || !vpq_footers_enabled() || file->mtime < 0 ||
		stat(file->path, id) || !S_ISREG(id->st_mode) || id->st_size != file->size ||
		id->st_mtim.tv_sec != file->mtime / 1000000000 ||
		id->st_mtim.tv_nsec != file->mtime % 1000000000)
		return NULL;
	y->key = psprintf("\x01year %u %u %u %d %d %d " UINT64_FORMAT " " UINT64_FORMAT
					  " " INT64_FORMAT " %ld %s",
					  MyDatabaseId, GetUserId(), RelationGetRelid(rel), rg, col, y->rows,
					  (uint64) id->st_dev, (uint64) id->st_ino, (int64) id->st_ctim.tv_sec,
					  (long) id->st_ctim.tv_nsec, file->path);
	cached = vpq_footers_get(y->key, file->size, file->mtime, &len);
	if (cached && len >= data_size(0) && len <= sizeof(YearData))
	{
		memcpy(&y->data, cached, len);
		if (y->data.count >= 0 && y->data.count <= MAX_PATCHES && len == data_size(y->data.count))
		{
			request->hits++;
			request->exceptions += y->data.count;
			*skip = true;
			y->key = NULL;
		}
	}
	if (!*skip)
		y->data.count = 0;
	return y;
}

/* Called only in increasing physical order, after normal range validation. */
void
vpq_year_observe(VpqYear *y, const vpq_array *a, int64 offset, int n)
{
	const int64 *v = (const int64 *) a->values + offset;
	YearData   *data = &y->data;

	if (!y->key)
		return;
	if (a->null_count != 0 ||
		(!y->next && !calendar_year(v[n / 2], &data->day, &y->start, &y->end)))
	{
		y->key = NULL;
		return;
	}
	for (int i = 0; i < n; i++)
	{
		if (unlikely(v[i] < y->start || v[i] >= y->end))
		{
			int64		lo;
			int64		hi;

			if (data->count == MAX_PATCHES ||
				!calendar_year(v[i], &data->patches[data->count].day, &lo, &hi))
			{
				y->key = NULL;
				return;
			}
			data->patches[data->count++].row = y->next + i;
		}
	}
	y->next += n;
}

void
vpq_year_finish(VpqYear *y)
{
	struct stat st;
	struct stat *id = &y->identity;
	VpqFileEntry *f = y->file;

	if (!y->key || y->next != y->rows || stat(f->path, &st) ||
		st.st_dev != id->st_dev || st.st_ino != id->st_ino || st.st_size != id->st_size ||
		st.st_mtim.tv_sec != id->st_mtim.tv_sec || st.st_mtim.tv_nsec != id->st_mtim.tv_nsec ||
		st.st_ctim.tv_sec != id->st_ctim.tv_sec || st.st_ctim.tv_nsec != id->st_ctim.tv_nsec)
		return;
	vpq_footers_put(y->key, f->size, f->mtime, (char *) &y->data, data_size(y->data.count));
	y->request->built++;
	y->request->exceptions += y->data.count;
}

void
vpq_year_read(VpqYear *y, MemoryContext cxt, VexecColumn *out, int pos, int n)
{
	YearData   *data = &y->data;
	bool		flat = y->next < data->count && data->patches[y->next].row < pos + n;
	Timestamp  *values = MemoryContextAlloc(cxt, sizeof(Timestamp) * (flat ? n : 1));

	values[0] = data->day * USECS_PER_DAY;
	if (flat)
	{
		for (int i = 1; i < n; i++)
			values[i] = values[0];
		while (y->next < data->count && data->patches[y->next].row < pos + n)
		{
			YearPatch  *p = &data->patches[y->next++];

			values[p->row - pos] = p->day * USECS_PER_DAY;
		}
	}
	out->layout = VEXEC_FIXED;
	out->encoding = flat ? VEXEC_FLAT : VEXEC_CONST;
	out->width = out->stride = sizeof(Timestamp);
	out->values = values;
}
