/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_CLUSTER_HDBSCAN_H
#define VEXEC_CLUSTER_HDBSCAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum VxcBackend
{
	VXC_AUTO,
	VXC_CPU,
	VXC_VULKAN
} VxcBackend;

typedef struct VxcOptions
{
	VxcBackend	backend;
	const char *device;
	const char *metric;
	const char *method;
	int			min_size;
	int			samples;
	int			max_size;
	double		alpha;
	double		epsilon;
	double		max_fraction;
	bool		allow_single;
} VxcOptions;

typedef struct VxcEdge
{
	int			u;
	int			v;
	float		weight;
} VxcEdge;

typedef enum VxcTask
{
	VXC_NEIGHBORS, VXC_FARTHEST, VXC_TREE, VXC_LOCAL
} VxcTask;

void vxc_search_block(VxcTask task, const int *ids, const float *points, const float *core,
					  int n, int dim, int split, const VxcOptions *opts, int *edges,
					  float *weights, int64_t *evaluations, char *error, size_t size);
void vxc_label_tree(const VxcEdge *edges, int n, const VxcOptions *opts, int64_t *labels,
					float *probabilities, char *error, size_t size);

/* Vulkan property sizes include VK_MAX_PHYSICAL_DEVICE_NAME_SIZE and
 * the two strings from VkPhysicalDeviceDriverProperties. */
typedef struct VxcDevice
{
	int			index;
	char		name[256];
	char		driver[514];
	char		type[16];
	int			subgroup;
	int64_t		shared_memory;
	int64_t		storage_buffer;
	bool		atomics;
	bool		coopmat;
	bool		selected;
} VxcDevice;

typedef struct VxcGpuSettings
{
	bool		trace;
	bool		expanded;
	bool		coopmat;
	bool		force_medoids;
} VxcGpuSettings;

typedef struct VxcCapabilities
{
	char		name[256];
	int			subgroup;
	int			invocations;
	int64_t		groups;
	int64_t		local_bytes;
	int64_t		visible_bytes;
	bool		fp64;
	bool		coopmat;
	char	   *shapes;			/* newline-separated, owned by caller */
} VxcCapabilities;

typedef struct VxcProfile
{
	int			rows;
	int			dim;
	char		device[256];
	int			gpu_step;
	bool		medoids;
	bool		gpu_medoid;
	double		ms[4];
} VxcProfile;

typedef struct VxcNearest
{
	double		squared;
	uint32_t	cluster;
	uint32_t	padding;
} VxcNearest;

extern VxcProfile vxc_profile;
void vxc_time_mark(int stage);
bool vxc_get_caps(const char *device, VxcCapabilities *caps, char *error, size_t size);
void vxc_support_check(int rows, int dim, int samples, const char *metric, double alpha,
					   const char *device, int p, int64_t pairs, bool *supported,
					   char *error, size_t size);
void vxc_kmeans_finish(void);
bool vxc_kmeans_gpu(bool fp64, bool automatic, bool coopmat, bool reuse_input, const char *device,
					const double *points, int rows, int dim,
					const double *centers, int k, VxcNearest *out, char *detail, size_t size);

extern VxcGpuSettings vxc_gpu;
int vxc_cancel_pending(void);
void vxc_gpu_step(int step);
bool vxc_require_vulkan(void);

void vxc_run_hdbscan(const float *points, int rows, int dim, const VxcOptions *options,
					 int64_t *labels, float *probabilities, char *medoids, double *validity,
					 char *detail, char *error, size_t size);
int vxc_list_devices(const char *selector, VxcDevice **devices, char *error, size_t size);
void vxc_device_info(const char *selector, bool backend_only, char *info, size_t size);
void vxc_release_vulkan(bool shutdown);
#ifdef __cplusplus
}
#endif

#endif
