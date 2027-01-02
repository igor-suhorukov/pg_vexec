/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Packed bounding boxes and exact Boolean masks. SIMD is selected at run
 * time; the same binary retains a scalar path on other CPUs. */
#include "postgres.h"
#include <float.h>
#include "varatt.h"
#include "port/pg_bitutils.h"
#include "decoded.h"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(GS_NO_AVX2)
#include <immintrin.h>
#define GS_AVX2 1
#endif

/* XY and ND share their four outward-rounded XY bounds. Four more
 * arrays hold Z/M. Missing ND dimensions have FLT_MAX maxima, which its
 * operators ignore. Bitmaps distinguish unknown boxes and empty values. */
typedef struct GsBoxes
{
	int stride, nrows;
	double *bounds[8];
	uint64 *xy, *nd, *empty;
} GsBoxes;

static Size
box_size(int n)
{
	return MAXALIGN(sizeof(GsBoxes)) + (Size) 8 * ((n + 3) & ~3) * sizeof(double) +
		(Size) 3 * ((n + 63) / 64) * sizeof(uint64);
}

static bool
decode_inline(Datum value, void *decoded)
{
	struct varlena *v = (struct varlena *) DatumGetPointer(value);

	if (VARATT_IS_EXTERNAL(v) || VARATT_IS_COMPRESSED(v))
		return false;
	gs_read(value, decoded);
	return true;
}

static bool
box_supports(const VexecKernelDecl *decl)
{
	GsOp op = gs_operation(decl);

	return (op >= OVERLAP && op <= ABOVE) || (op >= ND_OVERLAP && op <= ND_SAME);
}

static void
pack_boxes(int n, const void *decoded, const uint64 *active, void *packed)
{
	GsBoxes *p = packed;
	const GsInfo *values = decoded;
	char *data = (char *) p + MAXALIGN(sizeof(*p));

	p->stride = (n + 3) & ~3;
	p->nrows = n;
	for (int k = 0; k < 8; k++)
	{
		p->bounds[k] = (double *) data;
		data += p->stride * sizeof(double);
	}
	p->xy = (uint64 *) data;
	p->nd = p->xy + (n + 63) / 64;
	p->empty = p->nd + (n + 63) / 64;
	for (int w = 0; w < (n+63)/64; w++)
	{
		uint64 rows = active[w], xy = 0, nd = 0, empty = 0;

		while (rows)
		{
			int bit = pg_rightmost_one_pos64(rows);
			int r = w*64+bit;
			uint64 mask = UINT64CONST(1) << bit;
			const GsInfo *v = &values[r];

			Assert(r < n);
			xy |= v->known && v->has_box && !v->empty ? mask : 0;
			nd |= v->nd_known ? mask : 0;
			empty |= v->empty ? mask : 0;
			p->bounds[0][r] = v->xmin;
			p->bounds[1][r] = v->xmax;
			p->bounds[2][r] = v->ymin;
			p->bounds[3][r] = v->ymax;
			Assert(!v->nd_known || v->empty ||
				(v->xmin == v->min[0] && v->xmax == v->max[0] &&
				 v->ymin == v->min[1] && v->ymax == v->max[1]));
			for (int d = 2; d < 4; d++)
			{
				p->bounds[2*d][r] = d < v->ndims ? v->min[d] : -FLT_MAX;
				p->bounds[2*d+1][r] = d < v->ndims ? v->max[d] : FLT_MAX;
			}
			rows &= rows-1;
		}
		p->xy[w] = (p->xy[w] & ~active[w]) | xy;
		p->nd[w] = (p->nd[w] & ~active[w]) | nd;
		p->empty[w] = (p->empty[w] & ~active[w]) | empty;
	}
}

static bool
flag(const uint64 *bits, int r)
{
	return (bits[r >> 6] & (UINT64CONST(1) << (r & 63))) != 0;
}

/* Read four validity bits at once, including subranges crossing a word.
 * Constants broadcast one bit to every SIMD lane. */
static unsigned
flags4(const GsBoxes *p, const uint64 *bits, int row, bool constant)
{
	uint64 value;
	int shift = row & 63, w = row >> 6;

	if (constant)
		return flag(bits,row) ? 15 : 0;
	value = bits[w] >> shift;
	if (shift > 60 && w+1 < (p->nrows+63)/64)
		value |= bits[w+1] << (64-shift);
	return (unsigned) value & 15;
}

static bool
scalar_test(GsOp op, const GsBoxes *a, int ar, const GsBoxes *b, int br)
{
	bool nd = op >= ND_OVERLAP;
	int base = 0;
	int dims = nd ? 4 : 2;

	switch (op)
	{
		case LEFT: return a->bounds[1][ar] < b->bounds[0][br];
		case OVERLEFT: return a->bounds[1][ar] <= b->bounds[1][br];
		case BELOW: return a->bounds[3][ar] < b->bounds[2][br];
		case OVERBELOW: return a->bounds[3][ar] <= b->bounds[3][br];
		case OVERRIGHT: return a->bounds[0][ar] >= b->bounds[0][br];
		case RIGHT: return a->bounds[0][ar] > b->bounds[1][br];
		case OVERABOVE: return a->bounds[2][ar] >= b->bounds[2][br];
		case ABOVE: return a->bounds[2][ar] > b->bounds[3][br];
		default: break;
	}
	for (int d = 0; d < dims; d++)
	{
		double amin = a->bounds[base+2*d][ar], amax = a->bounds[base+2*d+1][ar];
		double bmin = b->bounds[base+2*d][br], bmax = b->bounds[base+2*d+1][br];

		if (nd && (amax == FLT_MAX || bmax == FLT_MAX))
			continue;
		if ((op == OVERLAP || op == ND_OVERLAP) && (amin > bmax || bmin > amax))
			return false;
		if ((op == CONTAINS || op == ND_CONTAINS) && (amin > bmin || amax < bmax))
			return false;
		if ((op == SAME || op == ND_SAME) && (amin != bmin || amax != bmax))
			return false;
	}
	return true;
}

#ifdef GS_AVX2
__attribute__((target("avx2")))
static __m256d
load_bounds(const GsBoxes *p, int k, int row, bool constant)
{
	return constant ? _mm256_set1_pd(p->bounds[k][row]) : _mm256_loadu_pd(p->bounds[k]+row);
}

__attribute__((target("avx2")))
static unsigned
vector_test(GsOp op, const GsBoxes *a, int ar, bool ac, const GsBoxes *b, int br, bool bc)
{
	__m256d result = _mm256_castsi256_pd(_mm256_set1_epi64x(-1));
	bool nd = op >= ND_OVERLAP;
	int base = 0;
	int dims = nd ? 4 : 2;

#define A(k) load_bounds(a, (k), ar, ac)
#define B(k) load_bounds(b, (k), br, bc)
	switch (op)
	{
		case LEFT: result = _mm256_cmp_pd(A(1), B(0), _CMP_LT_OQ); break;
		case OVERLEFT: result = _mm256_cmp_pd(A(1), B(1), _CMP_LE_OQ); break;
		case BELOW: result = _mm256_cmp_pd(A(3), B(2), _CMP_LT_OQ); break;
		case OVERBELOW: result = _mm256_cmp_pd(A(3), B(3), _CMP_LE_OQ); break;
		case OVERRIGHT: result = _mm256_cmp_pd(A(0), B(0), _CMP_GE_OQ); break;
		case RIGHT: result = _mm256_cmp_pd(A(0), B(1), _CMP_GT_OQ); break;
		case OVERABOVE: result = _mm256_cmp_pd(A(2), B(2), _CMP_GE_OQ); break;
		case ABOVE: result = _mm256_cmp_pd(A(2), B(3), _CMP_GT_OQ); break;
		default:
			for (int d = 0; d < dims; d++)
			{
				int k = base + 2*d;
				__m256d amin = A(k), amax = A(k+1), bmin = B(k), bmax = B(k+1);
				__m256d pass;

				if (op == OVERLAP || op == ND_OVERLAP)
					pass = _mm256_and_pd(_mm256_cmp_pd(amin, bmax, _CMP_LE_OQ), _mm256_cmp_pd(bmin, amax, _CMP_LE_OQ));
				else if (op == CONTAINS || op == ND_CONTAINS)
					pass = _mm256_and_pd(_mm256_cmp_pd(amin, bmin, _CMP_LE_OQ), _mm256_cmp_pd(amax, bmax, _CMP_GE_OQ));
				else
					pass = _mm256_and_pd(_mm256_cmp_pd(amin, bmin, _CMP_EQ_OQ), _mm256_cmp_pd(amax, bmax, _CMP_EQ_OQ));
				if (nd)
				{
					__m256d missing = _mm256_set1_pd(FLT_MAX);
					__m256d skip = _mm256_or_pd(_mm256_cmp_pd(amax, missing, _CMP_EQ_OQ), _mm256_cmp_pd(bmax, missing, _CMP_EQ_OQ));

					pass = _mm256_or_pd(pass, skip);
				}
				result = _mm256_and_pd(result, pass);
				if (_mm256_movemask_pd(result) == 0)
					break;
			}
	}
#undef A
#undef B
	return (unsigned) _mm256_movemask_pd(result);
}

static bool
have_avx2(void)
{
	static int available = -1;

	if (available < 0)
	{
		__builtin_cpu_init();
		available = __builtin_cpu_supports("avx2") != 0;
	}
	return available;
}
#endif

static void
box_masks(const VexecKernelDecl *decl, int nrows, const VexecDecodedBatchView *args,
				const uint64 *active, uint64 *matches, uint64 *known)
{
	GsOp op = gs_operation(decl);
	const VexecDecodedBatchView *av = &args[0], *bv = &args[1];
	const GsBoxes *a, *b;
	bool nd;
#ifdef GS_AVX2
	bool simd = have_avx2();
#endif

	if (op == WITHIN || op == ND_WITHIN)
	{
		av = &args[1];
		bv = &args[0];
		op = op == WITHIN ? CONTAINS : ND_CONTAINS;
	}
	a = av->values;
	b = bv->values;
	nd = op >= ND_OVERLAP;
	for (int r = 0; r < nrows; r += 4)
	{
		int shift = r & 63, w = r >> 6;
		unsigned take = (unsigned) (active[w] >> shift) & 15;
		unsigned exact = 0, empty = 0, answer = 0;
		int ar = av->constant ? av->offset : av->offset+r;
		int br = bv->constant ? bv->offset : bv->offset+r;

		if (!take)
			continue;
		exact = flags4(a,nd ? a->nd : a->xy,ar,av->constant) &
			flags4(b,nd ? b->nd : b->xy,br,bv->constant) & take;
		if (nd)
			empty = flags4(a,a->empty,ar,av->constant) | flags4(b,b->empty,br,bv->constant);
		if (!exact)
			continue;
#ifdef GS_AVX2
		if (simd)
			answer = vector_test(op,a,ar,av->constant,b,br,bv->constant);
		else
#endif
			for (int j = 0; j < Min(4,nrows-r); j++)
				if ((exact & (1U << j)) && scalar_test(op,a,av->constant ? ar : ar+j,b,bv->constant ? br : br+j))
					answer |= 1U << j;
		known[w] |= (uint64) exact << shift;
		matches[w] |= (uint64) (answer & exact & ~empty) << shift;
	}
}

const VexecDecodedBatchOps gs_decoded_batch_ops = {
	.decode_inline = decode_inline, .supports = box_supports, .size = box_size,
	.pack = pack_boxes, .evaluate_mask = box_masks
};
