/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_CLUSTER_HDBSCAN_H
#define VEXEC_CLUSTER_HDBSCAN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
int vxc_cancel_pending(void);
void vxc_run_hdbscan(const float *points, int rows, int dim, int min_size, int samples,
					 int64_t *labels, float *probabilities, char *error, size_t size);
#ifdef __cplusplus
}
#endif

#endif
