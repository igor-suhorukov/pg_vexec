/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_FDW_COPY_H
#define VEXEC_FDW_COPY_H

#include "commands/copyfrom_internal.h"
#include "catalog/pg_type_d.h"
#include "utils/rel.h"

/* The first row of a request goes through NextCopyFrom. For later rows
 * try only complete, plain records in COPY's verified input buffer.
 * Do not refill, run domain checks or invoke user-defined input functions.
 * On an ambiguous record or soft conversion failure leave the input
 * position untouched. Return the successful prefix and let NextCopyFrom
 * replay the record with its original SQLSTATE and COPY context when
 * (and only when) the consumer asks for the next row. */
static inline bool
vexec_copy_try_row(CopyFromState copy, Datum *values, bool *nulls)
{
	TupleDesc	desc = RelationGetDescr(copy->rel);
	CopyFormatOptions *opts = &copy->opts;
	char	   *start;
	char	   *end;
	char	   *field;
	ErrorSaveContext error = {T_ErrorSaveContext};

	if (opts->format != COPY_FORMAT_TEXT || copy->eol_type != EOL_NL ||
		opts->on_error != COPY_ON_ERROR_STOP || copy->num_defaults || opts->default_print ||
		(strchr(opts->null_print, '\\') && strcmp(opts->null_print, "\\N")) ||
		list_length(copy->attnumlist) != desc->natts ||
		INPUT_BUF_BYTES(copy) <= 0 || !desc->natts)
		return false;
	start = copy->input_buf + copy->input_buf_index;
	end = memchr(start, '\n', INPUT_BUF_BYTES(copy));
	if (!end || memchr(start, '\r', end - start))
		return false;
	field = pnstrdup(start, end - start);
	for (int i = 0; i < desc->natts; ++i)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i);
		char	   *next = strchr(field, opts->delim[0]);

		if ((next == NULL) != (i == desc->natts - 1) || a->attisdropped ||
			(a->atttypid != INT2OID && a->atttypid != INT4OID && a->atttypid != INT8OID &&
			 a->atttypid != BOOLOID && a->atttypid != TEXTOID))
			return false;
		if (next)
			*next++ = '\0';
		nulls[i] = strcmp(field, opts->null_print) == 0;
		if (!nulls[i] && strchr(field, '\\'))
			return false;
		if (copy->convert_select_flags && !copy->convert_select_flags[i])
			nulls[i] = true;
		if (!nulls[i] &&
			!InputFunctionCallSafe(&copy->in_functions[i], field, copy->typioparams[i],
									a->atttypmod, (Node *) &error, &values[i]))
			return false;
		field = next;
	}
	copy->input_buf_index += end - start + 1;
	copy->cur_lineno++;
	return true;
}
#endif
