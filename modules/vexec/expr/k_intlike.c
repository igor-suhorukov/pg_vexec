/* SPDX-License-Identifier: Apache-2.0 */
/* Built-in integer -> text -> LIKE of a constant decimal pattern, fused
 * into integer tests. No strings or per-row fmgr calls. */
#include "postgres.h"
#include "catalog/pg_collation_d.h"
#include "catalog/pg_type_d.h"
#include "nodes/nodeFuncs.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "varatt.h"
#include "expr/kernel.h"

#include "expr/intlike.h"

/* Visit all suffixes of the required width by removing one digit at a
 * time. The single-digit case also visits the one printed zero of 0. */
bool
vexec_integer_contains(const VexecIntegerLike *p, uint64 magnitude)
{
	if (p->modulus == 10)
	{
		do
		{
			if (magnitude % 10 == p->digits)
				return true;
			magnitude /= 10;
		} while (magnitude);
	}
	else
	{
		while (magnitude >= p->minimum)
		{
			if (magnitude % p->modulus == p->digits)
				return true;
			magnitude /= 10;
		}
	}
	return false;
}

static void
integer_like_kernel(VexecKernelCall *kc)
{
	const VexecIntegerLike *p = kc->call->extra;
	const VexecVec *v = kc->args[0];

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		int r = vexec_arg_row(v, i);
		int64 value = v->shape.width == 2 ? ((const int16 *) v->values)[r] :
			v->shape.width == 4 ? ((const int32 *) v->values)[r] : ((const int64 *) v->values)[r];
		vexec_result_bit(kc->result, i, vexec_integer_like_matches(p, value));
	}
}

static bool
integer_like_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *variant)
{
	if (args[0]->shape.layout != VEXEC_FIXED ||
		(args[0]->shape.width != 2 && args[0]->shape.width != 4 && args[0]->shape.width != 8))
		return false;
	variant->fn = integer_like_kernel;
	variant->result = vexec_bool_bits;
	return true;
}

/* A missing variant must redo the original expression, whose SQL arity is
 * different from this fused program's single integer argument. */
static const VexecKernelDef integer_like_def = {"integer text LIKE", true, NULL, integer_like_variant};

static Node *
strip_collation(Node *node)
{
	while (IsA(node, CollateExpr) || IsA(node, RelabelType))
		node = IsA(node, CollateExpr) ? (Node *) ((CollateExpr *) node)->arg :
			(Node *) ((RelabelType *) node)->arg;
	return node;
}

const VexecKernelDef *
vexec_integer_like(Expr *expr, Expr **arg, void **extra)
{
	OpExpr *op;
	Node *left, *right;
	CoerceViaIO *cast;
	Const *literal;
	Oid type, output, input, ioparam;
	bool isvarlena, overflow = false;
	text *pattern;
	const char *bytes;
	int len, start;
	uint64 prefix = 0, limit, low, high;
	VexecIntegerLike *p;

	if (!IsA(expr, OpExpr))
		return NULL;
	op = (OpExpr *) expr;
	set_opfuncid(op);
	if ((op->opfuncid != F_TEXTLIKE && op->opfuncid != F_TEXTNLIKE) ||
		list_length(op->args) != 2 || op->opretset ||
		vexec_collation_class(op->inputcollid) != C_COLLATION_OID ||
		!vexec_kernel_permitted(op->opfuncid))
		return NULL;
	left = strip_collation(linitial(op->args));
	right = strip_collation(lsecond(op->args));
	if (!IsA(left, CoerceViaIO) || !IsA(right, Const))
		return NULL;
	cast = (CoerceViaIO *) left;
	literal = (Const *) right;
	type = exprType((Node *) cast->arg);
	if (cast->resulttype != TEXTOID || literal->consttype != TEXTOID || literal->constisnull ||
		(type != INT2OID && type != INT4OID && type != INT8OID))
		return NULL;
	getTypeOutputInfo(type, &output, &isvarlena);
	getTypeInputInfo(TEXTOID, &input, &ioparam);
	if (output != (type == INT2OID ? F_INT2OUT : type == INT4OID ? F_INT4OUT : F_INT8OUT) ||
		input != F_TEXTIN || !vexec_kernel_permitted(output) || !vexec_kernel_permitted(input))
		return NULL;
	pattern = DatumGetTextPP(literal->constvalue);
	bytes = VARDATA_ANY(pattern);
	len = VARSIZE_ANY_EXHDR(pattern);
	if (len < 2)
		return NULL;
	if (bytes[0] == '%')
	{
		uint64 digits = 0;
		uint64 modulus = 1;
		bool contains = bytes[len - 1] == '%';
		int end = contains ? len - 1 : len;

		/* Even the magnitude of INT64_MIN has only 19 decimal digits.
		 * 10^19 fits in uint64. Leave longer and nonliteral patterns to LIKE. */
		if (end <= 1 || end - 1 > 19)
			return NULL;
		for (int i = 1; i < end; i++)
		{
			unsigned digit = (unsigned char) bytes[i] - '0';

			if (digit > 9)
				return NULL;
			digits = digits * 10 + digit;
			modulus *= 10;
		}
		p = palloc0(sizeof(*p));
		p->negate = op->opfuncid == F_TEXTNLIKE;
		p->contains = contains;
		p->digits = digits;
		p->modulus = modulus;
		p->minimum = modulus == 10 ? 0 : modulus / 10;
		*arg = cast->arg;
		*extra = p;
		return &integer_like_def;
	}
	if (bytes[len-1] != '%')
		return NULL;
	start = bytes[0] == '-' ? 1 : 0;
	if (len-1 == start)
		return NULL;
	for (int i = start; i < len-1; i++)
	{
		unsigned digit = (unsigned char) bytes[i] - '0';

		if (digit > 9)
			return NULL;
		if (prefix > (UINT64_MAX-digit)/10)
			overflow = true;
		else if (!overflow)
			prefix = prefix*10 + digit;
	}
	p = palloc0(sizeof(*p));
	p->negative = start != 0;
	p->negate = op->opfuncid == F_TEXTNLIKE;
	limit = type == INT2OID ? PG_INT16_MAX : type == INT4OID ? PG_INT32_MAX : (uint64) PG_INT64_MAX;
	limit += p->negative ? 1 : 0;
	if (!overflow && bytes[start] == '0')
	{
		/* Integer output has no leading zeroes and never prints -0. */
		if (!p->negative && len-start == 2)
			p->nranges = 1;
	}
	else if (!overflow)
	{
		low = high = prefix;
		while (low <= limit)
		{
			int k = p->nranges++;

			Assert(k < lengthof(p->low));
			p->low[k] = low;
			p->high[k] = Min(high,limit);
			if (low > limit/10)
				break;
			low *= 10;
			high = high > (limit-9)/10 ? limit : high*10+9;
		}
	}
	*arg = cast->arg;
	*extra = p;
	return &integer_like_def;
}
