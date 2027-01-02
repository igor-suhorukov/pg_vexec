/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Logical dataset lineage for statements that reach ExecutorFinish. */
#include "postgres.h"

#include "access/parallel.h"
#include "access/relation.h"
#include "commands/dbcommands.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/json.h"
#include "utils/lsyscache.h"
#include "utils/timestamp.h"

#include "vexec_parquet.h"

#define PRODUCER "https://github.com/igor-suhorukov/pg_vexec"
#define SPEC "https://openlineage.io/spec/"

static void
dataset(StringInfo buf, const char *ns, const char *name, int64 snapshot)
{
	if (buf->len)
		appendStringInfoChar(buf, ',');
	appendStringInfoString(buf, "{\"namespace\":");
	escape_json(buf, ns);
	appendStringInfoString(buf, ",\"name\":");
	escape_json(buf, name);
	if (snapshot >= 0)
		appendStringInfo(buf, ",\"facets\":{\"version\":{\"_producer\":\"" PRODUCER "\","
						 "\"_schemaURL\":\"" SPEC "facets/1-0-0/DatasetVersionDatasetFacet.json\","
						 "\"datasetVersion\":\"" INT64_FORMAT "\"}}", snapshot);
	appendStringInfoChar(buf, '}');
}

void
vpq_lineage(const PlannedStmt *stmt)
{
	List	   *reads = NIL;
	List	   *writes = NIL;
	ListCell   *lc;
	StringInfoData inputs;
	StringInfoData outputs;
	StringInfoData event;
	char	   *database;
	char	   *run;
	char	   *time;

	if (IsParallelWorker() || !stmt->permInfos)
		return;
	initStringInfo(&inputs);
	initStringInfo(&outputs);
	database = psprintf("%s/%s", vpq_lineage_namespace, get_database_name(MyDatabaseId));
	foreach(lc, stmt->permInfos)
	{
		RTEPermissionInfo *info = lfirst_node(RTEPermissionInfo, lc);
		Oid			oid = info->relid;
		bool		read = (info->requiredPerms & ACL_SELECT) && !list_member_oid(reads, oid);
		bool		write = (info->requiredPerms & (ACL_INSERT | ACL_UPDATE | ACL_DELETE)) &&
			!list_member_oid(writes, oid);
		Relation	rel;
		const char *ns = database;
		const char *name;
		int64		version = -1;

		if (!read && !write)
			continue;
		rel = try_relation_open(oid, NoLock);
		if (!rel)
			continue;
		name = quote_qualified_identifier(get_namespace_name(RelationGetNamespace(rel)),
										  RelationGetRelationName(rel));
		if (vpq_is_vpq_rel(rel))
		{
			VpqOptions	opts;

			vpq_relation_options(rel, &opts);
			if (opts.iceberg_table || opts.lakekeeper_table)
			{
				ns = psprintf("%s/%s/%s", vpq_lineage_namespace,
							  opts.iceberg_table ? "iceberg" : "generic", vpq_catalog_name);
				name = opts.location;
			}
			if (opts.iceberg)
				version = vpq_cached_snapshot(oid);
		}
		if (read)
		{
			dataset(&inputs, ns, name, version);
			reads = lappend_oid(reads, oid);
		}
		if (write)
		{
			/* Publication can still fail or roll back. The input snapshot
			 * must never be reported as a committed output version. */
			dataset(&outputs, ns, name, -1);
			writes = lappend_oid(writes, oid);
		}
		relation_close(rel, NoLock);
	}
	if (!inputs.len && !outputs.len)
		return;
	run = DatumGetCString(DirectFunctionCall1(uuid_out, DirectFunctionCall1(gen_random_uuid, 0)));
	time = JsonEncodeDateTime(NULL, TimestampTzGetDatum(GetCurrentTimestamp()), TIMESTAMPTZOID, NULL);
	initStringInfo(&event);
	appendStringInfo(&event, "{\"eventType\":\"COMPLETE\",\"eventTime\":\"%s\","
					 "\"producer\":\"" PRODUCER "\","
					 "\"schemaURL\":\"" SPEC "1-0-5/OpenLineage.json#/definitions/RunEvent\","
					 "\"run\":{\"runId\":\"%s\"},\"job\":{\"namespace\":", time, run);
	escape_json(&event, database);
	appendStringInfo(&event, ",\"name\":\"query." INT64_FORMAT "\"},\"inputs\":[%s],\"outputs\":[%s]}",
					 (int64) stmt->queryId, inputs.data, outputs.data);
	ereport(LOG_SERVER_ONLY,
			(errmsg("vexec_parquet lineage %s", event.data), errhidestmt(true), errhidecontext(true)));
}
