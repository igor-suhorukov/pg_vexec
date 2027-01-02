/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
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
    if (!strcmp(profile,"ml")) return extension_request(e,"plpython3u") && extension_request(e,"vexec_cluster");
    if (!strcmp(profile,"full")) return extension_request(e,"vector") && extension_request(e,"postgis") &&
        extension_request(e,"pg_trgm") && extension_request(e,"hstore") && extension_request(e,"pgcrypto") &&
        extension_request(e,"vexec_cluster");
    fprintf(stderr,"pgvexec: unknown profile: %s (expected base, vector, gis, ml or full)\n",profile);
    return false;
}

static bool parameter_set(Extensions *e, const char *name, const char *value)
{
    size_t len=strlen(name);
    char key[64];
    if (!len || len>=sizeof(key)) goto invalid;
    for (size_t i=0; i<len; i++) {
        char c=name[i];
        if (c>='A' && c<='Z') c+=(char)('a'-'A');
        if (!((c>='a' && c<='z') || c=='_' || (i && c>='0' && c<='9'))) goto invalid;
        key[i]=c;
    }
    key[len]=0;
    for (size_t i=0; i<e->nparams; i++) if (!strcmp(e->params[i].name,key)) {
        char *copy=duplicate(value);
        free(e->params[i].value); e->params[i].value=copy;
        return true;
    }
    if (e->nparams>=256) { fputs("pgvexec: too many UDF parameters (max 256)\n",stderr); return false; }
    Parameter *next=realloc(e->params,(e->nparams+1)*sizeof(*next));
    if (!next) { perror("pgvexec: allocation"); exit(1); }
    e->params=next; e->params[e->nparams++]=(Parameter){duplicate(key),duplicate(value)};
    return true;
invalid:
    fprintf(stderr,"pgvexec: invalid parameter name: %s (use letters, digits and _; start with a letter or _; max 63 bytes)\n",name);
    return false;
}

bool parameter_request(Extensions *e, const char *spec)
{
    char *name=duplicate(spec), *value=strchr(name,'=');
    if (!value) { fputs("pgvexec: --param expects NAME=VALUE\n",stderr); free(name); return false; }
    *value++=0;
    bool ok=parameter_set(e,name,value);
    free(name);
    return ok;
}

static int unhex(char c)
{
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    return -1;
}

/* Values are hex encoded in the private config, preserving newlines and UTF-8. */
static bool parameter_load(Extensions *e, char *record)
{
    char *hex=strchr(record,' ');
    if (!hex) return false;
    *hex++=0;
    size_t len=strlen(hex);
    if (len%2) return false;
    char *value=allocate(len/2+1);
    for (size_t i=0; i<len; i+=2) {
        int hi=unhex(hex[i]), lo=unhex(hex[i+1]);
        if (hi<0 || lo<0 || (!hi && !lo)) { free(value); return false; }
        value[i/2]=(char)((hi<<4)|lo);
    }
    bool ok=parameter_set(e,record,value);
    free(value);
    return ok;
}

static size_t config_size(const Extensions *e)
{
    size_t bytes=sizeof("pgvexec extensions 3\n")-1;
    for (size_t i=0; i<e->sql.count; i++) bytes+=11+strlen(e->sql.items[i]);
    for (size_t i=0; i<e->preload.count; i++) bytes+=9+strlen(e->preload.items[i]);
    for (size_t i=0; i<e->nparams; i++) bytes+=8+strlen(e->params[i].name)+2*strlen(e->params[i].value);
    return bytes;
}

void extensions_free(Extensions *e)
{
    for (size_t i=0; i<e->sql.count; i++) free(e->sql.items[i]);
    for (size_t i=0; i<e->preload.count; i++) free(e->preload.items[i]);
    for (size_t i=0; i<e->nparams; i++) { free(e->params[i].name); free(e->params[i].value); }
    free(e->sql.items); free(e->preload.items); free(e->params); memset(e,0,sizeof(*e));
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
    char line[65537];
    bool header=fgets(line,sizeof(line),f)!=NULL;
    bool version2=header && !strcmp(line,"pgvexec extensions 2\n");
    bool version3=header && !strcmp(line,"pgvexec extensions 3\n");
    bool ok=header && (version2 || version3 || !strcmp(line,"pgvexec extensions 1\n"));
    while (ok && fgets(line,sizeof(line),f)) {
        char *nl=strchr(line,'\n');
        if (!nl) { ok=false; break; }
        *nl=0;
        if (!strncmp(line,"extension ",10)) ok=extension_request(&r->extensions,line+10);
        else if (!strncmp(line,"preload ",8)) ok=extension_preload(&r->extensions,line+8);
        else if (version3 && !strncmp(line,"param ",6)) ok=parameter_load(&r->extensions,line+6);
        else if (version2 && !strncmp(line,"model ",6) && line[6]=='/') {
            /* Migrate the former version-2 artifact setting to a generic value. */
            ok=parameter_set(&r->extensions,"model_path",line+6);
        }
        else ok=false;
    }
    if (ferror(f)) ok=false;
    fclose(f);
    if (!ok) fputs("pgvexec: invalid pgvexec.conf (expected format version 1, 2 or 3)\n",stderr);
    return ok;
}

bool extensions_prepare(Runtime *r, const Extensions *requested, char **preload)
{
    Extensions *e=&r->extensions;
    if (!extension_request(e,"vexec") || !extension_request(e,"vexec_parquet") ||
        !extension_preload(e,"vexec") || !extension_preload(e,"vexec_parquet") || !load_config(r)) return false;
    for (size_t i=0; i<requested->sql.count; i++) if (!extension_request(e,requested->sql.items[i])) return false;
    for (size_t i=0; i<requested->preload.count; i++) if (!extension_preload(e,requested->preload.items[i])) return false;
    for (size_t i=0; i<requested->nparams; i++)
        if (!parameter_set(e,requested->params[i].name,requested->params[i].value)) return false;
    if (config_size(e)>65536) { fputs("pgvexec: workspace configuration exceeds 64 KiB\n",stderr); return false; }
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
    for (size_t i=0; i<r->extensions.nparams; i++) {
        const Parameter *param=&r->extensions.params[i];
        char *name=format("pgvexec.%s",param->name);
        const char *values[]={name,param->value};
        PGresult *q=PQexecParams(r->conn,"SELECT set_config($1,$2,false)",2,NULL,values,NULL,NULL,0);
        bool ok=PQresultStatus(q)==PGRES_TUPLES_OK;
        if (!ok) fprintf(stderr,"pgvexec: parameter setup: %s",PQerrorMessage(r->conn));
        PQclear(q); free(name);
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
        fputs("pgvexec extensions 3\n",f);
        for (size_t i=0; i<r->extensions.sql.count; i++) fprintf(f,"extension %s\n",r->extensions.sql.items[i]);
        for (size_t i=0; i<r->extensions.preload.count; i++) fprintf(f,"preload %s\n",r->extensions.preload.items[i]);
        for (size_t i=0; i<r->extensions.nparams; i++) {
            fprintf(f,"param %s ",r->extensions.params[i].name);
            for (const unsigned char *p=(const unsigned char *)r->extensions.params[i].value; *p; p++)
                fprintf(f,"%02x",(unsigned int)*p);
            fputc('\n',f);
        }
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
