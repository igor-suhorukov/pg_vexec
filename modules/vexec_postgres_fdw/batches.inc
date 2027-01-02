/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Inside the wrapper translation unit. All cursor and transaction work
 * remains on the FDW's connection, including rescan and cancellation. */
#include "vexec_fdw_writer.h"
#include "port/pg_bswap.h"

static bool
binary_column(Oid type)
{
	switch (type)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case OIDOID:
		case FLOAT4OID:
		case FLOAT8OID:
		case BOOLOID:
		case DATEOID:
		case TIMESTAMPOID:
		case TIMESTAMPTZOID:
			return true;
		default:
			return false;
	}
}

static Datum
binary_value(PGresult *result, int row, int col, int len)
{
	const char *p = PQgetvalue(result, row, col);
	uint16		small;
	uint32		word;
	uint64		wide;

	if (PQgetlength(result, row, col) != len)
		elog(ERROR, "invalid binary foreign value");
	switch (len)
	{
		case 1:
			return BoolGetDatum(*p != 0);
		case 2:
			memcpy(&small, p, 2);
			return Int16GetDatum((int16) pg_ntoh16(small));
		case 4:
			memcpy(&word, p, 4);
			return UInt32GetDatum(pg_ntoh32(word));
		case 8:
			memcpy(&wide, p, 8);
			return UInt64GetDatum(pg_ntoh64(wide));
		default:
			elog(ERROR, "unexpected binary field width");
	}
}

static int
postgres_batches(ForeignScanState *scan, int room, int ncols,
				 const VexecFdwRequest *req, VexecSourceBatch *out)
{
	PgFdwScanState *s = scan->fdw_state;
	TupleDesc	desc;
	PGresult   *result;
	char		sql[80];
	int			want;
	int			rows;
	bool		binary;
	bool		compatible;
	int			field = 0;
	int		   *attrs;

	if (!s || !s->rel || s->async_capable)
		return -1;
	desc = RelationGetDescr(s->rel);
	attrs = palloc_array(int, Max(1, list_length(s->retrieved_attrs)));
	foreach_int(attnum, s->retrieved_attrs)
	{
		if (attnum <= 0 || attnum > desc->natts)
			return -1;
		attrs[field++] = attnum - 1;
	}
	for (int i = 0; i < ncols; i++)
	{
		if (!list_member_int(s->retrieved_attrs, req[i].attnum))
			return -1;
		vexec_fdw_allocate(&out->columns[i], TupleDescAttr(desc, req[i].attnum - 1),
						   room, req[i].layouts);
	}
	if (!s->cursor_exists)
		create_cursor(scan);
	if (s->eof_reached)
		return 0;
	want = Min(room, s->fetch_size);
	snprintf(sql, sizeof(sql), "FETCH %d FROM c%u", want, s->cursor_number);
	/* Learn remote types from the first text fetch of each cursor. Foreign
	 * table declarations can legally differ from the server's types. */
	binary = s->fetch_ct_2 && s->vexec_binary && !s->conn_state->pendingAreq;
	if (binary)
	{
		if (!PQsendQueryParams(s->conn, sql, 0, NULL, NULL, NULL, NULL, 1))
			pgfdw_report_error(NULL, s->conn, sql);
		result = pgfdw_get_result(s->conn);
	}
	else
		result = pgfdw_exec_query(s->conn, sql, s->conn_state);
	if (PQresultStatus(result) != PGRES_TUPLES_OK)
		pgfdw_report_error(result, s->conn, s->query);
	rows = PQntuples(result);
	compatible = field > 0;
	if (field && field != PQnfields(result))
		elog(ERROR, "unexpected foreign result width");
	for (int j = 0; j < field; j++)
	{
		Oid			type = TupleDescAttr(desc, attrs[j])->atttypid;

		compatible &= binary_column(type) && PQftype(result->res, j) == type &&
			TupleDescAttr(desc, attrs[j])->atttypmod < 0;
	}
	if (binary && !compatible)
		elog(ERROR, "remote binary column type changed");
	for (int i = 0; i < rows; i++)
	{
		for (int j = 0; j < field; j++)
		{
			int			k = attrs[j];
			Form_pg_attribute a = TupleDescAttr(desc, k);
			bool		null = PQgetisnull(result, i, j);
			Datum		value;

			if (!binary)
				value = InputFunctionCall(&s->attinmeta->attinfuncs[k],
										  null ? NULL : PQgetvalue(result, i, j),
										  s->attinmeta->attioparams[k],
										  s->attinmeta->atttypmods[k]);
			else if (!null)
				value = binary_value(result, i, j, a->attlen);
			if (!null)
				for (int c = 0; c < ncols; c++)
					if (req[c].attnum == k + 1)
						vexec_fdw_write(&out->columns[c], a, i, value, false);
		}
	}
	PQclear(result);
	s->vexec_binary = compatible;
	/* We keep no tuple cache. Force the wrapper to rewind on any rescan. */
	s->fetch_ct_2 = 2;
	s->eof_reached = rows < want;
	return rows;
}

static const VexecFdwRoutineV2 pg_batch_reader = {
	sizeof(pg_batch_reader), postgresIterateForeignScan, postgres_batches, true
};
