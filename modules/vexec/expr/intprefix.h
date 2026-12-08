/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_INTEGER_PREFIX_H
#define VEXEC_INTEGER_PREFIX_H

/* Shared by the expression kernel and heap's pre-deformation checks. */
typedef struct VexecIntegerPrefix
{
 bool negative, negate;
 int nranges;
 uint64 low[20], high[20];
} VexecIntegerPrefix;

static inline bool
vexec_integer_prefix_matches(const VexecIntegerPrefix *p, int64 value)
{
 uint64 magnitude = value < 0 ? (uint64) (-(value + 1)) + 1 : (uint64) value;
 bool match = false;

 if ((value < 0) == p->negative)
  for (int k = 0; k < p->nranges; k++)
  {
   if (magnitude < p->low[k]) break;
   if (magnitude <= p->high[k]) { match = true; break; }
  }
 return match != p->negate;
}
#endif
