/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "pgvexec.h"
#include "parquet_api.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef PG_PLUGIN_DIR
#define PG_PLUGIN_DIR "/usr/local/pgsql/lib"
#endif

struct ParquetResult {
    Shell *shell; const PgvParquetAPI *api; void *writer;
    FILE *out; char *temporary, *destination;
};

static const PgvParquetAPI *load_api(Shell *s)
{
    static void *library;
    static const PgvParquetAPI *api;
    if (api) return api;
    const char *override=getenv("PGVEXEC_PARQUET_LIBRARY");
    char *local=NULL;
    if (s->program_path) {
        char *dir=duplicate(s->program_path), *slash=strrchr(dir,'/');
        if (slash) { *slash=0; local=format("%s/pgvexec_parquet.so",dir); }
        free(dir);
    }
    if (override && *override) library=dlopen(override,RTLD_NOW|RTLD_LOCAL);
    else {
        if (local) library=dlopen(local,RTLD_NOW|RTLD_LOCAL);
        if (!library) library=dlopen(PG_PLUGIN_DIR "/pgvexec_parquet.so",RTLD_NOW|RTLD_LOCAL);
    }
    free(local);
    if (!library) { report(s,"Parquet output needs pgvexec_parquet.so (build cli with Arrow/Parquet development libraries): %s",dlerror()); return NULL; }
    const PgvParquetAPI *(*get_api)(void)=NULL;
    void *symbol=dlsym(library,"pgvexec_parquet_api");
    memcpy(&get_api,&symbol,sizeof(get_api));
    if (!get_api || !(api=get_api()) || api->version!=PGVEXEC_PARQUET_ABI) {
        report(s,"incompatible Parquet output library"); api=NULL; dlclose(library); library=NULL;
    }
    return api;
}

ParquetResult *parquet_begin(Shell *s, PGresult *q)
{
    if (s->parquet_results++) { report(s,"Parquet output accepts one result set per invocation"); return NULL; }
    const PgvParquetAPI *api=load_api(s);
    if (!api) return NULL;
    ParquetResult *v=allocate(sizeof(*v)); v->shell=s; v->api=api; v->out=s->out;
    if (s->parquet_path && strcmp(s->parquet_path,"-")) {
        v->destination=duplicate(s->parquet_path);
        v->temporary=format("%s.pgvexec-XXXXXX",s->parquet_path);
        int fd=mkstemp(v->temporary);
        if (fd<0 || !(v->out=fdopen(fd,"wb"))) {
            if (fd>=0) close(fd);
            report(s,"cannot open Parquet destination: %s",strerror(errno)); parquet_end(v,false); return NULL;
        }
    }
    const char *error=NULL;
    v->writer=api->open(q,v->out,&error);
    if (!v->writer) { report(s,"Parquet export: %s",error?error:"writer initialization failed"); parquet_end(v,false); return NULL; }
    return v;
}

bool parquet_row(ParquetResult *v, PGresult *q, int row)
{
    const char *error=NULL;
    if (v->api->append(v->writer,q,row,&error)) return true;
    report(v->shell,"Parquet export: %s",error?error:"write failed");
    if (errno==EPIPE) interrupted=SIGPIPE;
    return false;
}

void parquet_end(ParquetResult *v, bool complete)
{
    if (!v) return;
    const char *error=NULL;
    if (v->writer && !v->api->close(v->writer,complete,&error)) {
        report(v->shell,"Parquet export: %s",error?error:"close failed"); complete=false;
        if (errno==EPIPE) interrupted=SIGPIPE;
    }
    if (v->temporary) {
        if (v->out && v->out!=v->shell->out && fclose(v->out)) { report(v->shell,"Parquet file close failed"); complete=false; }
        if (complete && rename(v->temporary,v->destination)) { report(v->shell,"cannot publish Parquet file: %s",strerror(errno)); complete=false; }
        if (!complete) unlink(v->temporary);
    }
    free(v->temporary); free(v->destination); free(v);
}
