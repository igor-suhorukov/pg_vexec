/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_SHAPE_H
#define VEXEC_SHAPE_H
#include "nodes/parsenodes.h"
#include "lib/stringinfo.h"

/* Bind generated operators over anonymous, typed inputs. The real inputs
 * are already analyzed, including their permission records and collations. */
extern bool shape_plain(Query *q);
extern bool shape_type(Node *expr);
extern bool shape_base_input(Query *q, RangeTblEntry *r);
extern bool shape_base_inputs(Query *q);
extern Query *shape_rows(Query *q);
extern void shape_column(Query *q, Expr *expr);
extern void shape_placeholder(StringInfo sql, Query *input);
extern Query *shape_parse(StringInfo sql);
extern RangeTblEntry *shape_subquery(Query *q, const char *alias);
extern RangeTblRef *shape_ref(int index);
extern Var *shape_var(Node *n);
extern Var *shape_key_var(Node *n);
extern Const *shape_integer_const(Oid type, int64 n);
extern Const *shape_integer_equality(OpExpr *op, Var *v, Node *value);
extern bool shape_key_equality(OpExpr *op, Var *v);
extern CommonTableExpr *shape_cte(Query *root, RangeTblEntry *r, int levels);
#endif
