/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "pgvexec.h"
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

struct Render {
    Shell *s;
    FILE *out, *spool;
    int cols;
    size_t rows;
    char **names;
    Oid *types;
    int *widths;
    bool failed, table;
    ParquetResult *parquet;
};

static void json_string(FILE *out, const char *p)
{
    fputc('"', out);
    for (; *p; p++) {
        unsigned char c=(unsigned char)*p;
        if (c=='"' || c=='\\') { fputc('\\', out); fputc(c, out); }
        else if (c=='\n') fputs("\\n", out);
        else if (c=='\r') fputs("\\r", out);
        else if (c=='\t') fputs("\\t", out);
        else if (c<32) fprintf(out, "\\u%04x", c);
        else fputc(c, out);
    }
    fputc('"', out);
}

static bool number_type(Oid t)
{
    return t==20 || t==21 || t==23 || t==26 || t==700 || t==701 || t==1700;
}

static bool json_number(const char *p)
{
    if (*p=='-') p++;
    if (*p=='0') p++;
    else { if (*p<'1' || *p>'9') return false; while (isdigit((unsigned char)*p)) p++; }
    if (*p=='.') { p++; if (!isdigit((unsigned char)*p)) return false; while (isdigit((unsigned char)*p)) p++; }
    if (*p=='e' || *p=='E') { p++; if (*p=='+' || *p=='-') p++; if (!isdigit((unsigned char)*p)) return false; while (isdigit((unsigned char)*p)) p++; }
    return !*p;
}

static void csv_field(Render *v, const char *p, bool force_quote)
{
    bool quote = force_quote || !*p || strchr(p, '"') || strchr(p, '\n') || strchr(p, '\r') || (*v->s->separator && strstr(p, v->s->separator));
    if (quote) fputc('"', v->out);
    for (;*p;p++) { if (*p=='"') fputc('"', v->out); fputc(*p, v->out); }
    if (quote) fputc('"', v->out);
}

static void sql_value(Render *v, const char *p, Oid type, bool isnull)
{
    if (isnull) fputs("NULL", v->out);
    else if (number_type(type) && json_number(p)) fputs(p, v->out);
    else if (type==16) fputs(!strcmp(p,"t") ? "TRUE" : "FALSE", v->out);
    else {
        char *q=PQescapeLiteral(v->s->runtime.conn, p, strlen(p));
        if (q) { fputs(q, v->out); PQfreemem(q); }
        else { report(v->s, "could not quote output value"); v->failed=true; }
    }
}

static void markup(FILE *out, const char *p, const char *mode)
{
    for (;*p;p++) {
        if (!strcmp(mode,"html")) {
            if (*p=='&') fputs("&amp;",out);
            else if (*p=='<') fputs("&lt;",out);
            else if (*p=='>') fputs("&gt;",out);
            else if (*p=='"') fputs("&quot;",out);
            else fputc(*p,out);
        } else if (!strcmp(mode,"latex")) {
            if (strchr("&%$#_{}",*p)) fputc('\\',out);
            if (*p=='\\') fputs("\\textbackslash{}",out);
            else if (*p=='~') fputs("\\textasciitilde{}",out);
            else if (*p=='^') fputs("\\textasciicircum{}",out);
            else if (*p=='\n') fputs("\\newline{}",out);
            else fputc(*p,out);
        } else {
            if (*p=='|' || *p=='\\') fputc('\\',out);
            if (*p=='\n') fputs("<br>",out); else if (*p!='\r') fputc(*p,out);
        }
    }
}

static void fields(Render *v, PGresult *r, int row, bool header)
{
    Shell *s=v->s;
    const char *m=s->mode;
    bool json=!strcmp(m,"json") || !strcmp(m,"jsonlines");
    bool html=!strcmp(m,"html"), md=!strcmp(m,"markdown"), latex=!strcmp(m,"latex");
    bool quote=!strcmp(m,"quote"), insert=!strcmp(m,"insert");
    if (json) {
        if (!strcmp(m,"json") && v->rows) fputs(",\n",v->out);
        fputc('{',v->out);
    } else if (html) fputs("<tr>",v->out);
    else if (md) fputs("| ",v->out);
    else if (insert) {
        char *table=PQescapeIdentifier(s->runtime.conn,s->insert_table,strlen(s->insert_table));
        if (!table) { report(s,"could not quote INSERT table"); return; }
        fprintf(v->out,"INSERT INTO %s VALUES (",table); PQfreemem(table);
    }
    for (int i=0;i<v->cols;i++) {
        bool isnull=!header && PQgetisnull(r,row,i);
        const char *p=header ? v->names[i] : isnull ? s->nullvalue : PQgetvalue(r,row,i);
        if (json) {
            if (i) fputc(',',v->out);
            json_string(v->out,v->names[i]); fputc(':',v->out);
            if (isnull) fputs("null",v->out);
            else if (v->types[i]==16) fputs(!strcmp(p,"t") ? "true" : "false",v->out);
            else if ((number_type(v->types[i]) && json_number(p)) || v->types[i]==114 || v->types[i]==3802) fputs(p,v->out);
            else json_string(v->out,p);
        } else if (html) { fprintf(v->out,"<%s>",header?"th":"td"); markup(v->out,p,m); fprintf(v->out,"</%s>",header?"th":"td"); }
        else if (md || latex) { if (i) fputs(md?" | ":" & ",v->out); markup(v->out,p,m); }
        else if (!strcmp(m,"line")) fprintf(v->out,"%s = %s\n",v->names[i],p);
        else if (quote || insert) {
            if (i) fputc(',',v->out);
            sql_value(v,p,header?25:v->types[i],isnull);
        } else {
            if (i) fputs(s->separator,v->out);
            if (!strcmp(m,"csv")) {
                const char *marker=s->nullvalue_set?s->nullvalue:"";
                if (isnull) fputs(marker,v->out);
                else csv_field(v,p,!header && !strcmp(p,marker));
            } else fputs(p,v->out);
        }
    }
    if (json) { fputc('}',v->out); if (!strcmp(m,"jsonlines")) fputc('\n',v->out); }
    else if (html) fputs("</tr>\n",v->out);
    else if (md) fputs(" |\n",v->out);
    else if (latex) fputs(" \\\\\n",v->out);
    else if (insert) fputs(");\n",v->out);
    else if (!strcmp(m,"line")) fputc('\n',v->out);
    else fputs(s->newline,v->out);
}

static int width(const char *p)
{
    mbstate_t state={0}; int size=0;
    while (*p) {
        wchar_t c; size_t n=mbrtowc(&c,p,MB_CUR_MAX,&state);
        if (n==(size_t)-1 || n==(size_t)-2) { memset(&state,0,sizeof(state)); p++; size++; }
        else { int w=wcwidth(c); size+=w<0?1:w; p+=n?n:1; }
    }
    return size;
}

static char *cell(const char *p)
{
    char *q=allocate(strlen(p)*2+1), *out=q;
    for (;*p;p++) {
        if (*p=='\n' || *p=='\r' || *p=='\t') { *out++='\\'; *out++=*p=='\n'?'n':*p=='\r'?'r':'t'; }
        else *out++=(unsigned char)*p<32 ? '?' : *p;
    }
    return q;
}

Render *render_begin(Shell *s, PGresult *r)
{
    Render *v=allocate(sizeof(*v));
    v->s=s; v->out=s->out; v->cols=PQnfields(r);
    v->names=allocate((size_t)v->cols*sizeof(char *));
    v->types=allocate((size_t)v->cols*sizeof(Oid));
    v->widths=allocate((size_t)v->cols*sizeof(int));
    v->table=!strcmp(s->mode,"table") || !strcmp(s->mode,"box") || !strcmp(s->mode,"duckbox") || !strcmp(s->mode,"column");
    for (int i=0;i<v->cols;i++) {
        v->names[i]=duplicate(PQfname(r,i)); v->types[i]=PQftype(r,i);
        char *name=cell(v->names[i]); v->widths[i]=width(name); free(name);
    }
    if (!strcmp(s->mode,"parquet")) { v->parquet=parquet_begin(s,r); v->failed=!v->parquet; return v; }
    if (!strcmp(s->mode,"csv") && (strlen(s->separator)!=1 || (s->nullvalue_set && (strpbrk(s->nullvalue,"\r\n\"") || strstr(s->nullvalue,s->separator))))) {
        report(s,"CSV requires a one-byte delimiter and a NULL marker without delimiter, quote or newline"); v->failed=true; return v;
    }
    if (v->table) {
        v->spool=tmpfile();
        if (!v->spool) { report(s,"cannot create result spool"); v->failed=true; }
    } else if (!strcmp(s->mode,"json")) fputc('[',v->out);
    else {
        if (!strcmp(s->mode,"html")) fputs("<table>\n",v->out);
        if (!strcmp(s->mode,"latex")) { fputs("\\begin{tabular}{",v->out); for(int i=0;i<v->cols;i++) fputc('l',v->out); fputs("}\n",v->out); }
        if (s->headers && strcmp(s->mode,"jsonlines") && strcmp(s->mode,"line") && strcmp(s->mode,"insert")) {
            fields(v,r,0,true);
            if (!strcmp(s->mode,"markdown")) { fputc('|',v->out); for(int i=0;i<v->cols;i++) fputs(" --- |",v->out); fputc('\n',v->out); }
        }
    }
    return v;
}

void render_row(Render *v, PGresult *r, int row)
{
    if (v->failed) return;
    if (v->parquet) { if (!parquet_row(v->parquet,r,row)) v->failed=true; return; }
    if (!v->table) fields(v,r,row,false);
    else for (int i=0;i<v->cols;i++) {
        const char *value=PQgetisnull(r,row,i)?v->s->nullvalue:PQgetvalue(r,row,i);
        char *p=cell(value);
        int w=width(p); if(w>v->widths[i]) v->widths[i]=w;
        size_t len=strlen(p);
        if (len>UINT32_MAX || fwrite(&(uint32_t){(uint32_t)len},sizeof(uint32_t),1,v->spool)!=1 || fwrite(p,1,len,v->spool)!=len) {
            report(v->s,"result spool write failed"); v->failed=true;
        }
        free(p);
    }
    v->rows++;
}

static void rule(Render *v)
{
    fputc('+',v->out);
    for(int i=0;i<v->cols;i++) { for(int j=0;j<v->widths[i]+2;j++) fputc('-',v->out); fputc('+',v->out); }
    fputc('\n',v->out);
}

static void table_row(Render *v, char **values)
{
    bool column=!strcmp(v->s->mode,"column");
    if (!column) fputc('|',v->out);
    for(int i=0;i<v->cols;i++) {
        if (!column) fputc(' ',v->out);
        fputs(values[i],v->out);
        int pad=v->widths[i]-width(values[i]);
        for(int j=0;j<pad;j++) fputc(' ',v->out);
        fputs(column ? "  " : " |",v->out);
    }
    fputc('\n',v->out);
}

void render_end(Render *v, bool complete)
{
    if (v->parquet) { parquet_end(v->parquet,complete && !v->failed && !interrupted); v->parquet=NULL; }
    if (v->table && !v->failed) {
        if (fflush(v->spool) || fseek(v->spool,0,SEEK_SET)) { report(v->s,"result spool rewind failed"); v->failed=true; }
        else {
            bool column=!strcmp(v->s->mode,"column");
            if (!column) rule(v);
            if (v->s->headers) {
                char **names=allocate((size_t)v->cols*sizeof(char *));
                for(int i=0;i<v->cols;i++) names[i]=cell(v->names[i]);
                table_row(v,names);
                for(int i=0;i<v->cols;i++) free(names[i]);
                free(names);
                if (!column) rule(v);
                else { for(int i=0;i<v->cols;i++) { for(int j=0;j<v->widths[i];j++) fputc('-',v->out); fputs("  ",v->out); } fputc('\n',v->out); }
            }
            char **values=allocate((size_t)v->cols*sizeof(char *));
            for(size_t row=0;row<v->rows && !v->failed && !interrupted;row++) {
                for(int i=0;i<v->cols;i++) {
                    uint32_t len;
                    if (fread(&len,sizeof(len),1,v->spool)!=1) { v->failed=true; break; }
                    values[i]=allocate((size_t)len+1);
                    if (fread(values[i],1,len,v->spool)!=len) { v->failed=true; break; }
                }
                if (!v->failed) table_row(v,values);
                if (ferror(v->out)) interrupted = SIGPIPE;
                for(int i=0;i<v->cols;i++) { free(values[i]); values[i]=NULL; }
            }
            free(values);
            if (v->failed) report(v->s,"result spool read failed");
            if (!column) rule(v);
        }
    } else if (!strcmp(v->s->mode,"json")) fputs("]\n",v->out);
    else if (!strcmp(v->s->mode,"html")) fputs("</table>\n",v->out);
    else if (!strcmp(v->s->mode,"latex")) fputs("\\end{tabular}\n",v->out);
    if (v->spool) fclose(v->spool);
    for(int i=0;i<v->cols;i++) free(v->names[i]);
    free(v->names); free(v->types); free(v->widths); free(v);
}
