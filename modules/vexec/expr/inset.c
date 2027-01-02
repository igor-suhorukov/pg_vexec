/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * inset.c
 *	  An IN list's constants as a set (inset.h).
 *
 * A set's slots are sized when it is made, for the keys it is given at
 * most, so it never grows: at least twice that many and at least 16, a
 * power of two.  An ints or bytes set keeps a key once, however often the
 * list repeats it; a hashed set keeps each, since only its caller can tell
 * two of them equal, and a repeated key costs a slot and nothing else.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#ifdef USE_AVX2_WITH_RUNTIME_CHECK
#include <immintrin.h>
#include "port/pg_cpu.h"
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "port/pg_bitutils.h"
#include "utils/memutils.h"

#include "vexec.h"
#include "batch/batch.h"
#include "expr/inset.h"

/* A set for at most maxkeys keys, empty, in mcxt. */
VexecInSet *
vexec_inset_create(MemoryContext mcxt, VexecInSetKind kind, int maxkeys)
{
	VexecInSet *s = MemoryContextAllocZero(mcxt, sizeof(VexecInSet));
	uint64		nslots = 16;
	uint32		i;

	while (nslots < (uint64) Max(maxkeys, 1) * 2)
		nslots <<= 1;
	s->kind = kind;
	s->maxkeys = maxkeys;
	s->mask = (uint32) (nslots - 1);
	s->mcxt = mcxt;
	s->min = PG_INT64_MAX;
	s->max = PG_INT64_MIN;
	switch (kind)
	{
		case VEXEC_INSET_INTS:
			s->ints = MemoryContextAllocExtended(mcxt, sizeof(int64) * nslots, MCXT_ALLOC_HUGE);
			s->used = MemoryContextAllocExtended(mcxt, nslots, MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
			break;
		case VEXEC_INSET_BYTES:
			s->bytes = MemoryContextAllocExtended(mcxt, sizeof(VexecInSetBytes) * nslots,
												  MCXT_ALLOC_HUGE);
			for (i = 0; i <= s->mask; i++)
				s->bytes[i].len = -1;
			break;
		case VEXEC_INSET_HASHED:
			s->hashed = MemoryContextAllocExtended(mcxt, sizeof(VexecInSetHashed) * nslots,
												   MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
			break;
	}
	return s;
}

#ifdef USE_AVX2_WITH_RUNTIME_CHECK
/* OR the comparisons before packing their sign bits. As in k_compare.c,
 * fixed-width equality cannot raise. Mask off inactive results and never
 * load a vector past the end of the last word. */
pg_attribute_target("avx2")
static void
small_i4_avx2(const int32 *keys, int nkeys, const int32 *values,
			  const uint64 *active, uint64 *found, int nrows)
{
	for (int w = 0; w < VEXEC_WORDS(nrows); w++)
	{
		const int32 *v = values + 64 * w;
		int			count = Min(64, nrows - 64 * w);
		uint64		word = 0;
		int			j = 0;

		if (!active[w])
			continue;
		for (; j + 16 <= count; j += 16)
		{
			__m256i		x = _mm256_loadu_si256((const __m256i *) (v + j));
			__m256i		y = _mm256_loadu_si256((const __m256i *) (v + j + 8));
			__m256i		first = _mm256_set1_epi32(keys[0]);
			__m256i		a = _mm256_cmpeq_epi32(x, first);
			__m256i		b = _mm256_cmpeq_epi32(y, first);

			/* A run of the first key needs no further comparisons. */
			if (_mm256_movemask_epi8(_mm256_and_si256(a, b)) == -1)
			{
				word |= UINT64CONST(0xffff) << j;
				continue;
			}
			for (int k = 1; k < nkeys; k++)
			{
				__m256i		key = _mm256_set1_epi32(keys[k]);

				a = _mm256_or_si256(a, _mm256_cmpeq_epi32(x, key));
				b = _mm256_or_si256(b, _mm256_cmpeq_epi32(y, key));
			}
			word |= (uint64) _mm256_movemask_ps(_mm256_castsi256_ps(a)) << j;
			word |= (uint64) _mm256_movemask_ps(_mm256_castsi256_ps(b)) << (j + 8);
		}
		for (; j < count; j++)
			if (active[w] & (UINT64CONST(1) << j))
				for (int k = 0; k < nkeys; k++)
					word |= (uint64) (v[j] == keys[k]) << j;
		found[w] = word & active[w];
	}
}
#endif

/* The caller supplies zeroed result words for = ANY or <> ALL. A NULL
 * element leaves a non-match unknown, as in the large-list lookup. */
bool
vexec_inset_small_i4(VexecVec *const *elems, int nelems, const int32 *values,
					 const uint64 *active, uint64 *found, uint64 *nulls, int nrows)
{
#ifdef USE_AVX2_WITH_RUNTIME_CHECK
	int32		keys[VEXEC_INSET_MIN - 1];
	int			nkeys = 0;

	if (nelems >= VEXEC_INSET_MIN || !x86_feature_available(PG_AVX2))
		return false;
	for (int i = 0; i < nelems; i++)
	{
		if (elems[i] == NULL)
			continue;
		if (elems[i]->shape.layout != VEXEC_FIXED || elems[i]->shape.width != sizeof(int32))
			return false;
		keys[nkeys++] = *(const int32 *) elems[i]->values;
	}
	if (nkeys < nelems)
		memcpy(nulls, active, VEXEC_WORDS(nrows) * sizeof(uint64));
	if (nkeys)
		small_i4_avx2(keys, nkeys, values, active, found, nrows);
	return true;
#else
	return false;
#endif
}

/* All 64 values must be live. Each sign bit represents one comparison. */
#ifdef __SSE2__
static inline uint64
range_word_i4(const int32 *v, int32 lo, int32 hi)
{
	__m128i		lower = _mm_set1_epi32(lo);
	__m128i		upper = _mm_set1_epi32(hi);
	uint64		word = 0;

	for (int j = 0; j < 64; j += 4)
	{
		__m128i		x = _mm_loadu_si128((const __m128i *) (v + j));
		__m128i		outside = _mm_or_si128(_mm_cmpgt_epi32(lower, x),
										   _mm_cmpgt_epi32(x, upper));

		word |= (uint64) _mm_movemask_ps(_mm_castsi128_ps(outside)) << j;
	}
	return ~word;
}
#endif

/*
 * With no prior range check, steer out-of-range offsets to word zero
 * and discard the bit. Unsigned subtraction also rejects values below lo.
 */
static inline uint64
bitmap_word_i4(const uint64 *bits, const int32 *v, uint64 mask,
			   int32 lo, uint32 span, bool in_range)
{
	uint64		word = 0;

	for (; mask; mask &= mask - 1)
	{
		int			j = pg_rightmost_one_pos64(mask);
		uint32		pos = (uint32) v[j] - (uint32) lo;
		uint32		valid = in_range || pos <= span;
		uint32		index = (pos >> 6) & -valid;

		word |= ((bits[index] >> (pos & 63)) & valid) << j;
	}
	return word;
}

/*
 * The caller checked that both endpoints fit int4. Bitmap spans are
 * bounded by VEXEC_INSET_BITMAP_BITS. With as many distinct non-NULL
 * keys as values in the range, the range check alone is exact.
 */
void
vexec_inset_bitmap_i4(const VexecInSet *s, const int32 *values,
					  const uint64 *active, uint64 *found, int nrows)
{
	int32		lo = s->min;
	int32		hi = s->max;
	bool		dense = hi - lo == s->nkeys - 1;

	for (int w = 0; w < VEXEC_WORDS(nrows); w++)
	{
		const int32 *v = values + 64 * w;
		uint64		mask = active[w];

#ifdef __SSE2__
		if (mask == ~UINT64CONST(0))
		{
			mask = range_word_i4(v, lo, hi);
			found[w] = dense || !mask ? mask :
				bitmap_word_i4(s->bits, v, mask, lo, hi - lo, true);
			continue;
		}
#endif
		if (dense)
		{
			uint64		word = 0;

			for (; mask; mask &= mask - 1)
			{
				int			j = pg_rightmost_one_pos64(mask);

				word |= (uint64) (v[j] >= lo && v[j] <= hi) << j;
			}
			found[w] = word;
		}
		else
			found[w] = bitmap_word_i4(s->bits, v, mask, lo, hi - lo, false);
	}
}

static void
inset_add_int(VexecInSet *s, int64 key)
{
	uint32		i;

	Assert(s->kind == VEXEC_INSET_INTS && s->nkeys < s->maxkeys);
	for (i = vexec_inset_mix64((uint64) key) & s->mask; s->used[i]; i = (i + 1) & s->mask)
		if (s->ints[i] == key)
			return;
	s->ints[i] = key;
	s->used[i] = 1;
	s->nkeys++;
	s->min = Min(s->min, key);
	s->max = Max(s->max, key);
}

/* The key's bytes are copied into the set's memory. */
void
vexec_inset_add_bytes(VexecInSet *s, const char *p, int len)
{
	uint32		hash = vexec_hash_bytes(p, len);
	uint32		i;
	VexecInSetBytes *slot;

	Assert(s->kind == VEXEC_INSET_BYTES && s->nkeys < s->maxkeys && len >= 0);
	for (i = vexec_inset_mix32(hash) & s->mask; s->bytes[i].len >= 0; i = (i + 1) & s->mask)
	{
		VexecInSetBytes *b = &s->bytes[i];

		if (vexec_inset_bytes_equal(b, hash, p, len))
			return;
	}
	slot = &s->bytes[i];
	slot->hash = hash;
	slot->len = len;
	if (len > (int) sizeof(slot->key.local))
	{
		slot->key.ptr = MemoryContextAlloc(s->mcxt, len);
		memcpy(slot->key.ptr, p, len);
	}
	else if (len > 0)
		memcpy(slot->key.local, p, len);
	s->lens |= UINT64CONST(1) << Min(len, 63);
	s->nkeys++;
}

/* The value is kept as it is given: the caller keeps what it points to. */
void
vexec_inset_add_hashed(VexecInSet *s, uint32 hash, Datum value)
{
	uint32		i;

	Assert(s->kind == VEXEC_INSET_HASHED && s->nkeys < s->maxkeys);
	for (i = vexec_inset_mix32(hash) & s->mask; s->hashed[i].used; i = (i + 1) & s->mask)
		;
	s->hashed[i].hash = hash;
	s->hashed[i].used = true;
	s->hashed[i].value = value;
	s->nkeys++;
}

/* Choose the representation before allocating slots. The subtraction stays
 * unsigned so a list spanning both int64 extremes cannot overflow. */
VexecInSet *
vexec_inset_build_ints(MemoryContext mcxt, const int64 *values, int n, bool allow_hash)
{
	int64		lo = PG_INT64_MAX;
	int64		hi = PG_INT64_MIN;
	VexecInSet *s;

	for (int i = 0; i < n; i++)
	{
		lo = Min(lo, values[i]);
		hi = Max(hi, values[i]);
	}
	if (n > 0 && (uint64) hi - (uint64) lo < VEXEC_INSET_BITMAP_BITS)
	{
		Size		words = (((uint64) hi - (uint64) lo) >> 6) + 1;

		s = MemoryContextAllocZero(mcxt, sizeof(*s));
		s->kind = VEXEC_INSET_INTS;
		s->min = lo;
		s->max = hi;
		s->bits = MemoryContextAllocZero(mcxt, words * sizeof(uint64));
		for (int i = 0; i < n; i++)
		{
			uint64		k = (uint64) values[i] - (uint64) lo;
			uint64		mask = UINT64CONST(1) << (k & 63);

			s->nkeys += (s->bits[k >> 6] & mask) == 0;
			s->bits[k >> 6] |= mask;
		}
		return s;
	}
	if (!allow_hash)
		return NULL;
	s = vexec_inset_create(mcxt, VEXEC_INSET_INTS, n);
	for (int i = 0; i < n; i++)
		inset_add_int(s, values[i]);
	return s;
}
