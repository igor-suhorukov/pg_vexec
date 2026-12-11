/* SPDX-License-Identifier: Apache-2.0 */
#include "pgvexec.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static bool add(Names *names, const char *name)
{
    size_t len = strlen(name);
    if (!len || len > 63 || !((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_')) goto invalid;
    for (size_t i=1; i<len; i++)
        if (!((name[i]>='a' && name[i]<='z') || (name[i]>='0' && name[i]<='9') || name[i]=='_' || name[i]=='-')) goto invalid;
    for (size_t i=0; i<names->count; i++) if (!strcmp(names->items[i],name)) return true;
    if (names->count >= 256) { fputs("pgvexec: too many extensions/libraries\n",stderr); return false; }
    char **next = realloc(names->items,(names->count+1)*sizeof(*next));
    if (!next) { perror("pgvexec: allocation"); exit(1); }
    names->items=next; names->items[names->count++]=duplicate(name);
    return true;
invalid:
    fprintf(stderr,"pgvexec: invalid extension/library name: %s (use lowercase letters, digits, _ or -; max 63 bytes)\n",name);
    return false;
}

bool extension_preload(Extensions *e, const char *name) { return add(&e->preload,name); }

bool extension_request(Extensions *e, const char *name)
{
    if (!strcmp(name,"pgvector")) name="vector";
    if (!strcmp(name,"vector") || !strcmp(name,"vexec_pgvector"))
        return add(&e->sql,"vector") && add(&e->sql,"vexec_pgvector") && add(&e->preload,"vexec_pgvector");
    if (!strcmp(name,"postgis") || !strcmp(name,"vexec_postgis"))
        return add(&e->sql,"postgis") && add(&e->sql,"vexec_postgis") && add(&e->preload,"vexec_postgis");
    return add(&e->sql,name);
}

bool extension_profile(Extensions *e, const char *profile)
{
    if (!strcmp(profile,"base")) return true;
    if (!strcmp(profile,"vector")) return extension_request(e,"vector");
    if (!strcmp(profile,"gis")) return extension_request(e,"postgis");
    if (!strcmp(profile,"ml")) return extension_request(e,"plpython3u");
    if (!strcmp(profile,"full")) return extension_request(e,"vector") && extension_request(e,"postgis") &&
        extension_request(e,"pg_trgm") && extension_request(e,"hstore") && extension_request(e,"pgcrypto");
    fprintf(stderr,"pgvexec: unknown profile: %s (expected base, vector, gis, ml or full)\n",profile);
    return false;
}

bool model_request(Extensions *e, const char *path)
{
    char *resolved=*path ? realpath(path,NULL) : NULL;
    struct stat st;
    if (!resolved || stat(resolved,&st) || !S_ISREG(st.st_mode) || access(resolved,R_OK)) {
        fprintf(stderr,"pgvexec: model must be a readable regular file: %s\n",path);
        free(resolved); return false;
    }
    if (strchr(resolved,'\n') || strchr(resolved,'\r')) {
        fputs("pgvexec: model path must not contain a newline\n",stderr);
        free(resolved); return false;
    }
    free(e->model); e->model=resolved;
    return true;
}

void extensions_free(Extensions *e)
{
    for (size_t i=0; i<e->sql.count; i++) free(e->sql.items[i]);
    for (size_t i=0; i<e->preload.count; i++) free(e->preload.items[i]);
    free(e->sql.items); free(e->preload.items); free(e->model); memset(e,0,sizeof(*e));
}

/* Query the selected PostgreSQL installation, rather than the build host's.
 * exec arguments and config names never pass through a shell. */
static char *pg_directory(Runtime *r, const char *option)
{
    int channel[2];
    if (pipe(channel)) { perror("pgvexec: pipe"); return NULL; }
    char *program=format("%s/pg_config",r->bindir);
    pid_t pid=fork();
    if (pid==0) {
        int in=open("/dev/null",O_RDONLY);
        if (in<0 || dup2(in,STDIN_FILENO)<0 || dup2(channel[1],STDOUT_FILENO)<0) _exit(126);
        close(in); close(channel[0]); close(channel[1]);
        signal(SIGINT,SIG_DFL); signal(SIGTERM,SIG_DFL);
        execl(program,program,option,(char *)NULL); _exit(127);
    }
    free(program); close(channel[1]);
    if (pid<0) { close(channel[0]); perror("pgvexec: fork pg_config"); return NULL; }
    char buffer[4096]; size_t used=0; bool ok=true;
    while (used<sizeof(buffer)-1) {
        ssize_t n=read(channel[0],buffer+used,sizeof(buffer)-1-used);
        if (n>0) used+=(size_t)n;
        else if (n<0 && errno==EINTR && !interrupted) continue;
        else { if (n<0) ok=false; break; }
    }
    close(channel[0]);
    int status=0;
    while (waitpid(pid,&status,0)<0) { if (errno!=EINTR) { ok=false; break; } }
    if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) || !used || used==sizeof(buffer)-1 || interrupted) {
        fprintf(stderr,"pgvexec: cannot query %s/pg_config %s\n",r->bindir,option); return NULL;
    }
    while (used && (buffer[used-1]=='\n' || buffer[used-1]=='\r')) used--;
    buffer[used]=0;
    return duplicate(buffer);
}

static bool load_config(Runtime *r)
{
    if (r->temporary) return true;
    char *path=format("%s/pgvexec.conf",r->root);
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    free(path);
    if (fd<0 && errno==ENOENT) return true; /* Older CLI workspace. */
    struct stat st;
    if (fd<0 || fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() || (st.st_mode&077) || st.st_size>65536) {
        if (fd>=0) close(fd);
        fputs("pgvexec: pgvexec.conf must be a regular owned file with permissions 0600 (max 64 KiB)\n",stderr); return false;
    }
    FILE *f=fdopen(fd,"r");
    if (!f) { close(fd); return false; }
    char line[8192];
    bool header=fgets(line,sizeof(line),f)!=NULL;
    bool version2=header && !strcmp(line,"pgvexec extensions 2\n");
    bool ok=header && (version2 || !strcmp(line,"pgvexec extensions 1\n"));
    while (ok && fgets(line,sizeof(line),f)) {
        char *nl=strchr(line,'\n');
        if (!nl) { ok=false; break; }
        *nl=0;
        if (!strncmp(line,"extension ",10)) ok=extension_request(&r->extensions,line+10);
        else if (!strncmp(line,"preload ",8)) ok=extension_preload(&r->extensions,line+8);
        else if (version2 && !strncmp(line,"model ",6) && line[6]=='/') {
            /* A command-line model can replace an artifact that was removed. */
            free(r->extensions.model); r->extensions.model=duplicate(line+6);
        }
        else ok=false;
    }
    if (ferror(f)) ok=false;
    fclose(f);
    if (!ok) fputs("pgvexec: invalid pgvexec.conf (expected extension/preload entries in version 1, or extension/preload/model in version 2)\n",stderr);
    return ok;
}

bool extensions_prepare(Runtime *r, const Extensions *requested, char **preload)
{
    Extensions *e=&r->extensions;
    if (!extension_request(e,"vexec") || !extension_request(e,"vexec_parquet") ||
        !extension_preload(e,"vexec") || !extension_preload(e,"vexec_parquet") || !load_config(r)) return false;
    for (size_t i=0; i<requested->sql.count; i++) if (!extension_request(e,requested->sql.items[i])) return false;
    for (size_t i=0; i<requested->preload.count; i++) if (!extension_preload(e,requested->preload.items[i])) return false;
    if (requested->model) {
        if (!model_request(e,requested->model)) return false;
    } else if (e->model) {
        char *saved=duplicate(e->model);
        bool valid=model_request(e,saved);
        free(saved);
        if (!valid) return false;
    }
    char *share=pg_directory(r,"--sharedir"), *lib=pg_directory(r,"--pkglibdir");
    bool ok=share && lib;
    for (size_t i=0; ok && i<e->sql.count; i++) {
        char *control=format("%s/extension/%s.control",share,e->sql.items[i]);
        if (access(control,R_OK)) {
            fprintf(stderr,"pgvexec: extension '%s' is not installed for %s (missing %s). Install its matching PostgreSQL 19 package.\n",e->sql.items[i],r->bindir,control); ok=false;
        }
        free(control);
    }
    for (size_t i=0; ok && i<e->preload.count; i++) {
        char *library=format("%s/%s.so",lib,e->preload.items[i]);
        if (access(library,R_OK)) {
            fprintf(stderr,"pgvexec: preload library '%s' is not installed (missing %s)\n",e->preload.items[i],library); ok=false;
        }
        free(library);
    }
    free(share); free(lib);
    if (!ok) return false;
    char *value=duplicate("shared_preload_libraries=");
    for (size_t i=0; i<e->preload.count; i++) {
        char *next=format("%s%s%s",value,i?",":"",e->preload.items[i]); free(value); value=next;
    }
    *preload=value;
    return true;
}

static bool command(PGconn *conn, const char *sql)
{
    PGresult *q=PQexec(conn,sql);
    bool ok=PQresultStatus(q)==PGRES_COMMAND_OK;
    if (!ok) fprintf(stderr,"pgvexec: extension setup: %s",PQerrorMessage(conn));
    PQclear(q); return ok;
}

bool extensions_activate(Runtime *r, bool readonly)
{
    if (!command(r->conn,"BEGIN")) return false;
    for (size_t i=0; i<r->extensions.sql.count; i++) {
        const char *name=r->extensions.sql.items[i];
        PGresult *q=PQexecParams(r->conn,"SELECT 1 FROM pg_extension WHERE extname=$1",1,NULL,&name,NULL,NULL,0);
        bool ok=PQresultStatus(q)==PGRES_TUPLES_OK, installed=ok && PQntuples(q)>0;
        PQclear(q);
        if (ok && !installed && readonly) { fprintf(stderr,"pgvexec: extension '%s' is not enabled in this read-only workspace; open it without -readonly first\n",name); ok=false; }
        if (ok && !installed) {
            char *identifier=PQescapeIdentifier(r->conn,name,strlen(name));
            char *sql=identifier ? format("CREATE EXTENSION %s CASCADE",identifier) : NULL;
            ok=sql && command(r->conn,sql);
            free(sql); PQfreemem(identifier);
        }
        if (!ok) { command(r->conn,"ROLLBACK"); return false; }
    }
    if (!command(r->conn,"COMMIT")) return false;
    if (r->extensions.model) {
        const char *path=r->extensions.model;
        PGresult *q=PQexecParams(r->conn,"SELECT set_config('pgvexec.model_path',$1,false)",1,NULL,&path,NULL,NULL,0);
        bool ok=PQresultStatus(q)==PGRES_TUPLES_OK;
        if (!ok) fprintf(stderr,"pgvexec: model setup: %s",PQerrorMessage(r->conn));
        PQclear(q);
        if (!ok) return false;
    }
    return true;
}

bool extensions_save(Runtime *r, bool readonly)
{
    if (r->temporary || readonly) return true;
    char *path=format("%s/pgvexec.conf",r->root), *temp=format("%s/.pgvexec.conf-XXXXXX",r->root);
    int fd=mkstemp(temp);
    FILE *f=fd>=0 ? fdopen(fd,"w") : NULL;
    bool ok=f!=NULL;
    if (f) {
        fputs("pgvexec extensions 2\n",f);
        for (size_t i=0; i<r->extensions.sql.count; i++) fprintf(f,"extension %s\n",r->extensions.sql.items[i]);
        for (size_t i=0; i<r->extensions.preload.count; i++) fprintf(f,"preload %s\n",r->extensions.preload.items[i]);
        if (r->extensions.model) fprintf(f,"model %s\n",r->extensions.model);
        ok=!ferror(f) && fflush(f)==0 && fsync(fd)==0;
        if (fclose(f)) ok=false;
    } else if (fd>=0) close(fd);
    if (ok && rename(temp,path)) ok=false;
    if (!ok) { perror("pgvexec: save pgvexec.conf"); unlink(temp); }
    free(path); free(temp); return ok;
}

static const char *integration(PGconn *conn, const char *extension, const char *pack)
{
    const char *values[]={extension,pack};
    PGresult *q=PQexecParams(conn,"SELECT e.extversion, p.extname IS NOT NULL, $2=ANY(string_to_array(replace(current_setting('shared_preload_libraries'),' ',''),',')) FROM (SELECT 1) x LEFT JOIN pg_extension e ON e.extname=$1 LEFT JOIN pg_extension p ON p.extname=$2",2,NULL,values,NULL,NULL,0);
    const char *status="not enabled";
    char *version=NULL;
    bool loaded=false;
    if (PQresultStatus(q)==PGRES_TUPLES_OK && PQntuples(q)) {
        if (!PQgetisnull(q,0,0)) version=duplicate(PQgetvalue(q,0,0));
        if (strcmp(PQgetvalue(q,0,1),"t")) status="pack not enabled";
        else if (strcmp(PQgetvalue(q,0,2),"t")) status="pack not preloaded";
        else { status="unsupported version"; loaded=true; }
    }
    PQclear(q);
    if (version && loaded) {
        char *sql=format("SELECT coalesce(bool_or(registered AND $1=ANY(versions)),false) FROM %s.declarations()",pack);
        const char *params[]={version};
        q=PQexecParams(conn,sql,1,NULL,params,NULL,NULL,0);
        if (PQresultStatus(q)==PGRES_TUPLES_OK && !strcmp(PQgetvalue(q,0,0),"t")) status="compatible pack loaded";
        PQclear(q); free(sql);
    }
    free(version); return status;
}

bool extensions_list(Shell *s)
{
    const char *vector=integration(s->runtime.conn,"vector","vexec_pgvector");
    const char *gis=integration(s->runtime.conn,"postgis","vexec_postgis");
    char *sql=format("SELECT name, default_version AS available_version, installed_version, installed_version IS NOT NULL AS enabled, CASE name WHEN 'vector' THEN '%s' WHEN 'postgis' THEN '%s' ELSE '-' END AS integration FROM pg_available_extensions ORDER BY name",vector,gis);
    bool ok=execute(s,sql); free(sql); return ok;
}
