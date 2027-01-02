/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Validate the entire script and run the same parse trees through PostgreSQL's
 * utility machinery. Never split SQL on semicolons or execute unchecked text. */
#include "postgres.h"

#include "access/xact.h"
#include "catalog/pg_type_d.h"
#include "commands/defrem.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "parser/parse_func.h"
#include "parser/parser.h"
#include "tcop/utility.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/regproc.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(registry_create_ddl);

static void
prepare_function(Node *node, char *schema)
{
	CreateFunctionStmt *stmt;
	ListCell   *lc;

	if (!IsA(node, CreateFunctionStmt) || ((CreateFunctionStmt *) node)->is_procedure)
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						errmsg("Git DDL accepts only CREATE FUNCTION statements")));

	stmt = (CreateFunctionStmt *) node;
	if (list_length(stmt->funcname) == 1)
		stmt->funcname = lcons(makeString(schema), stmt->funcname);
	else if (list_length(stmt->funcname) != 2 ||
			 strcmp(strVal(linitial(stmt->funcname)), schema) != 0)
		ereport(ERROR, (errcode(ERRCODE_INVALID_SCHEMA_NAME),
						errmsg("Git DDL function must belong to the package schema")));

	/* A fresh schema has nothing to replace. Reject duplicates in the script. */
	stmt->replace = false;
	foreach(lc, stmt->options)
	{
		DefElem    *opt = lfirst_node(DefElem, lc);

		if (strcmp(opt->defname, "language") == 0)
		{
			const char *lang = defGetString(opt);

			if (strcmp(lang, "sql") != 0 && strcmp(lang, "plpgsql") != 0)
				ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
								errmsg("Git DDL requires LANGUAGE SQL or PLpgSQL")));
		}
		else if (strcmp(opt->defname, "support") == 0 ||
				 ((strcmp(opt->defname, "security") == 0 ||
				   strcmp(opt->defname, "leakproof") == 0) && defGetBoolean(opt)))
			ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
							errmsg("Git DDL disallows SECURITY DEFINER, LEAKPROOF and SUPPORT")));
	}
}

/* Preserve input signatures in script order for pg_dump and reverse removal. */
static Datum
function_signature(CreateFunctionStmt *stmt)
{
	ObjectWithArgs *identity = makeNode(ObjectWithArgs);
	ListCell   *lc;
	Oid			oid;

	identity->objname = stmt->funcname;
	foreach(lc, stmt->parameters)
	{
		FunctionParameter *param = lfirst_node(FunctionParameter, lc);

		if (param->mode != FUNC_PARAM_OUT && param->mode != FUNC_PARAM_TABLE)
			identity->objargs = lappend(identity->objargs, param->argType);
	}
	oid = LookupFuncWithArgs(OBJECT_FUNCTION, identity, false);
	return CStringGetTextDatum(format_procedure_qualified(oid));
}

Datum
registry_create_ddl(PG_FUNCTION_ARGS)
{
	char	   *script = text_to_cstring(PG_GETARG_TEXT_PP(0));
	char	   *schema = text_to_cstring(PG_GETARG_TEXT_PP(1));
	List	   *statements;
	ListCell   *lc;
	Datum	   *signatures;
	int			n = 0;

	if (!superuser())
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("registry installation requires superuser")));

	statements = raw_parser(script, RAW_PARSE_DEFAULT);
	if (statements == NIL)
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						errmsg("empty Git DDL script")));
	foreach(lc, statements)
		prepare_function(lfirst_node(RawStmt, lc)->stmt, schema);

	signatures = palloc(sizeof(Datum) * list_length(statements));
	foreach(lc, statements)
	{
		RawStmt    *raw = lfirst_node(RawStmt, lc);
		PlannedStmt *plan = makeNode(PlannedStmt);

		plan->commandType = CMD_UTILITY;
		plan->utilityStmt = raw->stmt;
		plan->stmt_location = raw->stmt_location;
		plan->stmt_len = raw->stmt_len;
#if PG_VERSION_NUM >= 190000
		plan->planOrigin = PLAN_STMT_INTERNAL;
#endif
		ProcessUtility(plan, script, false, PROCESS_UTILITY_QUERY,
					   NULL, NULL, None_Receiver, NULL);
		CommandCounterIncrement();
		signatures[n++] = function_signature((CreateFunctionStmt *) raw->stmt);
	}
	PG_RETURN_ARRAYTYPE_P(construct_array(signatures, n, TEXTOID, -1, false, TYPALIGN_INT));
}
