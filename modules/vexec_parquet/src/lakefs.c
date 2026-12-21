/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include "access/xact.h"
#include "common/string.h"
#include "mb/pg_wchar.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "vexec_parquet.h"

static char *api_url;
static char *api_token;
static char *api_access;
static char *api_secret;

typedef struct LakefsPin
{
	char	   *repo;
	char	   *ref;
	char	   *endpoint;
	vpq_lakefs	api;
	char		commit[65];
} LakefsPin;

static List *pins = NIL;

void
vpq_lakefs_init(void)
{
	const int	hidden = GUC_SUPERUSER_ONLY | GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE;

	DefineCustomStringVariable("vexec_parquet.lakefs_api_url",
							   "lakeFS API base URL including /api/v1.",
							   NULL, &api_url, "", PGC_SUSET, 0, NULL, NULL, NULL);
	DefineCustomStringVariable("vexec_parquet.lakefs_token",
							   "Bearer token for the lakeFS API.",
							   NULL, &api_token, "", PGC_SUSET, hidden, NULL, NULL, NULL);
	DefineCustomStringVariable("vexec_parquet.lakefs_access_key",
							   "Access key for lakeFS API basic authentication.",
							   NULL, &api_access, "", PGC_SUSET, hidden, NULL, NULL, NULL);
	DefineCustomStringVariable("vexec_parquet.lakefs_secret_key",
							   "Secret key for lakeFS API basic authentication.",
							   NULL, &api_secret, "", PGC_SUSET, hidden, NULL, NULL, NULL);
}

void
vpq_lakefs_xact_end(void)
{
	pins = NIL;
}

/* A repository commit spans tables. Never resolve a moving branch per file,
 * worker or statement. Workers receive the leader's immutable file paths. */
static const char *
pin_commit(const char *repo, const char *ref)
{
	ListCell   *lc;
	LakefsPin  *pin;
	vpq_lakefs	api = {api_url, api_token, api_access, api_secret};
	MemoryContext old;
	char		commit[65];

	foreach(lc, pins)
	{
		pin = lfirst(lc);
		if (strcmp(repo, pin->repo) != 0 || strcmp(ref, pin->ref) != 0)
			continue;
		if (strcmp(pin->endpoint, vpq_s3_endpoint) != 0 ||
			strcmp(pin->api.url, api_url) != 0 || strcmp(pin->api.token, api_token) != 0 ||
			strcmp(pin->api.access, api_access) != 0 || strcmp(pin->api.secret, api_secret) != 0)
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("cannot change the lakeFS endpoint or identity for a pinned reference")));
		return pin->commit;
	}
	VPQ_CHECK(vpq_lakefs_resolve(&api, repo, ref, commit), "resolving lakeFS reference");
	old = MemoryContextSwitchTo(TopTransactionContext);
	pin = palloc(sizeof(*pin));
	pin->repo = pstrdup(repo);
	pin->ref = pstrdup(ref);
	pin->endpoint = pstrdup(vpq_s3_endpoint);
	pin->api.url = pstrdup(api_url);
	pin->api.token = pstrdup(api_token);
	pin->api.access = pstrdup(api_access);
	pin->api.secret = pstrdup(api_secret);
	memcpy(pin->commit, commit, sizeof(commit));
	pins = lappend(pins, pin);
	MemoryContextSwitchTo(old);
	return pin->commit;
}

const char *
vpq_lakefs_location(const VpqOptions *opts)
{
	const char *start = opts->location + strlen("s3://");
	const char *path = strchr(start, '/');
	char	   *repo;

	if (!*vpq_s3_endpoint)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("set vexec_parquet.s3_endpoint to the lakeFS S3 gateway")));
	if (!path || !path[1] || strpbrk(path, "?#%\\") || strstr(path, "/../") ||
		strstr(path, "/./") || strstr(path, "//") || pg_str_endswith(path, "/.") || pg_str_endswith(path, "/.."))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("invalid lakeFS object path")));
	repo = pnstrdup(start, path - start);
	return psprintf("s3://%s/%s%s", repo, pin_commit(repo, opts->lakefs_ref), path);
}

/* Access to these functions is granted separately from table SELECT.
 * A pinned ref is retained across statements just as for a table scan. */
PG_FUNCTION_INFO_V1(vexec_parquet_lakefs_resolve);

Datum
vexec_parquet_lakefs_resolve(PG_FUNCTION_ARGS)
{
	const char *repo = text_to_cstring(PG_GETARG_TEXT_PP(0));
	const char *ref = text_to_cstring(PG_GETARG_TEXT_PP(1));

	vpq_engine_ready();
	PG_RETURN_TEXT_P(cstring_to_text(pin_commit(repo, ref)));
}

static Datum
lakefs_run(FunctionCallInfo fcinfo, vpq_lakefs_op op)
{
	vpq_lakefs	api = {api_url, api_token, api_access, api_secret};
	const char *repo = text_to_cstring(PG_GETARG_TEXT_PP(0));
	const char *first = text_to_cstring(PG_GETARG_TEXT_PP(1));
	const char *second = text_to_cstring(PG_GETARG_TEXT_PP(2));
	const char *after = op == VPQ_LAKEFS_DIFF ? text_to_cstring(PG_GETARG_TEXT_PP(3)) : "";
	int			parent = op == VPQ_LAKEFS_REVERT ? PG_GETARG_INT32(3) : 1;
	bool		uncertain = false;
	char	   *out = NULL;
	Datum		result = (Datum) 0;
	int			rc;

	if (op != VPQ_LAKEFS_DIFF && (XactReadOnly || IsTransactionBlock() || IsSubTransaction()))
		ereport(ERROR, (errcode(ERRCODE_ACTIVE_SQL_TRANSACTION),
						errmsg("run lakeFS mutations outside a transaction block in a writable session")));
	if (GetDatabaseEncoding() != PG_UTF8)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("lakeFS repository operations require UTF8")));
	vpq_engine_ready();
	rc = vpq_lakefs_run(&api, op, repo, first, second, after, parent, &out, &uncertain);
	if (rc != VPQ_OK && uncertain)
		ereport(ERROR, (errcode(ERRCODE_T_R_STATEMENT_COMPLETION_UNKNOWN),
						errmsg("lakeFS mutation outcome is unknown"),
						errhint("Check the repository before retrying.")));
	if (rc != VPQ_OK)
		vpq_engine_error(rc, "calling lakeFS API");
	PG_TRY();
	{
		if (op == VPQ_LAKEFS_DIFF)
		{
			pg_verify_mbstr(PG_UTF8, out, strlen(out), false);
			result = DirectFunctionCall1(jsonb_in, CStringGetDatum(out));
		}
		else if (op != VPQ_LAKEFS_REVERT)
			result = CStringGetTextDatum(out);
	}
	PG_FINALLY();
	{
		free(out);
	}
	PG_END_TRY();
	return result;
}

PG_FUNCTION_INFO_V1(vexec_parquet_lakefs_create_branch);

Datum
vexec_parquet_lakefs_create_branch(PG_FUNCTION_ARGS)
{
	return lakefs_run(fcinfo, VPQ_LAKEFS_BRANCH);
}

PG_FUNCTION_INFO_V1(vexec_parquet_lakefs_create_tag);

Datum
vexec_parquet_lakefs_create_tag(PG_FUNCTION_ARGS)
{
	return lakefs_run(fcinfo, VPQ_LAKEFS_TAG);
}

PG_FUNCTION_INFO_V1(vexec_parquet_lakefs_commit);

Datum
vexec_parquet_lakefs_commit(PG_FUNCTION_ARGS)
{
	return lakefs_run(fcinfo, VPQ_LAKEFS_COMMIT);
}

PG_FUNCTION_INFO_V1(vexec_parquet_lakefs_merge);

Datum
vexec_parquet_lakefs_merge(PG_FUNCTION_ARGS)
{
	return lakefs_run(fcinfo, VPQ_LAKEFS_MERGE);
}

PG_FUNCTION_INFO_V1(vexec_parquet_lakefs_revert);

Datum
vexec_parquet_lakefs_revert(PG_FUNCTION_ARGS)
{
	return lakefs_run(fcinfo, VPQ_LAKEFS_REVERT);
}

PG_FUNCTION_INFO_V1(vexec_parquet_lakefs_diff);

Datum
vexec_parquet_lakefs_diff(PG_FUNCTION_ARGS)
{
	return lakefs_run(fcinfo, VPQ_LAKEFS_DIFF);
}
