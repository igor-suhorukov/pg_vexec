/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_INTEGER_LIKE_H
#define VEXEC_INTEGER_LIKE_H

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
		for (int k = 0; k < p->nranges; k++)
		{
			/* The ranges are disjoint and increasing. Only the first
			 * upper bound that reaches this value needs a lower check. */
			if (magnitude <= p->high[k])
			{
				match = magnitude >= p->low[k];
				break;
			}
		}
	}
	return match != p->negate;
}
#endif
