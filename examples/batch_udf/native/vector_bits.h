/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VECTOR_BITS_H
#define VECTOR_BITS_H
#include <stdint.h>

/* Host buffers. Only the index vectors needed by the current call are set. */
typedef struct VectorBits
{
	const uint32_t *values;
	int nvalues;
	int count;
	int first;
	const int *rows;
	const int *slots;
	bool constant;
	int nrows;
	uint32_t *output;
	int ngroups;
	const int *groups;
	uint64_t *sums;
} VectorBits;

#ifdef __cplusplus
extern "C" {
#endif
const char *vector_bits_cuda(const VectorBits *call, bool optional, bool *used);
#ifdef __cplusplus
}
#endif
#endif
