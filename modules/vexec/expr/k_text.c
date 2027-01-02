/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * k_text.c
 *	  Kernels over text, varchar and bpchar (pg_vector_executor.md §3.7,
 *	  H7 of §3.14): comparisons, LIKE, and length; and, for an INSERT's
 *	  values (§3.16), the length coercions of char(n) and varchar(n).
 *
 * Collations.  A kernel is bound only under a deterministic collation; a
 * nondeterministic one keeps PostgreSQL's function (§3.7, "Collations").
 * Under one whose collate_is_c is set, comparisons are on bytes; under the
 * other deterministic ones, equality is still on bytes, as texteq() and
 * bpchareq() compare (PG19:src/backend/utils/adt/varlena.c, varchar.c), and
 * order goes through varstr_cmp(), PostgreSQL's own, a value at a time.
 *
 * bpchar compares its values without their trailing blanks, as bcTruelen()
 * does (varchar.c:746-763), and its LIKE matches them with their blanks, as
 * bpcharlike, which is textlike, does.
 *
 * LIKE with a constant pattern.  Where the pattern is a literal, a literal
 * then %, % then a literal, or % around a literal -- no _ and no % within
 * -- and the database's encoding is UTF8 or a single-byte one, it is an
 * equality, a prefix, a suffix or a substring test on the value's bytes:
 * exact there, since PostgreSQL's LIKE compares a deterministic
 * collation's characters byte for byte (like_match.c), and in UTF8 a run
 * of whole characters matches only at a character's start.  A substring is
 * searched a batch at a time (X4, strsearch.c).  Several literals joined
 * by % can be searched in order under the same conditions. With only _
 * wildcards, each _ consumes a single character. Other patterns
 * are matched by textlike() itself, a value at a time.  A pattern
 * that ends in its escape character binds no kernel: PostgreSQL raises on
 * it only when matching reaches the end, which depends on the value.
 *
 * Values are read through their layout: a Datum's bytes after its header,
 * a view's, or an offset's (§3.4.3).  A compressed or external Datum is
 * detoasted into the work batch first.  None of these kernels can raise:
 * a row PostgreSQL's function would raise on fails, and the function
 * raises it (§3.7).
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/detoast.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_type.h"
#include "mb/pg_wchar.h"
#include "nodes/nodeFuncs.h"
#include "port/simd.h"
#include "utils/ascii.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/varlena.h"
#include "varatt.h"

#ifdef __SSE2__
#include <emmintrin.h>
#endif
#ifdef USE_AVX512_POPCNT_WITH_RUNTIME_CHECK
#include <immintrin.h>
#include "port/pg_cpu.h"
#endif

#include "vexec.h"
#include "expr/expr.h"
#include "expr/kernel.h"

typedef enum TextOp
{
	TOP_EQ,
	TOP_NE,
	TOP_LT,
	TOP_LE,
	TOP_GT,
	TOP_GE
} TextOp;

typedef struct TextInfo
{
	uint8		op;
	bool		bpchar;			/* compared without trailing blanks */
} TextInfo;

/* What a call keeps: its operator, and whether its collation orders bytes. */
typedef struct TextCall
{
	TextInfo	info;
	bool		bytes_order;
} TextCall;

/* ---- reading values ---- */

/*
 * A varlena argument whose active values can be read as bytes: a Datum
 * column whose compressed or external values are detoasted into the work
 * batch.  Views and offsets hold plain bytes already.
 */
VexecVec *
vexec_text_plain(VexecKernelCall *kc, VexecVec *v)
{
	const Datum *d;
	Datum	   *copy = NULL;
	int			n = v->encoding == VEXEC_CONST ? 1 : kc->nrows;
	int			i;

	if (v->shape.layout != VEXEC_DATUM || v->type->typlen == -2)
		return v;
	d = v->values;
	for (i = 0; i < n; i++)
	{
		varlena    *vl;

		if (v->encoding != VEXEC_CONST && !vexec_bit(kc->active, i))
			continue;
		if (vexec_vec_isnull(v, i))
			continue;
		vl = (varlena *) DatumGetPointer(d[i]);
		if (!VARATT_IS_EXTERNAL(vl) && !VARATT_IS_COMPRESSED(vl))
			continue;
		if (copy == NULL)
		{
			copy = vexec_batch_alloc(kc->work, sizeof(Datum) * n);
			memcpy(copy, d, sizeof(Datum) * n);
		}
		{
			MemoryContext old = MemoryContextSwitchTo(kc->work->mcxt);

			copy[i] = PointerGetDatum(detoast_attr(vl));
			MemoryContextSwitchTo(old);
		}
	}
	if (copy != NULL)
	{
		VexecVec   *c = vexec_batch_alloc(kc->work, sizeof(VexecVec));

		*c = *v;
		c->values = copy;
		return c;
	}
	return v;
}

static inline void
bytes_at(const VexecVec *v, int row, const char **p, int *len)
{
	Size		l;

	vexec_vec_value_bytes(v, vexec_arg_row(v, row), p, &l);
	*len = (int) l;
}

/* bpchar's length without its trailing blanks (bcTruelen, varchar.c) */
static inline int
truelen(const char *s, int len)
{
	while (len > 0 && s[len - 1] == ' ')
		len--;
	return len;
}

static inline bool
op_result(int c, int op)
{
	switch (op)
	{
		case TOP_EQ:
			return c == 0;
		case TOP_NE:
			return c != 0;
		case TOP_LT:
			return c < 0;
		case TOP_LE:
			return c <= 0;
		case TOP_GT:
			return c > 0;
		default:
			return c >= 0;
	}
}

/* ---- comparisons ---- */

static void
text_cmp(VexecKernelCall *kc)
{
	const TextCall *tc = kc->call->extra;
	const TextInfo *info = &tc->info;
	const VexecVec *l = kc->args[0];
	const VexecVec *r = kc->args[1];
	bool		bytes_order = tc->bytes_order;
	bool		equality = info->op == TOP_EQ || info->op == TOP_NE;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		const char *a;
		const char *b;
		int			alen;
		int			blen;
		int			c;

		bytes_at(l, i, &a, &alen);
		bytes_at(r, i, &b, &blen);
		if (info->bpchar)
		{
			alen = truelen(a, alen);
			blen = truelen(b, blen);
		}
		if (equality)
			c = (alen == blen && memcmp(a, b, alen) == 0) ? 0 : 1;
		else if (bytes_order)
		{
			c = memcmp(a, b, Min(alen, blen));
			if (c == 0 && alen != blen)
				c = alen < blen ? -1 : 1;
		}
		else
			c = varstr_cmp(a, alen, b, blen, kc->call->collation);
		vexec_result_bit(kc->result, i, op_result(c, info->op));
	}
}

/* Only bytea compares raw bytes without a collation. The text operators
 * still require a deterministic collation. */
static bool
text_bind(VexecExpr *call, const void *info)
{
	Oid			cls = (call->funcid == F_BYTEAEQ || call->funcid == F_BYTEANE) ?
		C_COLLATION_OID : vexec_collation_class(call->collation);
	TextCall   *tc;

	if (cls == InvalidOid)
		return false;
	tc = palloc(sizeof(TextCall));
	tc->info = *(const TextInfo *) info;
	tc->bytes_order = cls == C_COLLATION_OID;
	call->extra = tc;
	return true;
}

/*
 * M5 (§3.21): equality of an OFFSETS column with a constant -- a qual's
 * `col <> ''`, `col = 'x'` -- the constant's bytes read once and each row's
 * from the column's offsets, where text_cmp() reads both sides of every row
 * through the layouts' accessor; against '' a row's length alone decides.
 */
static void
text_eq_const_offsets(VexecKernelCall *kc)
{
	const TextCall *tc = kc->call->extra;
	bool		ne = tc->info.op == TOP_NE;
	int			ci = kc->args[0]->encoding == VEXEC_CONST ? 0 : 1;
	const VexecVec *col = kc->args[1 - ci];
	const int32 *off = (const int32 *) col->values;
	const char *b = col->buffers[0];
	const char *c;
	int			clen;

	bytes_at(kc->args[ci], 0, &c, &clen);
	/* A constant-size comparison lets the compiler use an unaligned
	 * word load. Accumulate matches in a register, touching only active
	 * values and preserving the other result bits. */
	if (clen == 8 && (kc->call->funcid == F_BYTEAEQ || kc->call->funcid == F_BYTEANE))
	{
		uint64	   *bits = kc->result->values;

		for (int w = 0; w < VEXEC_WORDS(kc->nrows); w++)
		{
			uint64		active = kc->active[w];
			uint64		equal = 0;

			for (uint64 word = active; word; word &= word - 1)
			{
				int			bit = pg_rightmost_one_pos64(word);
				int			i = w * 64 + bit;

				if (off[i + 1] - off[i] == 8 && memcmp(b + off[i], c, 8) == 0)
					equal |= UINT64CONST(1) << bit;
			}
			bits[w] = (bits[w] & ~active) | (ne ? active ^ equal : equal);
		}
		return;
	}
	if (clen == 0)
	{
		VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
			vexec_result_bit(kc->result, i, (off[i + 1] == off[i]) != ne);
		return;
	}
	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		int32		len = off[i + 1] - off[i];

		vexec_result_bit(kc->result, i,
						 (len == clen && memcmp(b + off[i], c, clen) == 0) != ne);
	}
}

/* As for offsets, a constant text value only needs decoding once. */
static void
text_eq_const(VexecKernelCall *kc)
{
	const TextCall *tc = kc->call->extra;
	bool		ne = tc->info.op == TOP_NE;
	int			ci = kc->args[0]->encoding == VEXEC_CONST ? 0 : 1;
	const VexecVec *col = kc->args[1 - ci];
	const char *c;
	int			clen;

	bytes_at(kc->args[ci], 0, &c, &clen);
	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		const char *p;
		int			len;

		bytes_at(col, i, &p, &len);
		vexec_result_bit(kc->result, i,
						 (len == clen && memcmp(p, c, clen) == 0) != ne);
	}
}

static bool
text_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *v)
{
	const TextCall *tc = kc->call->extra;

	args[0] = vexec_text_plain(kc, args[0]);
	args[1] = vexec_text_plain(kc, args[1]);
	v->fn = text_cmp;
	v->result = vexec_bool_bits;
	if ((tc->info.op == TOP_EQ || tc->info.op == TOP_NE) && !tc->info.bpchar &&
		(args[0]->encoding == VEXEC_CONST) != (args[1]->encoding == VEXEC_CONST))
	{
		const VexecVec *col = args[0]->encoding == VEXEC_CONST ? args[1] : args[0];
		const VexecVec *cst = args[0]->encoding == VEXEC_CONST ? args[0] : args[1];

		if (col->encoding == VEXEC_FLAT && !vexec_vec_isnull(cst, 0))
			v->fn = col->shape.layout == VEXEC_OFFSETS && col->nbuffers == 1 ?
				text_eq_const_offsets : text_eq_const;
	}
	return true;
}

static const VexecKernelDef text_cmp_def = {"text compare", false, text_bind, text_variant};

/* ---- LIKE ---- */

typedef struct LikeInfo
{
	bool		negate;
} LikeInfo;

typedef struct LikePart
{
	const char *data;
	int			len;
} LikePart;

typedef struct LikeSegments
{
	bool		prefix;
	bool		suffix;
	int			count;
	int			minlen;
	LikePart	parts[16];
} LikeSegments;

typedef struct LikePattern
{
	bool		negate;
	bool		underscores;	/* literals and _ only, no escape */
	bool		utf8;
	int			kind;
	char	   *lit;			/* the literal, escapes removed */
	int			litlen;
	Datum		pattern;		/* VEXEC_LIKE_GENERAL's, as textlike() takes it */
	LikeSegments *segments;		/* multiple literals joined by % */
} LikePattern;

/*
 * A pattern's kind: a literal, unescaped, with at most a % at each end and
 * no other wildcard.  False for a pattern that ends in its escape.
 */
static bool
classify(const char *p, int plen, LikePattern *lp)
{
	bool		lead = false;
	bool		trail = false;
	int			start = 0;
	int			end = plen;
	int			i;
	char	   *lit;
	int			n = 0;

	/* a pattern ending in an unescaped backslash raises, depending on the value */
	for (i = 0; i < plen; i++)
	{
		if (p[i] == '\\')
		{
			if (i + 1 >= plen)
				return false;
			i++;
		}
	}

	while (start < end && p[start] == '%')
	{
		lead = true;
		start++;
	}
	if (start == end)
	{
		lp->kind = lead ? VEXEC_LIKE_ANY : VEXEC_LIKE_EXACT;
		lp->lit = "";
		lp->litlen = 0;
		return true;
	}
	/* trailing %s, unless the last one is escaped */
	while (end > start && p[end - 1] == '%')
	{
		int			bs = 0;

		for (i = end - 2; i >= start && p[i] == '\\'; i--)
			bs++;
		if (bs % 2 == 1)
			break;
		trail = true;
		end--;
	}

	lit = palloc(end - start + 1);
	for (i = start; i < end; i++)
	{
		if (p[i] == '\\')
		{
			i++;
			lit[n++] = p[i];
			continue;
		}
		if (p[i] == '%' || p[i] == '_')
		{
			lp->kind = VEXEC_LIKE_GENERAL;
			return true;
		}
		lit[n++] = p[i];
	}
	lit[n] = '\0';
	lp->lit = lit;
	lp->litlen = n;
	lp->kind = lead ? (trail ? VEXEC_LIKE_CONTAINS : VEXEC_LIKE_SUFFIX) :
		(trail ? VEXEC_LIKE_PREFIX : VEXEC_LIKE_EXACT);
	return true;
}

/*
 * A pattern's kind and its literal, escapes removed, for the reader that
 * checks a LIKE on a tuple before deforming it (X3, source/prefilter.c).
 * False for a pattern that ends in its escape.
 */
bool
vexec_like_classify(const char *p, int plen, int *kind, char **lit, int *litlen)
{
	LikePattern lp;

	memset(&lp, 0, sizeof(lp));
	if (!classify(p, plen, &lp))
		return false;
	*kind = lp.kind;
	*lit = lp.lit;
	*litlen = lp.litlen;
	return true;
}

/* Keep the heap prefilter's single-literal classification unchanged. Only
 * prepare a bounded list for the kernel, leaving escapes, _ and very long
 * chains to PostgreSQL. The parts borrow the bound pattern's bytes. */
static LikeSegments *
like_segments(const char *p, int len)
{
	LikeSegments *s;
	int			i = 0;

	if (memchr(p, '_', len) || memchr(p, '\\', len))
		return NULL;
	s = palloc0(sizeof(*s));
	while (i < len)
	{
		int			start;

		if (p[i] == '%')
		{
			i++;
			continue;
		}
		if (s->count == lengthof(s->parts))
			return NULL;
		start = i;
		while (i < len && p[i] != '%')
			i++;
		s->parts[s->count++] = (LikePart) {p + start, i - start};
		s->minlen += i - start;
	}
	Assert(s->count >= 2);
	s->prefix = p[0] != '%';
	s->suffix = p[len - 1] != '%';
	return s;
}

/* Each bound segment is nonempty and the caller reserved its full width. */
static inline bool
like_anchor_matches(const LikePart *part, const char *p)
{
	if (part->len == 1)
		return *p == *part->data;
	/* For short anchors the first and last word cover the entire
	 * segment. They may overlap, but neither reads past its end. */
	if (part->len <= 4)
		return memcmp(p, part->data, 2) == 0 &&
			memcmp(p + (part->len - 2), part->data + (part->len - 2), 2) == 0;
	if (memcmp(p, part->data, 4) != 0)
		return false;
	if (part->len <= 8)
		return memcmp(p + (part->len - 4), part->data + (part->len - 4), 4) == 0;
	return memcmp(p + 4, part->data + 4, part->len - 4) == 0;
}

/* Reserve anchored ends first so they cannot overlap. Taking the earliest
 * occurrence of each remaining literal leaves the most room for the next. */
static bool
segments_match(const LikeSegments *s, const char *p, int len)
{
	const LikePart *part = s->parts;
	const LikePart *end = part + s->count;

	if (len < s->minlen)
		return false;
	if (s->prefix)
	{
		if (!like_anchor_matches(part, p))
			return false;
		p += part->len;
		len -= part->len;
		part++;
	}
	if (s->suffix)
	{
		end--;
		len -= end->len;
		if (!like_anchor_matches(end, p + len))
			return false;
	}
	for (; part < end; part++)
	{
		const char *hit = part->len == 1 ?
			memchr(p, part->data[0], len) :
			vexec_find_bytes(p, len, part->data, part->len);

		if (!hit)
			return false;
		len -= (hit - p) + part->len;
		p = hit + part->len;
	}
	return true;
}

static bool
like_bind(VexecExpr *call, const void *info)
{
	List	   *args = IsA(call->expr, OpExpr) ? ((OpExpr *) call->expr)->args
		: ((FuncExpr *) call->expr)->args;
	Const	   *pat;
	text	   *t;
	LikePattern *lp;

	/* x LIKE ANY (array) keeps PostgreSQL's function */
	if (call->kind != VE_CALL)
		return false;
	if (list_length(args) != 2 || !IsA(lsecond(args), Const))
		return false;
	pat = lsecond_node(Const, args);
	if (pat->constisnull)
		return false;
	if (vexec_collation_class(call->collation) == InvalidOid)
		return false;
	t = DatumGetTextPP(pat->constvalue);
	lp = palloc0(sizeof(LikePattern));
	lp->negate = ((const LikeInfo *) info)->negate;
	if (!classify(VARDATA_ANY(t), VARSIZE_ANY_EXHDR(t), lp))
		return false;
	/* byte tests only where whole characters match at their starts */
	if (GetDatabaseEncoding() == PG_UTF8 || pg_database_encoding_max_length() == 1)
	{
		if (lp->kind == VEXEC_LIKE_GENERAL)
		{
			char	   *p = VARDATA_ANY(t);
			int			len = VARSIZE_ANY_EXHDR(t);

			if (!memchr(p, '%', len) && !memchr(p, '\\', len))
			{
				lp->underscores = true;
				lp->utf8 = GetDatabaseEncoding() == PG_UTF8;
				lp->lit = p;
				lp->litlen = len;
			}
			else
				lp->segments = like_segments(p, len);
		}
	}
	else if (lp->kind != VEXEC_LIKE_ANY)
		lp->kind = VEXEC_LIKE_GENERAL;
	lp->pattern = PointerGetDatum(t);
	call->extra = lp;
	return true;
}

static void
like_contains_kernel(VexecKernelCall *kc)
{
	const LikePattern *lp = kc->call->extra;
	uint64	   *matches = kc->result->values;

	/* The result starts clear. OFFSETS searches can find hits in
	 * inactive rows between the first and last, so mask both forms. */
	Assert(lp->litlen > 0);
	vexec_contains_rows(kc->args[0], kc->active, kc->nrows, lp->lit, lp->litlen, matches);
	for (int w = 0; w < VEXEC_WORDS(kc->nrows); w++)
		matches[w] = kc->active[w] & (lp->negate ? ~matches[w] : matches[w]);
}

static void
like_kernel(VexecKernelCall *kc)
{
	const LikePattern *lp = kc->call->extra;
	const VexecVec *s = kc->args[0];
	int			ll = lp->litlen;

	/* Strict evaluation excludes NULLs. The result starts clear, so
	 * NOT LIKE needs no writes and neither case needs the text bytes. */
	if (lp->kind == VEXEC_LIKE_ANY)
	{
		if (!lp->negate)
			memcpy(kc->result->values, kc->active, VEXEC_WORDS(kc->nrows) * sizeof(uint64));
		return;
	}

	/* textlike takes a Datum directly. No need to extract its bytes first. */
	if (lp->kind == VEXEC_LIKE_GENERAL)
	{
		VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
		{
			bool		isnull;
			Datum		d = vexec_vec_datum(kc->work, s, vexec_arg_row(s, i), &isnull);
			bool		m = DatumGetBool(DirectFunctionCall2Coll(textlike, kc->call->collation,
															 d, lp->pattern));

			vexec_result_bit(kc->result, i, m != lp->negate);
		}
		return;
	}

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		const char *a;
		int			alen;
		bool		m;

		bytes_at(s, i, &a, &alen);
		switch (lp->kind)
		{
			case VEXEC_LIKE_EXACT:
				m = alen == ll && memcmp(a, lp->lit, ll) == 0;
				break;
			case VEXEC_LIKE_PREFIX:
				m = alen >= ll && memcmp(a, lp->lit, ll) == 0;
				break;
			case VEXEC_LIKE_SUFFIX:
				m = alen >= ll && memcmp(a + alen - ll, lp->lit, ll) == 0;
				break;
			default:
				pg_unreachable();
		}
		vexec_result_bit(kc->result, i, lp->negate ? !m : m);
	}
}

static void
like_segments_kernel(VexecKernelCall *kc)
{
	const LikePattern *lp = kc->call->extra;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		const char *p;
		int			len;

		bytes_at(kc->args[0], i, &p, &len);
		vexec_result_bit(kc->result, i, segments_match(lp->segments, p, len) != lp->negate);
	}
}

static inline int utf8_char_len(unsigned char c);

/* Literal bytes match in order. A UTF-8 continuation byte cannot be
 * an underscore, so each wildcard starts at a character boundary. */
static inline bool
match_underscores(const LikePattern *lp, const char *p, int len)
{
	int			at = 0;

	if (len < lp->litlen)
		return false;
	for (int i = 0; i < lp->litlen; i++)
	{
		if (at >= len)
			return false;
		if (lp->lit[i] == '_')
			at += lp->utf8 ? utf8_char_len((unsigned char) p[at]) : 1;
		else if (lp->lit[i] != p[at++])
			return false;
	}
	return at == len;
}

static void
like_underscore_kernel(VexecKernelCall *kc)
{
	const LikePattern *lp = kc->call->extra;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		const char *p;
		int			len;

		bytes_at(kc->args[0], i, &p, &len);
		vexec_result_bit(kc->result, i, match_underscores(lp, p, len) != lp->negate);
	}
}

static bool
like_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *v)
{
	const LikePattern *lp = kc->call->extra;

	v->result = vexec_bool_bits;
	if (lp->kind != VEXEC_LIKE_ANY)
		args[0] = vexec_text_plain(kc, args[0]);
	if (lp->kind == VEXEC_LIKE_CONTAINS)
		v->fn = like_contains_kernel;
	else if (lp->underscores)
		v->fn = like_underscore_kernel;
	else
		v->fn = lp->segments ? like_segments_kernel : like_kernel;
	return true;
}

static const VexecKernelDef like_def = {"like", false, like_bind, like_variant};

/* ---- length ---- */

/*
 * length(text), char_length() and character_length(): characters, as
 * text_length() counts them (varlena.c).  In a single-byte encoding, the
 * bytes.  In UTF8, pg_mbstrlen_with_len()'s walk (mbutils.c): each
 * character as long as pg_utf_mblen() reads from its first byte, a NUL
 * where a character begins ending the value, and a character running past
 * the value's end an error -- the row fails, and PostgreSQL raises it.  A
 * corrupt value's count is the walk's, not its bytes'.  Another multibyte
 * encoding binds no kernel.  octet_length(text): the bytes.
 */
typedef struct LenInfo
{
	bool		octets;
} LenInfo;

static bool
len_bind(VexecExpr *call, const void *info)
{
	const LenInfo *li = info;

	if (!li->octets && GetDatabaseEncoding() != PG_UTF8 &&
		pg_database_encoding_max_length() != 1)
		return false;
	call->extra = (void *) info;
	return true;
}

/* pg_utf_mblen() (wchar.c), inline */
static inline int
utf8_char_len(unsigned char c)
{
	if ((c & 0x80) == 0)
		return 1;
	if ((c & 0xe0) == 0xc0)
		return 2;
	if ((c & 0xf0) == 0xe0)
		return 3;
	if ((c & 0xf8) == 0xf0)
		return 4;
	return 1;
}

/* Advance over complete ASCII characters, excluding NUL. The character
 * counter needs the exact stopping point. A caller that verifies the rest
 * can stop at the beginning of the first mixed block. */
static inline int
ascii_prefix(const char *p, int len, bool exact)
{
	int			i = 0;

	while (len - i >= 64 && is_valid_ascii((const unsigned char *) p + i, 64))
		i += 64;
	while (len - i >= (int) sizeof(Vector8) &&
		   is_valid_ascii((const unsigned char *) p + i, (int) sizeof(Vector8)))
		i += (int) sizeof(Vector8);
	if (exact || len - i < (int) sizeof(Vector8))
		while (i < len && (unsigned char) (p[i] - 1) < 0x7F)
			i++;
	return i;
}

/*
 * Whether the values of an OFFSETS column's nrows rows are each their
 * encoding's whole, checked at once (H10, M2): their bytes, from the first's
 * start to the last's end, the encoding's whole -- no NUL, no truncated or
 * invalid character -- and in UTF8 no offset within them at a continuation
 * byte, so that no value begins or ends inside a character.  The ASCII
 * prefix without a NUL is found a chunk at a time (is_valid_ascii()), the
 * rest checked by pg_encoding_verifymbstr(); *ascii says whether every byte
 * was ASCII.  The rows not active are checked too; one not whole sends the
 * caller to its check of each value.  A column whose source vouches for its
 * text (F5, VEXEC_VEC_TEXT_WHOLE) is whole unchecked, *ascii false: each of
 * its values is the database encoding's whole, so none begins or ends inside
 * a character.
 */
bool
vexec_text_batch_whole(const VexecVec *s, int nrows, int encoding, bool *ascii)
{
	const int32 *off = (const int32 *) s->values;
	const char *b = s->buffers[0];
	int32		lo = off[0];
	int32		hi = off[nrows];
	const char *p = b + lo;
	int			len = hi - lo;
	int			i;

	*ascii = false;
	if (s->flags & VEXEC_VEC_TEXT_WHOLE)
		return true;
	i = ascii_prefix(p, len, false);
	if (i == len)
	{
		*ascii = true;
		return true;
	}
	if (pg_encoding_verifymbstr(encoding, p + i, len - i) != len - i)
		return false;
	if (encoding == PG_UTF8)
		for (int r = 1; r < nrows; r++)
			if (off[r] < hi && ((unsigned char) b[off[r]] & 0xC0) == 0x80)
				return false;
	return true;
}

/*
 * The characters of a UTF8 value its encoding takes whole: its bytes less
 * its continuation bytes, 10xxxxxx -- each character's first byte counted,
 * as pg_mbstrlen_with_len()'s walk counts them where every character is
 * whole and none is a NUL.  Sixteen bytes at a time where SSE2 is, a
 * continuation byte being below -64 as a signed byte; eight at a time
 * otherwise, its top bit set and the next one clear.
 */
static inline int32
utf8_chars_whole(const char *a, int alen)
{
	int32		n = alen;
	int			j = 0;

#ifdef __SSE2__
	{
		const __m128i lim = _mm_set1_epi8((char) 0xC0);

		for (; j + 16 <= alen; j += 16)
		{
			__m128i		v = _mm_loadu_si128((const __m128i *) (a + j));

			n -= pg_popcount32((uint32) _mm_movemask_epi8(_mm_cmplt_epi8(v, lim)));
		}
	}
#endif
	for (; j + 8 <= alen; j += 8)
	{
		uint64		w;

		memcpy(&w, a + j, 8);
		n -= pg_popcount64(w & ~(w << 1) & UINT64CONST(0x8080808080808080));
	}
	for (; j < alen; j++)
		n -= ((unsigned char) a[j] & 0xC0) == 0x80;
	return n;
}

/*
 * Of 64 bytes, a bit each, least significant first: set where the byte
 * begins a UTF8 character, one that is not a continuation byte, 10xxxxxx.
 */
static inline uint64
utf8_starts64(const unsigned char *p)
{
	uint64		cont = 0;

#ifdef __SSE2__
	const __m128i lim = _mm_set1_epi8((char) 0xC0);

	for (int k = 0; k < 4; k++)
	{
		__m128i		v = _mm_loadu_si128((const __m128i *) (p + 16 * k));

		cont |= (uint64) (uint32) _mm_movemask_epi8(_mm_cmplt_epi8(v, lim)) << (16 * k);
	}
#else
	for (int k = 0; k < 64; k++)
		cont |= (uint64) ((p[k] & 0xC0) == 0x80) << k;
#endif
	return ~cont;
}

/*
 * utf8_lengths_whole()'s first nfull blocks of 64 bytes from p: each one's
 * characters' first bytes into starts[], the characters before it into
 * before[], counting on from n; the count after them returned
 */
typedef int32 (*Utf8BlocksFn) (const unsigned char *p, int64 nfull, uint64 *starts, int32 *before, int32 n);

static int32
utf8_blocks_sse2(const unsigned char *p, int64 nfull, uint64 *starts, int32 *before, int32 n)
{
	for (int64 k = 0; k < nfull; k++)
	{
		uint64		m = utf8_starts64(p + k * 64);

		starts[k] = m;
		before[k] = n;
		n += pg_popcount64(m);
	}
	return n;
}

#ifdef USE_AVX512_POPCNT_WITH_RUNTIME_CHECK
/*
 * F31 (§3.38): the blocks by AVX-512's -- a block's continuation bytes the
 * mask of one comparison of its 64 bytes, where SSE2's takes four and their
 * masks' shifts: the length kernel was 15% of ClickBench's Q27
 */
pg_attribute_target("avx512bw,popcnt")
static int32
utf8_blocks_avx512(const unsigned char *p, int64 nfull, uint64 *starts, int32 *before, int32 n)
{
	const __m512i lim = _mm512_set1_epi8((char) 0xC0);

	for (int64 k = 0; k < nfull; k++)
	{
		__m512i		v = _mm512_loadu_si512((const void *) (p + k * 64));
		uint64		m = ~(uint64) _mm512_cmplt_epi8_mask(v, lim);

		starts[k] = m;
		before[k] = n;
		n += (int32) __builtin_popcountll(m);
	}
	return n;
}
#endif

static int32 utf8_blocks_choose(const unsigned char *p, int64 nfull, uint64 *starts, int32 *before, int32 n);
static Utf8BlocksFn utf8_blocks = utf8_blocks_choose;

static int32
utf8_blocks_choose(const unsigned char *p, int64 nfull, uint64 *starts, int32 *before, int32 n)
{
	utf8_blocks = utf8_blocks_sse2;
#ifdef USE_AVX512_POPCNT_WITH_RUNTIME_CHECK
	if (x86_feature_available(PG_AVX512_BW))
		utf8_blocks = utf8_blocks_avx512;
#endif
	return utf8_blocks(p, nfull, starts, before, n);
}

/*
 * F5 (§3.28): the characters of each active row of a UTF8 OFFSETS column
 * whose batch is whole, counted over the batch's bytes at once rather than a
 * value at a time: each 64 bytes' characters' first bytes a bit each
 * (utf8_starts64()), and the count of the bits before each 64 -- one pass,
 * and a value's characters are then the bits between its two offsets, two
 * popcounts a row, where utf8_chars_whole() counts a value's bytes and its
 * tail one by one.  As utf8_chars_whole() counts a whole value.  The last 64
 * bytes padded with continuation bytes, which begin no character.  Few rows
 * active, each value is counted on its own.
 */
static void
utf8_lengths_whole(VexecKernelCall *kc, const VexecVec *s, int32 *out)
{
	const int32 *off = (const int32 *) s->values;
	const unsigned char *p = (const unsigned char *) s->buffers[0] + off[0];
	int64		len = (int64) off[kc->nrows] - off[0];
	int64		nblocks = len / 64 + 1;
	uint64	   *starts;
	int32	   *before;
	int32		n = 0;
	int			nactive = 0;

	for (int w = 0; w < VEXEC_WORDS(kc->nrows); w++)
		nactive += pg_popcount64(kc->active[w]);
	if (nactive * 4 < kc->nrows)
	{
		VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
			out[i] = utf8_chars_whole(s->buffers[0] + off[i], off[i + 1] - off[i]);
		return;
	}
	starts = vexec_batch_alloc(kc->work, sizeof(uint64) * nblocks);
	before = vexec_batch_alloc(kc->work, sizeof(int32) * nblocks);
	/* every block but the last whole (F31: by AVX-512's where it is), the last, short, padded */
	n = utf8_blocks(p, nblocks - 1, starts, before, n);
	{
		int64		k = nblocks - 1;
		int64		left = len - k * 64;
		unsigned char tail[64];
		uint64		m;

		memset(tail, 0x80, sizeof(tail));
		if (left > 0)
			memcpy(tail, p + k * 64, left);
		m = utf8_starts64(tail);
		starts[k] = m;
		before[k] = n;
		n += pg_popcount64(m);
	}
#define CHARS_BEFORE(at) \
	(before[(at) >> 6] + pg_popcount64(starts[(at) >> 6] & ((UINT64CONST(1) << ((at) & 63)) - 1)))
	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		int64		a = off[i] - off[0];
		int64		e = off[i + 1] - off[0];

		out[i] = CHARS_BEFORE(e) - CHARS_BEFORE(a);
	}
#undef CHARS_BEFORE
}

/*
 * The characters of a UTF8 value, or -1 where a character runs past its
 * end. Skip runs of ASCII without probing ahead on multibyte characters.
 */
static int32
utf8_chars(const char *a, int alen)
{
	int32		n = 0;
	int			j = 0;

	while (j < alen)
	{
		unsigned char c = (unsigned char) a[j];
		int			l;

		if (c < 0x80)
		{
			int			run = ascii_prefix(a + j, alen - j, true);

			j += run;
			n += run;
			if (j == alen || a[j] == 0)
				break;
			c = (unsigned char) a[j];
		}
		l = utf8_char_len(c);
		if (l > alen - j)
			return -1;
		j += l;
		n++;
	}
	return n;
}

static void
len_kernel(VexecKernelCall *kc)
{
	const LenInfo *li = kc->call->extra;
	const VexecVec *s = kc->args[0];
	bool		bytes = li->octets || pg_database_encoding_max_length() == 1;
	int32	   *out = (int32 *) kc->result->values;

	/* F37 (§3.38): the source's character counts, no value's bytes behind them */
	if (s->flags & VEXEC_VEC_LENGTHS)
	{
		const int32 *off = (const int32 *) s->values;

		Assert(!li->octets);
		VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
			out[i] = off[i + 1] - off[i];
		return;
	}

	/*
	 * M2 (§3.21): an OFFSETS column whose batch is UTF8's whole at once --
	 * no value of it walked, as below -- its lengths are its offsets'
	 * differences where every byte is ASCII, else counted over the batch's
	 * bytes at once (F5, utf8_lengths_whole()).  A batch not whole, and the
	 * other layouts, walk each value; a value whose source vouches for it is
	 * whole, its bytes less its continuation bytes.
	 */
	if (!bytes && s->encoding == VEXEC_FLAT && s->shape.layout == VEXEC_OFFSETS &&
		s->nbuffers == 1 && kc->nrows > 0 && s->nvalues >= kc->nrows)
	{
		bool		ascii;

		if (vexec_text_batch_whole(s, kc->nrows, PG_UTF8, &ascii))
		{
			const int32 *off = (const int32 *) s->values;

			if (ascii)
			{
				VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
					out[i] = off[i + 1] - off[i];
			}
			else
				utf8_lengths_whole(kc, s, out);
			return;
		}
	}

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
	{
		const char *a;
		int			alen;

		bytes_at(s, i, &a, &alen);
		if (bytes)
			out[i] = alen;
		else if (s->flags & VEXEC_VEC_TEXT_WHOLE)
			out[i] = utf8_chars_whole(a, alen);
		else
		{
			int32		n;

			if (kc->call->fused)
			{
				/* length(reverse(x)) needs whole characters. The ASCII
				 * prefix is already counted and validated. Replay the
				 * original expression if the remainder is malformed. */
				int			j = ascii_prefix(a, alen, false);

				if (j == alen)
					n = alen;
				else if (pg_encoding_verifymbstr(PG_UTF8, a + j, alen - j) == alen - j)
					n = j + utf8_chars_whole(a + j, alen - j);
				else
					n = -1;
			}
			else
				n = utf8_chars(a, alen);
			if (n < 0)
			{
				vexec_fail(kc, i);
				out[i] = 0;
			}
			else
				out[i] = n;
		}
	}
}

/* textoctetlen(), and textlen() in a single-byte encoding, read the raw
 * size even for compressed/external Datums. Fetching their bytes here can
 * turn a metadata operation into gigabytes of TOAST reads or decompression.
 * The evaluator supplies flat/constant inputs and excludes strict NULLs. */
static void
len_metadata_kernel(VexecKernelCall *kc)
{
	const VexecVec *s = kc->args[0];
	const Datum *d = s->values;
	int32	   *out = kc->result->values;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, i)
		out[i] = toast_raw_datum_size(d[vexec_arg_row(s, i)]) - VARHDRSZ;
}

static bool
len_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *v)
{
	const LenInfo *li = kc->call->extra;
	bool		metadata = (li->octets || pg_database_encoding_max_length() == 1) &&
		args[0]->shape.layout == VEXEC_DATUM;

	if (!metadata)
		args[0] = vexec_text_plain(kc, args[0]);
	memset(&v->result, 0, sizeof(VexecShape));
	v->result.layout = VEXEC_FIXED;
	v->result.width = 4;
	v->result.stride = 4;
	v->fn = metadata ? len_metadata_kernel : len_kernel;
	return true;
}

static const VexecKernelDef len_def = {"length", true, len_bind, len_variant};
static const VexecKernelDef octet_len_def = {"octet_length", false, len_bind, len_variant};

/* ---- the length coercions ---- */

/*
 * bpchar(bpchar, int4, bool) and varchar(varchar, int4, bool): a value
 * coerced to its typmod's length, as varchar.c's bpchar() and varchar()
 * coerce it -- the casts an INSERT gives a value for a char(n) or
 * varchar(n) column, after text's binary coercion.  The typmod and whether
 * the cast is explicit are constants.
 *
 *	bpchar	a value of n characters is kept; a shorter one is padded with
 *			blanks to n; a longer one is cut at n characters, as
 *			pg_mbcharcliplen() cuts it, where what is cut is all blanks or
 *			the cast is explicit
 *	varchar	a value of n bytes or fewer is kept, as varchar() keeps it
 *			before counting characters; a longer one is cut as bpchar's
 *			is, without padding
 *
 * A value too long whose cut bytes are not all blanks fails, for the
 * function to raise "value too long".  Characters are counted as
 * pg_mbstrlen_with_len() counts them in UTF8 (utf8_chars()), a character
 * running past the value's end failing the row; in a single-byte encoding
 * they are its bytes.  Another multibyte encoding binds no kernel.  The
 * result is OFFSETS, its bytes in the work batch.
 */
typedef struct CoerceInfo
{
	bool		bpchar;
} CoerceInfo;

typedef struct CoerceCall
{
	bool		bpchar;
	int32		maxlen;			/* characters; -1: the typmod is none */
	bool		isexplicit;
} CoerceCall;

static bool
coerce_bind(VexecExpr *call, const void *info)
{
	List	   *args;
	Const	   *typmod;
	Const	   *isexplicit;
	CoerceCall *cc;

	if (call->kind != VE_CALL || !IsA(call->expr, FuncExpr))
		return false;
	args = ((FuncExpr *) call->expr)->args;
	if (list_length(args) != 3 || !IsA(lsecond(args), Const) || !IsA(lthird(args), Const))
		return false;
	typmod = lsecond_node(Const, args);
	isexplicit = lthird_node(Const, args);
	if (typmod->constisnull || isexplicit->constisnull)
		return false;
	if (GetDatabaseEncoding() != PG_UTF8 && pg_database_encoding_max_length() != 1)
		return false;
	cc = palloc0(sizeof(CoerceCall));
	cc->bpchar = ((const CoerceInfo *) info)->bpchar;
	cc->maxlen = DatumGetInt32(typmod->constvalue) < (int32) VARHDRSZ ? -1 :
		DatumGetInt32(typmod->constvalue) - (int32) VARHDRSZ;
	cc->isexplicit = DatumGetBool(isexplicit->constvalue);
	call->extra = cc;
	return true;
}

/*
 * The bytes of a value's first n characters, as pg_mbcharcliplen() cuts it:
 * a NUL where a character begins ends the value.  The value's characters
 * were counted already, none running past its end.
 */
static int
clip_chars(const char *a, int alen, int n, bool bytes)
{
	int			j = 0;
	int			nch = 0;

	if (bytes)
	{
		alen = Min(alen, n);
		while (j < alen && a[j] != '\0')
			j++;
		return j;
	}
	while (j < alen && a[j] != '\0')
	{
		int			l = utf8_char_len((unsigned char) a[j]);

		if (++nch > n)
			break;
		j += l;
	}
	return j;
}

static void
coerce_kernel(VexecKernelCall *kc)
{
	const CoerceCall *cc = kc->call->extra;
	const VexecVec *s = kc->args[0];
	VexecVec   *out = kc->result;
	bool		bytes = pg_database_encoding_max_length() == 1;
	int32	   *offsets = (int32 *) out->values;
	int64		size = 64;
	int64		used = 0;
	char	   *data;

	/* the input's bytes, and a row's padding, as the buffer's first size */
	for (int i = 0; i < kc->nrows; i++)
	{
		const char *a;
		int			alen;

		if (!vexec_bit(kc->active, i))
			continue;
		bytes_at(s, i, &a, &alen);
		size += alen + (cc->bpchar && cc->maxlen > 0 ? cc->maxlen : 0);
	}
	data = vexec_batch_alloc(kc->work, size);
	out->nbuffers = 1;
	out->buffers = vexec_batch_alloc0(kc->work, sizeof(char *));
	out->buffer_sizes = vexec_batch_alloc0(kc->work, sizeof(int64));

	offsets[0] = 0;
	for (int i = 0; i < kc->nrows; i++)
	{
		const char *a;
		int			alen;
		int			keep;
		int			pad = 0;

		offsets[i + 1] = (int32) used;
		if (!vexec_bit(kc->active, i))
			continue;
		bytes_at(s, i, &a, &alen);
		keep = alen;
		if (cc->maxlen >= 0 && !(!cc->bpchar && alen <= cc->maxlen))
		{
			int32		chars = bytes ? alen : utf8_chars(a, alen);

			if (chars < 0)
			{
				vexec_fail(kc, i);
				continue;
			}
			if (chars > cc->maxlen)
			{
				keep = clip_chars(a, alen, cc->maxlen, bytes);
				if (!cc->isexplicit)
				{
					int			j;

					for (j = keep; j < alen && a[j] == ' '; j++)
						;
					if (j < alen)
					{
						vexec_fail(kc, i);
						continue;
					}
				}
			}
			else if (cc->bpchar)
				pad = cc->maxlen - chars;
		}
		if (used + keep + pad > size)
		{
			/* a cut kept fewer bytes, a pad no more than counted: never */
			elog(ERROR, "vexec: a length coercion's result outgrew its buffer");
		}
		if (used + keep + pad > PG_INT32_MAX)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("a batch's offsets column cannot hold more than %d bytes",
							PG_INT32_MAX)));
		memcpy(data + used, a, keep);
		memset(data + used + keep, ' ', pad);
		used += keep + pad;
		offsets[i + 1] = (int32) used;
	}
	out->buffers[0] = data;
	out->buffer_sizes[0] = size;
}

static bool
coerce_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *v)
{
	args[0] = vexec_text_plain(kc, args[0]);
	memset(&v->result, 0, sizeof(VexecShape));
	v->result.layout = VEXEC_OFFSETS;
	v->fn = coerce_kernel;
	return true;
}

static const VexecKernelDef bpchar_coerce_def = {"bpchar", true, coerce_bind, coerce_variant};
static const VexecKernelDef varchar_coerce_def = {"varchar", true, coerce_bind, coerce_variant};

/* name_text() reads a NUL-terminated NameData. Emit the bytes directly
 * into the offsets vector so length and other consumers avoid a varlena
 * allocation and a scalar function call for every row. */
static void
name_text_kernel(VexecKernelCall *kc)
{
	const VexecVec *src = kc->args[0];
	VexecVec   *out = kc->result;
	int32	   *offsets = out->values;
	Size		size = (Size) kc->nrows * NAMEDATALEN;
	char	   *data = vexec_batch_alloc(kc->work, size);
	int32		used = 0;

	out->nbuffers = 1;
	out->buffers = vexec_batch_alloc0(kc->work, sizeof(char *));
	out->buffer_sizes = vexec_batch_alloc0(kc->work, sizeof(int64));
	out->buffers[0] = data;
	out->buffer_sizes[0] = size;
	offsets[0] = 0;
	for (int i = 0; i < kc->nrows; i++)
	{
		if (vexec_bit(kc->active, i))
		{
			bool		isnull;
			Datum		d = vexec_vec_datum(kc->work, src, vexec_arg_row(src, i), &isnull);
			const char *name = NameStr(*DatumGetName(d));
			int			len = strlen(name);

			memcpy(data + used, name, len);
			used += len;
		}
		offsets[i + 1] = used;
	}
}

static bool
name_text_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *v)
{
	memset(&v->result, 0, sizeof(VexecShape));
	v->result.layout = VEXEC_OFFSETS;
	v->fn = name_text_kernel;
	return true;
}

static const VexecKernelDef name_text_def = {"name to text", false, NULL, name_text_variant};

/* ---- the table ---- */

static const struct
{
	Oid			funcid;
	TextInfo	info;
}			text_funcs[] =
{
	{F_BYTEAEQ, {TOP_EQ, false}}, {F_BYTEANE, {TOP_NE, false}},
	{F_TEXTEQ, {TOP_EQ, false}}, {F_TEXTNE, {TOP_NE, false}},
	{F_TEXT_LT, {TOP_LT, false}}, {F_TEXT_LE, {TOP_LE, false}},
	{F_TEXT_GT, {TOP_GT, false}}, {F_TEXT_GE, {TOP_GE, false}},
	{F_BPCHAREQ, {TOP_EQ, true}}, {F_BPCHARNE, {TOP_NE, true}},
	{F_BPCHARLT, {TOP_LT, true}}, {F_BPCHARLE, {TOP_LE, true}},
	{F_BPCHARGT, {TOP_GT, true}}, {F_BPCHARGE, {TOP_GE, true}},
};

static const LikeInfo like_pos = {false};
static const LikeInfo like_neg = {true};
static const LenInfo len_chars = {false};
static const LenInfo len_octets = {true};
static const CoerceInfo coerce_bpchar = {true};
static const CoerceInfo coerce_varchar = {false};

void
vexec_kernels_text(void (*add) (Oid, const VexecKernelDef *, const void *))
{
	int			i;

	for (i = 0; i < lengthof(text_funcs); i++)
		add(text_funcs[i].funcid, &text_cmp_def, &text_funcs[i].info);
	add(F_TEXTLIKE, &like_def, &like_pos);
	add(F_TEXTNLIKE, &like_def, &like_neg);
	add(F_BPCHARLIKE, &like_def, &like_pos);
	add(F_BPCHARNLIKE, &like_def, &like_neg);
	add(F_LIKE_TEXT_TEXT, &like_def, &like_pos);
	add(F_NOTLIKE_TEXT_TEXT, &like_def, &like_neg);
	add(F_TEXT_NAME, &name_text_def, NULL);
	add(F_LENGTH_TEXT, &len_def, &len_chars);
	add(F_CHAR_LENGTH_TEXT, &len_def, &len_chars);
	add(F_CHARACTER_LENGTH_TEXT, &len_def, &len_chars);
	add(F_OCTET_LENGTH_TEXT, &octet_len_def, &len_octets);
	add(F_OCTET_LENGTH_BYTEA, &octet_len_def, &len_octets);
	add(F_LENGTH_BYTEA, &octet_len_def, &len_octets);
	add(F_BPCHAR_BPCHAR_INT4_BOOL, &bpchar_coerce_def, &coerce_bpchar);
	add(F_VARCHAR_VARCHAR_INT4_BOOL, &varchar_coerce_def, &coerce_varchar);
}
