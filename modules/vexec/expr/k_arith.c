/* SPDX-License-Identifier: Apache-2.0 */
/*-------------------------------------------------------------------------
 *
 * k_arith.c
 *	  Checked arithmetic over integers and floats, and the casts between
 *	  them (pg_vector_executor.md §3.7, "The first kernel set").
 *
 * Integers.  For every pair of int2, int4 and int8, PostgreSQL's +, -, *,
 * / and % give the exact result -- C's truncating division and its
 * remainder -- and raise where the divisor is zero or the result does not
 * fit the function's result type, INT_MIN / -1 among them
 * (PG19:src/backend/utils/adt/int.c, int8.c).  The kernels compute sums and
 * products in 128 bits and guard INT64_MIN/-1 before division,
 * and mark the rows PostgreSQL would raise on;
 * unary minus and abs likewise.  The casts that narrow mark the values that
 * do not fit, as int84() and its kind raise "out of range".
 *
 * Floats.  float.h's float4_pl ... float8_div decide PostgreSQL's errors
 * (PG19:src/include/utils/float.h): an infinite result from finite inputs
 * overflows, a zero result from nonzero inputs underflows (for * and /),
 * and a zero divisor raises unless the dividend is NaN.  The kernels test
 * the same conditions, in the same precision -- float4's in float4, the
 * cross-type ones in float8 -- and mark those rows.  float8 to float4 is
 * dtof()'s, the conversions to integers dtoi4()'s and its kind's: rint(),
 * then the range of the integer (float.c, int8.c).
 *
 * Every row of the batch is computed, a divisor tested before it divides;
 * the evaluator keeps only the failures of the active rows.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#ifdef USE_AVX2_WITH_RUNTIME_CHECK
#include <immintrin.h>
#include "port/pg_cpu.h"
#endif

#include "common/int.h"
#include "utils/float.h"
#include "utils/fmgroids.h"

#include "vexec.h"
#include "expr/kernel.h"

typedef enum ArithOp
{
	AO_ADD,
	AO_SUB,
	AO_MUL,
	AO_DIV,
	AO_MOD,
	AO_NEG,
	AO_ABS,
	AO_CAST						/* to the result's type */
} ArithOp;

typedef enum ArithKind
{
	AK_INT,						/* integer operands, integer result */
	AK_FLOAT4,					/* float4 operands, in float4 */
	AK_FLOAT8,					/* float operands, in float8 */
	AK_INT_TO_FLOAT,			/* int2/4/8 to float4/8 */
	AK_FLOAT_TO_INT,			/* float4/8 to int2/4/8 */
	AK_FLOAT_TO_FLOAT			/* float4 <-> float8 */
} ArithKind;

typedef struct ArithInfo
{
	uint8		op;
	uint8		kind;
	uint8		outwidth;		/* the result type's bytes */
} ArithInfo;

/* Bind flat/constant inputs once per batch. Typed variants read the source
 * columns directly: no widening buffers, copies or repeated-constant arrays.
 * A zero mask broadcasts a constant in generic mixed-width loops. */
#define ARITH_INPUTS(atype, btype) \
	const atype *a = kc->args[0]->values; \
	const btype *b = kc->nargs > 1 ? kc->args[1]->values : NULL; \
	const int n = kc->nrows

/* Store an exact integer result in the result's width, or mark it. */
static inline void
store_int(VexecKernelCall *kc, int i, int128 r, int width)
{
	switch (width)
	{
		case 2:
			if (r < PG_INT16_MIN || r > PG_INT16_MAX)
				vexec_fail(kc, i);
			else
				((int16 *) kc->result->values)[i] = (int16) r;
			break;
		case 4:
			if (r < PG_INT32_MIN || r > PG_INT32_MAX)
				vexec_fail(kc, i);
			else
				((int32 *) kc->result->values)[i] = (int32) r;
			break;
		default:
			if (r < PG_INT64_MIN || r > PG_INT64_MAX)
				vexec_fail(kc, i);
			else
				((int64 *) kc->result->values)[i] = (int64) r;
			break;
	}
}

#define DEFINE_INT_ARITH(NAME, ATYPE, BTYPE) \
static pg_always_inline void \
NAME##_loop(VexecKernelCall *kc, int op, int width, int amask, int bmask) \
{ \
	ARITH_INPUTS(ATYPE, BTYPE); \
 \
	switch (op) \
	{ \
		case AO_ADD: \
			for (int i = 0; i < n; i++) \
				store_int(kc, i, (int128) a[i & amask] + b[i & bmask], width); \
			break; \
		case AO_SUB: \
			for (int i = 0; i < n; i++) \
				store_int(kc, i, (int128) a[i & amask] - b[i & bmask], width); \
			break; \
		case AO_MUL: \
			for (int i = 0; i < n; i++) \
				store_int(kc, i, (int128) a[i & amask] * b[i & bmask], width); \
			break; \
		case AO_DIV: \
			for (int i = 0; i < n; i++) \
			{ \
				int64 x = a[i & amask]; \
				int64 y = b[i & bmask]; \
				if (y == 0 || (x == PG_INT64_MIN && y == -1)) \
					vexec_fail(kc, i); \
				else \
					store_int(kc, i, x / y, width); \
			} \
			break; \
		case AO_MOD: \
			for (int i = 0; i < n; i++) \
			{ \
				int64 x = a[i & amask]; \
				int64 y = b[i & bmask]; \
				if (y == 0) \
					vexec_fail(kc, i); \
				else \
					/* PostgreSQL returns zero for INT64_MIN % -1. */ \
					store_int(kc, i, y == -1 ? 0 : x % y, width); \
			} \
			break; \
		case AO_NEG: \
			for (int i = 0; i < n; i++) \
				store_int(kc, i, -(int128) a[i & amask], width); \
			break; \
		case AO_ABS: \
			for (int i = 0; i < n; i++) \
			{ \
				int128 x = a[i & amask]; \
				store_int(kc, i, x < 0 ? -x : x, width); \
			} \
			break; \
		default: /* AO_CAST */ \
			for (int i = 0; i < n; i++) \
				store_int(kc, i, (int128) a[i & amask], width); \
			break; \
	} \
} \
static void \
NAME(VexecKernelCall *kc) \
{ \
	const ArithInfo *info = kc->call->extra; \
	NAME##_loop(kc, info->op, info->outwidth, \
		kc->args[0]->encoding == VEXEC_CONST ? 0 : -1, \
		kc->nargs > 1 && kc->args[1]->encoding != VEXEC_CONST ? -1 : 0); \
}


DEFINE_INT_ARITH(int2_int2_arith, int16, int16)
DEFINE_INT_ARITH(int2_int4_arith, int16, int32)
DEFINE_INT_ARITH(int2_int8_arith, int16, int64)
DEFINE_INT_ARITH(int4_int2_arith, int32, int16)
DEFINE_INT_ARITH(int4_int4_arith, int32, int32)
DEFINE_INT_ARITH(int4_int8_arith, int32, int64)
DEFINE_INT_ARITH(int8_int2_arith, int64, int16)
DEFINE_INT_ARITH(int8_int4_arith, int64, int32)
DEFINE_INT_ARITH(int8_int8_arith, int64, int64)

static const VexecKernelFn int_arith_fns[3][3] = {
	{int2_int2_arith, int2_int4_arith, int2_int8_arith},
	{int4_int2_arith, int4_int4_arith, int4_int8_arith},
	{int8_int2_arith, int8_int4_arith, int8_int8_arith},
};

/* PostgreSQL's float overflow/underflow checks, in the result precision. */
#define DEFINE_FLOAT_ARITH(NAME, ATYPE, BTYPE, RTYPE) \
static pg_always_inline void \
NAME##_loop(VexecKernelCall *kc, int op, int width, int amask, int bmask) \
{ \
	ARITH_INPUTS(ATYPE, BTYPE); \
	RTYPE *out = kc->result->values; \
	int			i; \
 \
	(void) width; \
	for (i = 0; i < n; i++) \
	{ \
		RTYPE		x = a[i & amask]; \
		RTYPE		y = b ? b[i & bmask] : 0; \
		RTYPE		r; \
 \
		switch (op) \
		{ \
			case AO_ADD: \
				r = x + y; \
				if (unlikely(isinf(r)) && !isinf(x) && !isinf(y)) \
					vexec_fail(kc, i); \
				break; \
			case AO_SUB: \
				r = x - y; \
				if (unlikely(isinf(r)) && !isinf(x) && !isinf(y)) \
					vexec_fail(kc, i); \
				break; \
			case AO_MUL: \
				r = x * y; \
				if ((unlikely(isinf(r)) && !isinf(x) && !isinf(y)) || \
					(unlikely(r == 0.0) && x != 0.0 && y != 0.0)) \
					vexec_fail(kc, i); \
				break; \
			case AO_DIV: \
				if (unlikely(y == 0.0) && !isnan(x)) \
				{ \
					vexec_fail(kc, i); \
					r = 0; \
					break; \
				} \
				r = x / y; \
				if ((unlikely(isinf(r)) && !isinf(x)) || \
					(unlikely(r == 0.0) && x != 0.0 && !isinf(y))) \
					vexec_fail(kc, i); \
				break; \
			default:			/* AO_NEG */ \
				r = -x; \
				break; \
		} \
		out[i] = r; \
	} \
} \
static void \
NAME(VexecKernelCall *kc) \
{ \
	const ArithInfo *info = kc->call->extra; \
	NAME##_loop(kc, info->op, info->outwidth, \
		kc->args[0]->encoding == VEXEC_CONST ? 0 : -1, \
		kc->nargs > 1 && kc->args[1]->encoding != VEXEC_CONST ? -1 : 0); \
}


DEFINE_FLOAT_ARITH(float4_arith, float4, float4, float4)
DEFINE_FLOAT_ARITH(float4_float4_arith, float4, float4, float8)
DEFINE_FLOAT_ARITH(float4_float8_arith, float4, float8, float8)
DEFINE_FLOAT_ARITH(float8_float4_arith, float8, float4, float8)
DEFINE_FLOAT_ARITH(float8_float8_arith, float8, float8, float8)

static const VexecKernelFn float8_arith_fns[2][2] = {
	{float4_float4_arith, float4_float8_arith},
	{float8_float4_arith, float8_float8_arith},
};

/* Common same-width operations bind both encodings and the operation once
 * per batch. Each index is i or zero; operator/result-width branches fold at
 * compile time. Two constant inputs are valid for any requested row count. */
#define ARITH_SPECIAL(NAME, LOOP, OP, WIDTH, AMASK, BMASK) \
static void NAME(VexecKernelCall *kc) \
{ \
	LOOP(kc, OP, WIDTH, AMASK, BMASK); \
}

#define ARITH_OTHER_ENCODINGS(PREFIX, LOOP, OP, WIDTH) \
ARITH_SPECIAL(PREFIX##_ff, LOOP, OP, WIDTH, -1, -1) \
ARITH_SPECIAL(PREFIX##_cf, LOOP, OP, WIDTH, 0, -1) \
ARITH_SPECIAL(PREFIX##_cc, LOOP, OP, WIDTH, 0, 0)

#define ARITH_ENCODINGS(PREFIX, LOOP, OP, WIDTH) \
ARITH_OTHER_ENCODINGS(PREFIX, LOOP, OP, WIDTH) \
ARITH_SPECIAL(PREFIX##_fc, LOOP, OP, WIDTH, -1, 0)

#ifdef USE_AVX2_WITH_RUNTIME_CHECK
/* Bias negative lanes before masking. Return the start of the scalar tail. */
#define DEFINE_MASKED_MOD(NAME, TYPE, SET, GT, ADD, SUB) \
pg_attribute_target("avx2") \
static int \
NAME(const TYPE *a, TYPE *out, int n, TYPE mask) \
{ \
	const int lanes = sizeof(__m256i) / sizeof(TYPE); \
	__m256i masks = SET(mask); \
	int i = 0; \
 \
	for (; i + lanes <= n; i += lanes) \
	{ \
		__m256i x = _mm256_loadu_si256((const __m256i *) (a + i)); \
		__m256i neg = GT(_mm256_setzero_si256(), x); \
		__m256i bias = _mm256_and_si256(neg, masks); \
		__m256i rem = _mm256_and_si256(ADD(x, bias), masks); \
 \
		_mm256_storeu_si256((__m256i *) (out + i), SUB(rem, bias)); \
	} \
	return i; \
}

DEFINE_MASKED_MOD(masked_i2, int16, _mm256_set1_epi16, _mm256_cmpgt_epi16,
				  _mm256_add_epi16, _mm256_sub_epi16)
DEFINE_MASKED_MOD(masked_i4, int32, _mm256_set1_epi32, _mm256_cmpgt_epi32,
				  _mm256_add_epi32, _mm256_sub_epi32)
DEFINE_MASKED_MOD(masked_i8, int64, _mm256_set1_epi64x, _mm256_cmpgt_epi64,
				  _mm256_add_epi64, _mm256_sub_epi64)
#define MASKED_MOD(FN, A, OUT, N, MASK) \
	(x86_feature_available(PG_AVX2) ? FN(A, OUT, N, MASK) : 0)

/*
 * As in the bigint scalar loop below, use the signed factor m - 2^w
 * and add the dividend to the high half. The quotient here is for |d|.
 * Restore the divisor sign for division. Remainder only needs |d|.
 */
pg_attribute_target("avx2")
static int
divide_avx2(VexecKernelCall *kc, int width, int32 d, int64 m, int shift, bool modulo)
{
	__m128i		count = _mm_cvtsi32_si128(shift);
	int			i = 0;

	if (width == 2)
	{
		const int16 *a = kc->args[0]->values;
		int16	   *out = kc->result->values;
		__m256i		factor = _mm256_set1_epi16(m - (1 << 16));
		__m256i		divisor = _mm256_set1_epi16(d);

		for (; i + 16 <= kc->nrows; i += 16)
		{
			__m256i		x = _mm256_loadu_si256((const __m256i *) (a + i));
			__m256i		hi = _mm256_add_epi16(_mm256_mulhi_epi16(x, factor), x);
			__m256i		q = _mm256_add_epi16(_mm256_sra_epi16(hi, count),
											 _mm256_srli_epi16(hi, 15));
			__m256i		r = modulo ?
				_mm256_sub_epi16(x, _mm256_mullo_epi16(q, _mm256_abs_epi16(divisor))) :
				_mm256_sign_epi16(q, divisor);

			_mm256_storeu_si256((__m256i *) (out + i), r);
		}
	}
	else
	{
		const int32 *a = kc->args[0]->values;
		int32	   *out = kc->result->values;
		__m256i		factor = _mm256_set1_epi32(m - (INT64CONST(1) << 32));
		__m256i		divisor = _mm256_set1_epi32(d);

		for (; i + 8 <= kc->nrows; i += 8)
		{
			/* Each multiply takes the low int32 of each int64 lane. */
			__m256i		x = _mm256_loadu_si256((const __m256i *) (a + i));
			__m256i		even = _mm256_mul_epi32(x, factor);
			__m256i		odd = _mm256_mul_epi32(_mm256_srli_epi64(x, 32), factor);
			__m256i		high = _mm256_blend_epi32(_mm256_srli_epi64(even, 32), odd, 0xaa);
			__m256i		hi = _mm256_add_epi32(high, x);
			__m256i		q = _mm256_add_epi32(_mm256_sra_epi32(hi, count),
											 _mm256_srli_epi32(hi, 31));
			__m256i		r = modulo ?
				_mm256_sub_epi32(x, _mm256_mullo_epi32(q, _mm256_abs_epi32(divisor))) :
				_mm256_sign_epi32(q, divisor);

			_mm256_storeu_si256((__m256i *) (out + i), r);
		}
	}
	return i;
}

#define DIVIDE_VECTORS(KC, WIDTH, D, M, SHIFT, MODULO) \
	(x86_feature_available(PG_AVX2) ? divide_avx2(KC, WIDTH, D, M, SHIFT, MODULO) : 0)
#else
#define DIVIDE_VECTORS(KC, WIDTH, D, M, SHIFT, MODULO) 0
#define MASKED_MOD(FN, A, OUT, N, MASK) 0
#endif

/*
 * Exact division of signed w-bit integers by a batch constant |d| >= 2.
 * Set p = floor(log2(|d|-1)), S = 2^(w+p), m = floor(S/|d|)+1.
 * Then |x| * m / S exceeds |x/d| by at most 1/2^(p+1) <= 1/|d|.
 * Equality requires both a power-of-two divisor and the minimum dividend,
 * hence an exact multiple. Otherwise even the largest fractional part
 * cannot round up. For nonzero x the excess is strictly positive, so a
 * signed high product and arithmetic shift need just +1 if negative.
 * m < 2^w, so the signed double-width product always fits.
 *
 * For bigint, multiplying by a signed 65-bit factor costs extra multiplies.
 * Since m > 2^(w-1), m - 2^w fits a signed word. Add x back to the high
 * product and apply the divisor sign to the quotient, which cannot be MIN.
 */
#define DEFINE_DIVIDE(NAME, ATYPE, TYPE, WIDE) \
static pg_always_inline void \
NAME(VexecKernelCall *kc, TYPE d, bool modulo) \
{ \
	const ATYPE *a = kc->args[0]->values; \
	TYPE *out = kc->result->values; \
	const int n = kc->nrows; \
	uint64 mag = d < 0 ? 0 - (uint64) d : (uint64) d; \
 \
	if (mag >= 2) \
	{ \
		const int bits = sizeof(TYPE) * CHAR_BIT; \
		int shift = pg_leftmost_one_pos64(mag - 1); \
		WIDE m = ((WIDE) 1 << (bits + shift)) / (WIDE) mag + 1; \
		int i = 0; \
 \
		if (sizeof(ATYPE) == sizeof(TYPE) && sizeof(TYPE) <= 4) \
			i = DIVIDE_VECTORS(kc, sizeof(TYPE), d, m, shift, modulo); \
		if (sizeof(TYPE) == 8) \
			m -= (WIDE) 1 << bits; \
		else if (d < 0) \
			m = -m; \
		for (; i < n; i++) \
		{ \
			TYPE x = a[i]; \
			TYPE hi; \
			TYPE q; \
 \
			if (sizeof(TYPE) == 8) \
				hi = (TYPE) (((WIDE) x * (TYPE) m) >> bits) + x; \
			else \
				hi = (x * m) >> bits; \
			q = (hi >> shift) + (hi < 0); \
			if (sizeof(TYPE) == 8) \
				q *= d < 0 ? -1 : 1; \
			out[i] = modulo ? x - q * d : q; \
		} \
	} \
	else if (d == 1 && sizeof(ATYPE) == sizeof(TYPE)) \
		memcpy(out, a, n * sizeof(TYPE)); \
	else if (d != 0) \
		for (int i = 0; i < n; i++) \
			store_int(kc, i, (int128) a[i] * d, sizeof(TYPE)); \
	else \
		for (int i = 0; i < n; i++) \
			vexec_fail(kc, i); \
}

DEFINE_DIVIDE(divide22, int16, int16, int32)
DEFINE_DIVIDE(divide24, int16, int32, int64)
DEFINE_DIVIDE(divide28, int16, int64, int128)
DEFINE_DIVIDE(divide44, int32, int32, int64)
DEFINE_DIVIDE(divide48, int32, int64, int128)
DEFINE_DIVIDE(divide88, int64, int64, int128)

/* Read the constant in its own width. The division loop widens the
 * dividend to the result type, including for MIN / -1. */
#define CONST_DIV(NAME, BTYPE, DIVIDE) \
static void NAME(VexecKernelCall *kc) \
{ \
	DIVIDE(kc, *(const BTYPE *) kc->args[1]->values, false); \
}

CONST_DIV(div24, int32, divide24)
CONST_DIV(div28, int64, divide28)
CONST_DIV(div42, int16, divide44)
CONST_DIV(div48, int64, divide48)
CONST_DIV(div82, int16, divide88)
CONST_DIV(div84, int32, divide88)

static const VexecKernelFn mixed_div[3][3] = {
	{NULL, div24, div28},
	{div42, NULL, div48},
	{div82, div84, NULL},
};

/*
 * For |d| = 2^k, masking returns the nonnegative residue. Bias a negative
 * dividend by |d|-1 before masking and undo the bias for SQL's truncation
 * toward zero. The bias fits even for the minimum divisor, whose magnitude
 * we compute unsigned. Zero stays on the normal failure path.
 */
#define INT_DIVMOD(PREFIX, LOOP, TYPE, DIVIDE, MASK_FN) \
ARITH_OTHER_ENCODINGS(PREFIX##_div, LOOP, AO_DIV, sizeof(TYPE)) \
ARITH_OTHER_ENCODINGS(PREFIX##_mod, LOOP, AO_MOD, sizeof(TYPE)) \
CONST_DIV(PREFIX##_div_fc, TYPE, DIVIDE) \
static void PREFIX##_mod_fc(VexecKernelCall *kc) \
{ \
	ARITH_INPUTS(TYPE, TYPE); \
	TYPE *out = kc->result->values; \
	TYPE d = b[0]; \
	uint64 mag = d < 0 ? 0 - (uint64) d : (uint64) d; \
 \
	if (mag == 1) \
	{ \
		memset(out, 0, n * sizeof(TYPE)); \
		return; \
	} \
	if (mag != 0 && (mag & (mag - 1)) == 0) \
	{ \
		TYPE mask = (TYPE) (mag - 1); \
		int i = MASKED_MOD(MASK_FN, a, out, n, mask); \
 \
		for (; i < n; i++) \
		{ \
			TYPE bias = -(a[i] < 0) & mask; \
 \
			out[i] = ((a[i] + bias) & mask) - bias; \
		} \
		return; \
	} \
	DIVIDE(kc, d, true); \
}

/* Check a same-width result with PostgreSQL's overflow helpers. Only
 * successful rows may write the result, just as in store_int(). */
#define CHECKED_ENCODINGS(PREFIX, TYPE, OP, CHECK) \
static pg_always_inline void \
PREFIX##_loop(VexecKernelCall *kc, int op, int width, int amask, int bmask) \
{ \
	ARITH_INPUTS(TYPE, TYPE); \
	TYPE *out = kc->result->values; \
 \
	Assert(op == OP && width == sizeof(TYPE)); \
	for (int i = 0; i < n; i++) \
	{ \
		TYPE result; \
 \
		if (unlikely(CHECK(a[i & amask], b[i & bmask], &result))) \
			vexec_fail(kc, i); \
		else \
			out[i] = result; \
	} \
} \
ARITH_ENCODINGS(PREFIX, PREFIX##_loop, OP, sizeof(TYPE))

#define ARITH_BASIC(PREFIX, LOOP, WIDTH) \
ARITH_ENCODINGS(PREFIX##_add, LOOP, AO_ADD, WIDTH) \
ARITH_ENCODINGS(PREFIX##_sub, LOOP, AO_SUB, WIDTH) \
ARITH_ENCODINGS(PREFIX##_mul, LOOP, AO_MUL, WIDTH)

CHECKED_ENCODINGS(i2_fast_add, int16, AO_ADD, pg_add_s16_overflow)
CHECKED_ENCODINGS(i2_fast_sub, int16, AO_SUB, pg_sub_s16_overflow)
CHECKED_ENCODINGS(i2_fast_mul, int16, AO_MUL, pg_mul_s16_overflow)
INT_DIVMOD(i2_fast, int2_int2_arith_loop, int16, divide22, masked_i2)
CHECKED_ENCODINGS(i4_fast_add, int32, AO_ADD, pg_add_s32_overflow)
CHECKED_ENCODINGS(i4_fast_sub, int32, AO_SUB, pg_sub_s32_overflow)
CHECKED_ENCODINGS(i4_fast_mul, int32, AO_MUL, pg_mul_s32_overflow)
INT_DIVMOD(i4_fast, int4_int4_arith_loop, int32, divide44, masked_i4)
CHECKED_ENCODINGS(i8_fast_add, int64, AO_ADD, pg_add_s64_overflow)
CHECKED_ENCODINGS(i8_fast_sub, int64, AO_SUB, pg_sub_s64_overflow)
CHECKED_ENCODINGS(i8_fast_mul, int64, AO_MUL, pg_mul_s64_overflow)
INT_DIVMOD(i8_fast, int8_int8_arith_loop, int64, divide88, masked_i8)
ARITH_BASIC(f4_fast, float4_arith_loop, 4)
ARITH_ENCODINGS(f4_fast_div, float4_arith_loop, AO_DIV, 4)
ARITH_BASIC(f8_fast, float8_float8_arith_loop, 8)
ARITH_ENCODINGS(f8_fast_div, float8_float8_arith_loop, AO_DIV, 8)

/* Keep store_int's range check and failure bitmap, with both widths
 * known to the compiler for flat bigint narrowing casts. */
ARITH_SPECIAL(narrow_i8_i2, int8_int8_arith_loop, AO_CAST, 2, -1, 0)
ARITH_SPECIAL(narrow_i8_i4, int8_int8_arith_loop, AO_CAST, 4, -1, 0)

#ifdef USE_AVX2_WITH_RUNTIME_CHECK
/* A flat widening cast needs only sign extension. Load exactly as many
 * inputs as fit in one output vector, including the four int2s for int8. */
#define DEFINE_WIDEN(NAME, SRC, DST, LOAD, EXTEND) \
pg_attribute_target("avx2") \
static void \
NAME(VexecKernelCall *kc) \
{ \
	const SRC *src = kc->args[0]->values; \
	DST *dst = kc->result->values; \
	const int lanes = sizeof(__m256i) / sizeof(DST); \
	int i = 0; \
 \
	for (; i + lanes <= kc->nrows; i += lanes) \
	{ \
		__m128i x = LOAD((const __m128i *) (src + i)); \
 \
		_mm256_storeu_si256((__m256i *) (dst + i), EXTEND(x)); \
	} \
	for (; i < kc->nrows; i++) \
		dst[i] = src[i]; \
}

DEFINE_WIDEN(widen_i2_i4, int16, int32, _mm_loadu_si128, _mm256_cvtepi16_epi32)
DEFINE_WIDEN(widen_i2_i8, int16, int64, _mm_loadl_epi64, _mm256_cvtepi16_epi64)
DEFINE_WIDEN(widen_i4_i8, int32, int64, _mm_loadu_si128, _mm256_cvtepi32_epi64)
#endif

#define ARITH_ROW(PREFIX) {PREFIX##_ff, PREFIX##_fc, PREFIX##_cf, PREFIX##_cc}
#define ARITH_BASIC_ROWS(PREFIX) \
ARITH_ROW(PREFIX##_add), ARITH_ROW(PREFIX##_sub), \
ARITH_ROW(PREFIX##_mul), ARITH_ROW(PREFIX##_div)

static const VexecKernelFn int_special_fns[3][5][4] = {
	{ARITH_BASIC_ROWS(i2_fast), ARITH_ROW(i2_fast_mod)},
	{ARITH_BASIC_ROWS(i4_fast), ARITH_ROW(i4_fast_mod)},
	{ARITH_BASIC_ROWS(i8_fast), ARITH_ROW(i8_fast_mod)},
};
static const VexecKernelFn float_special_fns[2][4][4] = {
	{ARITH_BASIC_ROWS(f4_fast)}, {ARITH_BASIC_ROWS(f8_fast)},
};

/* Integer-to-float casts read each original width directly too. */
#define DEFINE_INT_TO_FLOAT(NAME, ATYPE) \
static void \
NAME(VexecKernelCall *kc) \
{ \
	const ArithInfo *info = kc->call->extra; \
	const ATYPE *a = kc->args[0]->values; \
	int mask = kc->args[0]->encoding == VEXEC_CONST ? 0 : -1; \
 \
	if (info->outwidth == 8) \
		for (int i = 0; i < kc->nrows; i++) \
			((float8 *) kc->result->values)[i] = (float8) a[i & mask]; \
	else \
		for (int i = 0; i < kc->nrows; i++) \
			((float4 *) kc->result->values)[i] = (float4) a[i & mask]; \
}

DEFINE_INT_TO_FLOAT(int2_to_float, int16)
DEFINE_INT_TO_FLOAT(int4_to_float, int32)
DEFINE_INT_TO_FLOAT(int8_to_float, int64)

static const VexecKernelFn int_to_float_fns[3] = {
	int2_to_float, int4_to_float, int8_to_float
};

/* float4/8 to int2/4/8: rint(), then the integer's range (dtoi4, ftoi4) */
static void
float_to_int(VexecKernelCall *kc)
{
	const ArithInfo *info = kc->call->extra;
	const VexecVec *v = kc->args[0];
	int			i;

	for (i = 0; i < kc->nrows; i++)
	{
		int			row = vexec_arg_row(v, i);
		bool		fits;

		if (v->shape.width == 4)
		{
			float4		num = rint(((const float4 *) v->values)[row]);

			fits = !isnan(num) &&
				(info->outwidth == 2 ? FLOAT4_FITS_IN_INT16(num) :
				 info->outwidth == 4 ? FLOAT4_FITS_IN_INT32(num) : FLOAT4_FITS_IN_INT64(num));
			if (!fits)
				vexec_fail(kc, i);
			else
				store_int(kc, i, (int128) (int64) num, info->outwidth);
		}
		else
		{
			float8		num = rint(((const float8 *) v->values)[row]);

			fits = !isnan(num) &&
				(info->outwidth == 2 ? FLOAT8_FITS_IN_INT16(num) :
				 info->outwidth == 4 ? FLOAT8_FITS_IN_INT32(num) : FLOAT8_FITS_IN_INT64(num));
			if (!fits)
				vexec_fail(kc, i);
			else
				store_int(kc, i, (int128) (int64) num, info->outwidth);
		}
	}
}

/* float4 to float8 widens; float8 to float4 is dtof()'s, with its checks */
static void
float_to_float(VexecKernelCall *kc)
{
	const ArithInfo *info = kc->call->extra;
	const VexecVec *v = kc->args[0];
	int			i;

	for (i = 0; i < kc->nrows; i++)
	{
		int			row = vexec_arg_row(v, i);

		if (info->outwidth == 8)
			((float8 *) kc->result->values)[i] = ((const float4 *) v->values)[row];
		else
		{
			float8		num = ((const float8 *) v->values)[row];
			float4		r = (float4) num;

			if ((unlikely(isinf(r)) && !isinf(num)) ||
				(unlikely(r == 0.0f) && num != 0.0))
				vexec_fail(kc, i);
			((float4 *) kc->result->values)[i] = r;
		}
	}
}

static bool
arith_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *v)
{
	const ArithInfo *info = kc->call->extra;
	int			i;

	for (i = 0; i < kc->nargs; i++)
		if (args[i]->shape.layout != VEXEC_FIXED)
			return false;
	memset(&v->result, 0, sizeof(VexecShape));
	v->result.layout = VEXEC_FIXED;
	v->result.width = info->outwidth;
	v->result.stride = info->outwidth;
	if (kc->nargs == 2 && args[0]->shape.width == args[1]->shape.width &&
		args[0]->shape.width == info->outwidth)
	{
		int encoding = (args[0]->encoding == VEXEC_CONST ? 2 : 0) |
			(args[1]->encoding == VEXEC_CONST ? 1 : 0);

		if (info->kind == AK_INT && info->op <= AO_MOD)
		{
			int width = info->outwidth == 2 ? 0 : info->outwidth == 4 ? 1 : 2;

			v->fn = int_special_fns[width][info->op][encoding];
			return true;
		}
		if ((info->kind == AK_FLOAT4 || info->kind == AK_FLOAT8) && info->op <= AO_DIV)
		{
			v->fn = float_special_fns[info->outwidth == 4 ? 0 : 1][info->op][encoding];
			return true;
		}
	}
	switch (info->kind)
	{
		case AK_INT:
			{
				int a = args[0]->shape.width == 2 ? 0 : args[0]->shape.width == 4 ? 1 : 2;
				int b = kc->nargs > 1 ?
					(args[1]->shape.width == 2 ? 0 : args[1]->shape.width == 4 ? 1 : 2) : a;

				if (info->op == AO_DIV && a != b &&
					args[0]->encoding == VEXEC_FLAT && args[1]->encoding == VEXEC_CONST)
				{
					v->fn = mixed_div[a][b];
					break;
				}
				v->fn = int_arith_fns[a][b];
				if (info->op != AO_CAST || args[0]->encoding != VEXEC_FLAT)
					break;
				if (args[0]->shape.width == 8 && info->outwidth < 8)
					v->fn = info->outwidth == 4 ? narrow_i8_i4 : narrow_i8_i2;
#ifdef USE_AVX2_WITH_RUNTIME_CHECK
				else if (info->outwidth > args[0]->shape.width && x86_feature_available(PG_AVX2))
					v->fn = info->outwidth == 4 ? widen_i2_i4 :
						a == 0 ? widen_i2_i8 : widen_i4_i8;
#endif
			}
			break;
		case AK_FLOAT4:
			v->fn = float4_arith;
			break;
		case AK_FLOAT8:
			{
				int a = args[0]->shape.width == 4 ? 0 : 1;
				int b = kc->nargs > 1 ? (args[1]->shape.width == 4 ? 0 : 1) : a;

				v->fn = float8_arith_fns[a][b];
			}
			break;
		case AK_INT_TO_FLOAT:
			v->fn = int_to_float_fns[args[0]->shape.width == 2 ? 0 :
										 args[0]->shape.width == 4 ? 1 : 2];
			break;
		case AK_FLOAT_TO_INT:
			v->fn = float_to_int;
			break;
		default:
			v->fn = float_to_float;
			break;
	}
	return true;
}

static const VexecKernelDef arith_fail_def = {"arithmetic", true, NULL, arith_variant};
static const VexecKernelDef arith_def = {"arithmetic", false, NULL, arith_variant};

#define A(fid, op, kind, w) {fid, {op, kind, w}}

static const struct
{
	Oid			funcid;
	ArithInfo	info;
}			arith_funcs[] =
{
	/* int2 op int2 -> int2; int4 and the mixed int2/int4 -> int4; int8 and its mixes -> int8 */
	A(F_INT2PL, AO_ADD, AK_INT, 2), A(F_INT2MI, AO_SUB, AK_INT, 2), A(F_INT2MUL, AO_MUL, AK_INT, 2),
	A(F_INT2DIV, AO_DIV, AK_INT, 2), A(F_INT2MOD, AO_MOD, AK_INT, 2),
	A(F_INT4PL, AO_ADD, AK_INT, 4), A(F_INT4MI, AO_SUB, AK_INT, 4), A(F_INT4MUL, AO_MUL, AK_INT, 4),
	A(F_INT4DIV, AO_DIV, AK_INT, 4), A(F_INT4MOD, AO_MOD, AK_INT, 4),
	A(F_INT24PL, AO_ADD, AK_INT, 4), A(F_INT24MI, AO_SUB, AK_INT, 4), A(F_INT24MUL, AO_MUL, AK_INT, 4),
	A(F_INT24DIV, AO_DIV, AK_INT, 4),
	A(F_INT42PL, AO_ADD, AK_INT, 4), A(F_INT42MI, AO_SUB, AK_INT, 4), A(F_INT42MUL, AO_MUL, AK_INT, 4),
	A(F_INT42DIV, AO_DIV, AK_INT, 4),
	A(F_INT8PL, AO_ADD, AK_INT, 8), A(F_INT8MI, AO_SUB, AK_INT, 8), A(F_INT8MUL, AO_MUL, AK_INT, 8),
	A(F_INT8DIV, AO_DIV, AK_INT, 8), A(F_INT8MOD, AO_MOD, AK_INT, 8),
	A(F_INT48PL, AO_ADD, AK_INT, 8), A(F_INT48MI, AO_SUB, AK_INT, 8), A(F_INT48MUL, AO_MUL, AK_INT, 8),
	A(F_INT48DIV, AO_DIV, AK_INT, 8),
	A(F_INT84PL, AO_ADD, AK_INT, 8), A(F_INT84MI, AO_SUB, AK_INT, 8), A(F_INT84MUL, AO_MUL, AK_INT, 8),
	A(F_INT84DIV, AO_DIV, AK_INT, 8),
	A(F_INT28PL, AO_ADD, AK_INT, 8), A(F_INT28MI, AO_SUB, AK_INT, 8), A(F_INT28MUL, AO_MUL, AK_INT, 8),
	A(F_INT28DIV, AO_DIV, AK_INT, 8),
	A(F_INT82PL, AO_ADD, AK_INT, 8), A(F_INT82MI, AO_SUB, AK_INT, 8), A(F_INT82MUL, AO_MUL, AK_INT, 8),
	A(F_INT82DIV, AO_DIV, AK_INT, 8),
	A(F_INT2UM, AO_NEG, AK_INT, 2), A(F_INT4UM, AO_NEG, AK_INT, 4), A(F_INT8UM, AO_NEG, AK_INT, 8),
	A(F_INT2ABS, AO_ABS, AK_INT, 2), A(F_INT4ABS, AO_ABS, AK_INT, 4), A(F_INT8ABS, AO_ABS, AK_INT, 8),
	/* integer casts: the narrowing ones can fail */
	A(F_INT2_INT4, AO_CAST, AK_INT, 2), A(F_INT2_INT8, AO_CAST, AK_INT, 2),
	A(F_INT4_INT8, AO_CAST, AK_INT, 4),
	/* floats */
	A(F_FLOAT4PL, AO_ADD, AK_FLOAT4, 4), A(F_FLOAT4MI, AO_SUB, AK_FLOAT4, 4),
	A(F_FLOAT4MUL, AO_MUL, AK_FLOAT4, 4), A(F_FLOAT4DIV, AO_DIV, AK_FLOAT4, 4),
	A(F_FLOAT8PL, AO_ADD, AK_FLOAT8, 8), A(F_FLOAT8MI, AO_SUB, AK_FLOAT8, 8),
	A(F_FLOAT8MUL, AO_MUL, AK_FLOAT8, 8), A(F_FLOAT8DIV, AO_DIV, AK_FLOAT8, 8),
	A(F_FLOAT48PL, AO_ADD, AK_FLOAT8, 8), A(F_FLOAT48MI, AO_SUB, AK_FLOAT8, 8),
	A(F_FLOAT48MUL, AO_MUL, AK_FLOAT8, 8), A(F_FLOAT48DIV, AO_DIV, AK_FLOAT8, 8),
	A(F_FLOAT84PL, AO_ADD, AK_FLOAT8, 8), A(F_FLOAT84MI, AO_SUB, AK_FLOAT8, 8),
	A(F_FLOAT84MUL, AO_MUL, AK_FLOAT8, 8), A(F_FLOAT84DIV, AO_DIV, AK_FLOAT8, 8),
	A(F_FLOAT4_FLOAT8, AO_CAST, AK_FLOAT_TO_FLOAT, 4),
	A(F_INT2_FLOAT4, AO_CAST, AK_FLOAT_TO_INT, 2), A(F_INT2_FLOAT8, AO_CAST, AK_FLOAT_TO_INT, 2),
	A(F_INT4_FLOAT4, AO_CAST, AK_FLOAT_TO_INT, 4), A(F_INT4_FLOAT8, AO_CAST, AK_FLOAT_TO_INT, 4),
	A(F_INT8_FLOAT4, AO_CAST, AK_FLOAT_TO_INT, 8), A(F_INT8_FLOAT8, AO_CAST, AK_FLOAT_TO_INT, 8),
};

/* The ones that cannot fail. */
static const struct
{
	Oid			funcid;
	ArithInfo	info;
}			safe_funcs[] =
{
	A(F_INT4_INT2, AO_CAST, AK_INT, 4), A(F_INT8_INT2, AO_CAST, AK_INT, 8),
	A(F_INT8_INT4, AO_CAST, AK_INT, 8),
	A(F_FLOAT4UM, AO_NEG, AK_FLOAT4, 4), A(F_FLOAT8UM, AO_NEG, AK_FLOAT8, 8),
	A(F_FLOAT8_FLOAT4, AO_CAST, AK_FLOAT_TO_FLOAT, 8),
	A(F_FLOAT4_INT2, AO_CAST, AK_INT_TO_FLOAT, 4), A(F_FLOAT4_INT4, AO_CAST, AK_INT_TO_FLOAT, 4),
	A(F_FLOAT4_INT8, AO_CAST, AK_INT_TO_FLOAT, 4),
	A(F_FLOAT8_INT2, AO_CAST, AK_INT_TO_FLOAT, 8), A(F_FLOAT8_INT4, AO_CAST, AK_INT_TO_FLOAT, 8),
	A(F_FLOAT8_INT8, AO_CAST, AK_INT_TO_FLOAT, 8),
};

void
vexec_kernels_arith(void (*add) (Oid, const VexecKernelDef *, const void *))
{
	int			i;

	for (i = 0; i < lengthof(arith_funcs); i++)
		add(arith_funcs[i].funcid, &arith_fail_def, &arith_funcs[i].info);
	for (i = 0; i < lengthof(safe_funcs); i++)
		add(safe_funcs[i].funcid, &arith_def, &safe_funcs[i].info);
}
