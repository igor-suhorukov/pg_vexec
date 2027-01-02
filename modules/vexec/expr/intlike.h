/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_INTEGER_LIKE_H
#define VEXEC_INTEGER_LIKE_H

#include "port/pg_bitutils.h"

/* Shared by the expression kernel and heap's pre-deformation checks. */
typedef struct VexecIntegerLike
{
	bool		negative;
	bool		negate;
	bool		contains;
	bool		exact;
	int			nranges;
	uint64		low[20],
				high[20];
	/* A nonzero modulus selects a decimal suffix or substring. */
	uint64		modulus;
	uint64		minimum;
	uint64		digits;
	uint8		interval[64];
} VexecIntegerLike;

extern bool vexec_integer_contains(const VexecIntegerLike *p, uint64 magnitude);

static inline bool
vexec_integer_like_matches(const VexecIntegerLike *p, int64 value)
{
	uint64		magnitude = value < 0 ? (uint64) (-(value + 1)) + 1 : (uint64) value;
	bool		match = false;

	if (p->modulus)
	{
		/* The leading % absorbs the sign. A value must have enough
		 * digits, so 7 cannot match '%07' but -107 can. */
		match = p->contains ? vexec_integer_contains(p, magnitude) :
			magnitude >= p->minimum && magnitude % p->modulus == p->digits;
	}
	else if ((value < 0) == p->negative)
	{
		/* Include zero in the first bucket. A single interval already
		 * has index zero for every input. */
		int k = p->interval[pg_leftmost_one_pos64(magnitude | 1)];

		match = k < p->nranges && magnitude >= p->low[k] && magnitude <= p->high[k];
	}
	return match != p->negate;
}
#endif
