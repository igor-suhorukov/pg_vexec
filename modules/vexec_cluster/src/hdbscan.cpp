// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
#include "hdbscan.h"

#include <cmath>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <vector>

#include "cpu_hdbscan.hpp"
#include "distance.hpp"
#include "postprocess.hpp"
#ifdef HDBSCAN_HAVE_VULKAN
#include "vulkan/context.hpp"
#include "vulkan/vk_hdbscan.hpp"
#endif

namespace engine = duckdb_hdbscan;

// A backend runs one fit at a time. The callbacks in the build copies of
// the compute kernels never enter PostgreSQL or jump over C++ destructors.
using Clock = std::chrono::steady_clock;
static Clock::time_point stage_start;
VxcProfile vxc_profile;

extern "C" void
vxc_time_mark(int stage)
{
	auto now = Clock::now();
	vxc_profile.ms[stage] = std::chrono::duration<double, std::milli>(now - stage_start).count();
	stage_start = now;
}

static int gpu_step;
static bool require_vulkan;

extern "C" void
vxc_gpu_step(int step)
{
	gpu_step = step;
}

extern "C" bool
vxc_require_vulkan(void)
{
	return require_vulkan;
}

#ifdef HDBSCAN_HAVE_VULKAN
namespace duckdb_hdbscan::vk {
	void CloseInstance();
	bool SupportsFp64();
	std::string ReadLimits(VxcCapabilities &caps);
}
namespace vk = engine::vk;

static vk::Pipeline kmeans_pipelines[3];

static void
release_resources()
{
	vxc_kmeans_finish();
	for (auto &pipeline : kmeans_pipelines)
		pipeline = vk::Pipeline{};
	vk::ReleaseResources();
}

// Keep the device and pipelines local to this PostgreSQL session. Repeated
// teardown and reinitialization can exhaust driver resources. A selector
// change is safe here because no fit is in progress on the backend.
static void
select_device(const char *selector)
{
	vk::SelectDevice(selector);
	if (vk::DeviceSelectorPending())
		release_resources();
}

static bool
enable_vulkan(const VxcOptions &opts, int rows, int dim, bool medoids)
{
	if (opts.backend == VXC_CPU)
		return false;
	if (!medoids && (opts.samples > 32 || opts.samples >= rows))
	{
		if (require_vulkan)
			throw std::runtime_error("Vulkan requires min_samples <= 32 and fewer neighbors than input rows");
		return false;
	}
	// The upstream cold-device cost threshold. Naming a device allows small
	// jobs on integrated GPUs and software drivers for explicit testing.
	select_device(opts.device);
	if (!require_vulkan && !*opts.device)
	{
		double work = static_cast<double>(rows) * rows * dim;
		double threshold = vk::ContextLive() ? 1.0e9 : 3.0e10;
		if ((work < threshold && !(medoids && vxc_gpu.force_medoids)) || !vk::AutoEligible())
			return false;
	}
	auto *context = vk::Acquire();
	if (!context)
	{
		if (require_vulkan)
			throw std::runtime_error("Vulkan unavailable: " + vk::Context::LastError());
		release_resources();
		return false;
	}
	if (context->Info().software && !*opts.device)
	{
		if (require_vulkan)
			throw std::runtime_error("only software Vulkan is available; explicitly select a software device to use it");
		return false;
	}
	return true;
}
#endif

extern "C" void
vxc_release_vulkan(bool shutdown)
{
#ifdef HDBSCAN_HAVE_VULKAN
	release_resources();
	if (shutdown)
		vk::CloseInstance();
#endif
}

static engine::HdbscanCpuParams
fit_params(const VxcOptions &opts)
{
	engine::HdbscanCpuParams params;
	params.min_cluster_size = opts.min_size;
	params.min_samples = opts.samples;
	params.metric = opts.metric;
	params.alpha = opts.alpha;
	params.cluster_selection_method = opts.method;
	params.cluster_selection_epsilon = opts.epsilon;
	params.max_cluster_size = opts.max_size;
	params.allow_single_cluster = opts.allow_single;
	params.num_threads = 1;
	engine::ParseMetric(params.metric);
	return params;
}

extern "C" void
vxc_label_tree(const VxcEdge *edges, int n, const VxcOptions *opts, int64_t *labels,
			   float *probabilities, char *error, size_t size)
{
	error[0] = '\0';
	try
	{
		auto params = fit_params(*opts);
		if (n == 1)
		{
			labels[0] = -1;
			probabilities[0] = 0;
			return;
		}
		// Prim starts at vertex zero. Direct the same undirected tree
		// away from zero so the left/right order in condensation (and
		// therefore the public cluster numbers) also matches the CPU fit.
		std::vector<engine::Edge> tree;
		tree.reserve(n - 1);
		{
			std::vector<int> head(n, -1), next(2 * (n - 1)), queue{0};
			std::vector<bool> visited(n);
			visited[0] = true;
			for (int i = 0; i < n - 1; ++i)
			{
				next[2 * i] = head[edges[i].u];
				next[2 * i + 1] = head[edges[i].v];
				head[edges[i].u] = 2 * i;
				head[edges[i].v] = 2 * i + 1;
			}
			for (size_t i = 0; i < queue.size(); ++i)
			{
				int u = queue[i];
				for (int j = head[u]; j >= 0; j = next[j])
				{
					const auto &edge = edges[j / 2];
					int v = j % 2 ? edge.u : edge.v;
					if (!visited[v])
					{
						visited[v] = true;
						tree.push_back({u, v, edge.weight});
						queue.push_back(v);
					}
				}
			}
			if (int(queue.size()) != n)
				throw std::runtime_error("disconnected HDBSCAN tree");
		}
		// The shared engine records the start of hierarchy selection.
		auto saved = vxc_profile;
		auto start = stage_start;
		engine::LabelFromMst(tree, n, params, labels, probabilities);
		vxc_profile = saved;
		stage_start = start;
		if (opts->max_fraction > 0)
			engine::DropLargeClustersAsNoise(labels, probabilities, n, n, opts->max_fraction);
	}
	catch (const std::exception &e)
	{
		std::snprintf(error, size, "%s", e.what());
	}
}

extern "C" void
vxc_run_hdbscan(const float *points, int rows, int dim, const VxcOptions *options,
				int64_t *labels, float *probabilities, char *medoids, double *validity,
				char *detail, char *error, size_t size)
{
	const VxcOptions &opts = *options;

	error[0] = '\0';
	detail[0] = '\0';
	gpu_step = 0;
	vxc_profile = {};
	stage_start = Clock::now();
	require_vulkan = opts.backend == VXC_VULKAN;
	try
	{
		auto params = fit_params(opts);
#ifdef HDBSCAN_HAVE_VULKAN
		// K3 depends only on cluster membership. K1's limit on k must
		// not disable it when distances and the MST run on the CPU.
		bool use_device = enable_vulkan(opts, rows, dim, medoids != nullptr);
		params.allow_vulkan = use_device && opts.samples <= 32 && opts.samples < rows;
#else
		if (require_vulkan)
			throw std::runtime_error("built without Vulkan support (rebuild with HDBSCAN_VULKAN=1)");
#endif
		bool gpu_medoid = false;
		if (validity)
		{
			auto mst = engine::ComputeMst(points, rows, dim, params);
			vxc_time_mark(1);
			*validity = mst.empty() ? std::numeric_limits<double>::quiet_NaN() :
				engine::RelativeValidityFromMst(mst, labels, rows);
			vxc_time_mark(2);
		}
		else
		{
			engine::RunCpuHdbscan(points, rows, dim, params, labels, probabilities);
			if (opts.max_fraction > 0)
				engine::DropLargeClustersAsNoise(labels, probabilities, rows, rows, opts.max_fraction);
			vxc_time_mark(2);
			if (medoids && !vxc_cancel_pending())
			{
#ifdef HDBSCAN_HAVE_VULKAN
				if (use_device)
					gpu_medoid = vk::ComputeMedoidsGpu(points, rows, dim, labels,
													 params.metric, medoids);
#endif
				if (!gpu_medoid)
					engine::ComputeMedoidsCpu(points, rows, dim, labels, params.metric, medoids);
				vxc_time_mark(3);
			}
		}
		const char *device = "CPU";
#ifdef HDBSCAN_HAVE_VULKAN
		if (gpu_step || gpu_medoid)
			device = vk::Acquire()->Info().name.c_str();
#endif
		vxc_profile.rows = rows;
		vxc_profile.dim = dim;
		vxc_profile.gpu_step = gpu_step;
		vxc_profile.medoids = medoids != nullptr;
		vxc_profile.gpu_medoid = gpu_medoid;
		std::snprintf(vxc_profile.device, sizeof(vxc_profile.device), "%s", device);
		std::snprintf(detail, size, "%s (distances=%s, MST=%s, medoids=%s)", device,
					  gpu_step ? "vulkan" : "cpu", gpu_step == 2 ? "vulkan" : "cpu",
					  medoids ? (gpu_medoid ? "vulkan" : "cpu") : "off");
	}
	catch (const std::exception &e)
	{
		std::snprintf(error, size, "%s", e.what());
	}
	catch (...)
	{
		std::snprintf(error, size, "unknown C++ exception");
	}
	require_vulkan = false;
	if (error[0] || vxc_cancel_pending())
	{
		vxc_profile = {};
		vxc_release_vulkan(false);
	}
}

extern "C" int
vxc_list_devices(const char *selector, VxcDevice **devices, char *error, size_t size)
{
	*devices = nullptr;
	error[0] = '\0';
#ifdef HDBSCAN_HAVE_VULKAN
	try
	{
		select_device(selector);
		std::string reason;
		auto entries = vk::EnumerateDevices(reason);
		if (entries.empty())
			return 0;
		auto *out = static_cast<VxcDevice *>(std::calloc(entries.size(), sizeof(VxcDevice)));
		if (!out)
			throw std::bad_alloc();
		*devices = out;
		for (const auto &entry : entries)
		{
			const auto &info = entry.info;
			out->index = entry.index;
			std::snprintf(out->name, sizeof(out->name), "%s", info.name.c_str());
			std::snprintf(out->driver, sizeof(out->driver), "%s", info.driver.c_str());
			std::snprintf(out->type, sizeof(out->type), "%s", info.device_type.c_str());
			out->subgroup = info.subgroup_size;
			out->shared_memory = info.max_shared_memory;
			out->storage_buffer = info.max_storage_buffer_range;
			out->atomics = info.has_shader_int64 && info.has_buffer_int64_atomics;
			out->coopmat = info.has_coopmat_f16_f32;
			out->selected = entry.selected;
			++out;
		}
		return static_cast<int>(entries.size());
	}
	catch (...)
	{
		std::snprintf(error, size, "could not enumerate Vulkan devices");
	}
#endif
	return 0;
}

extern "C" void
vxc_device_info(const char *selector, bool backend_only, char *info, size_t size)
{
#ifdef HDBSCAN_HAVE_VULKAN
	try
	{
		select_device(selector);
		if (backend_only)
			std::snprintf(info, size, "%s", vk::AutoEligible() ? "vulkan" : "cpu");
		else
			std::snprintf(info, size, "%s", vk::DeviceDescription().c_str());
	}
	catch (...)
	{
		std::snprintf(info, size, "%s", backend_only ? "cpu" : "Vulkan device probe failed");
	}
#else
	std::snprintf(info, size, "%s", backend_only ? "cpu" : "built without Vulkan support");
#endif
}

extern "C" bool
vxc_get_caps(const char *device, VxcCapabilities *caps, char *error, size_t size)
{
	error[0] = '\0';
#ifdef HDBSCAN_HAVE_VULKAN
	try
	{
		select_device(device);
		auto *ctx = vk::Acquire();
		if (!ctx)
			return false;
		const auto &info = ctx->Info();
		std::snprintf(caps->name, sizeof(caps->name), "%s", info.name.c_str());
		caps->subgroup = vk::ActualSubgroupSize();
		caps->invocations = info.max_workgroup_invocations;
		caps->groups = info.max_workgroup_count_x;
		caps->fp64 = vk::SupportsFp64();
		caps->coopmat = vk::CoopmatAvailable();
		auto shapes = vk::ReadLimits(*caps);
		caps->shapes = static_cast<char *>(std::malloc(shapes.size() + 1));
		if (!caps->shapes)
			throw std::bad_alloc();
		std::memcpy(caps->shapes, shapes.c_str(), shapes.size() + 1);
		return true;
	}
	catch (...)
	{
		std::snprintf(error, size, "Vulkan capability query failed");
	}
#endif
	return false;
}

extern "C" void
vxc_support_check(int rows, int dim, int samples, const char *metric, double alpha,
				  const char *device, int p, int64_t pairs, bool *supported, char *error, size_t size)
{
	error[0] = '\0';
	try
	{
		engine::ParseMetric(metric);
#ifdef HDBSCAN_HAVE_VULKAN
		select_device(device);
		if (!vk::Acquire())
			return;
		supported[0] = vk::CoreDistsSupported(rows, dim, samples, metric);
		supported[1] = vk::MstSupported(rows, dim, samples, metric, alpha);
		supported[2] = vk::MedoidsSupported(p, dim, pairs, metric);
		supported[3] = supported[0] && std::strcmp(metric, "l1") && vk::CoopmatAvailable();
#endif
	}
	catch (const std::exception &e)
	{
		std::snprintf(error, size, "%s", e.what());
	}
	catch (...)
	{
		std::snprintf(error, size, "Vulkan support check failed");
	}
}

#include "vulkan_kmeans.inc"
