/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef PGVEXEC_PARQUET_API_H
#define PGVEXEC_PARQUET_API_H
#include <libpq-fe.h>
#include <stdio.h>
#include <stdbool.h>
#define PGVEXEC_PARQUET_ABI 1
typedef struct {
    int version;
    void *(*open)(PGresult *, FILE *, const char **);
    bool (*append)(void *, PGresult *, int, const char **);
    bool (*close)(void *, bool, const char **);
} PgvParquetAPI;
#ifdef __cplusplus
extern "C" {
#endif
const PgvParquetAPI *pgvexec_parquet_api(void);
#ifdef __cplusplus
}
#endif
#endif
