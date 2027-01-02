// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
// Uses the same session device and teardown path as HDBSCAN.
#ifdef HDBSCAN_HAVE_VULKAN
static const uint32_t kmeans32[] = {
#include "kmeans.spv.inc"
};
static const uint32_t kmeans64[] = {
#include "kmeans64.spv.inc"
};
static const uint32_t kmeans_cm[] = {
#include "kmeans_cm.spv.inc"
};

// A local fit that fits in one batch uploads its input once. Remote
// workers see new rows on each pass and never retain a batch.
struct KmeansBuffers
{
	vk::Buffer points, centers, stage, result, download;
	bool fits_fp16 = true;
};
static std::unique_ptr<KmeansBuffers> resident;

static void
upload_points(vk::Context &ctx, vk::Buffer &target, vk::Buffer &stage,
			  const double *x, size_t count, bool fp64, bool &cm)
{
	if (!target.Valid() || !stage.Valid() || target.Size() != count * (fp64 ? 8 : 4) ||
		stage.Size() < target.Size())
		throw std::runtime_error("cannot allocate input buffers");
	if (fp64)
		std::memcpy(stage.Mapped(), x, count * sizeof(double));
	else
	{
		auto *p = static_cast<float *>(stage.Mapped());
		for (size_t i = 0; i < count; ++i)
		{
			if (cm && std::fabs(x[i]) > 65504.0)
				cm = false;
			p[i] = static_cast<float>(x[i]);
		}
	}
	if (!ctx.CopyBuffer(target, stage, target.Size()))
		throw std::runtime_error("input upload failed");
}

static void
nearest_gpu(vk::Context &ctx, const double *points, int rows, int dim, const double *centers,
			int k, bool fp64, bool coopmat, bool reuse, VxcNearest *out, char *detail, size_t size)
{
	struct FloatResult { float squared; uint32_t cluster; };
	struct Params { uint32_t rows, dim, k, first; };
	static_assert(sizeof(VxcNearest) == 16 && sizeof(FloatResult) == 8);
	const auto &info = ctx.Info();
	const uint64_t limit = info.max_storage_buffer_range;
	const size_t width = fp64 ? sizeof(double) : sizeof(float);
	const size_t bytes = rows * (fp64 ? sizeof(VxcNearest) : sizeof(FloatResult));
	if (fp64 && !vk::SupportsFp64())
		throw std::runtime_error("selected Vulkan device lacks shaderFloat64");
	if (std::max(rows, k) * width * dim > limit || bytes > limit)
		throw std::runtime_error("batch or centers exceed maxStorageBufferRange");

	KmeansBuffers temporary;
	if (reuse && !resident)
		resident = std::make_unique<KmeansBuffers>();
	auto &buffers = reuse ? *resident : temporary;
	auto &x = buffers.points;
	auto &c = buffers.centers;
	auto &result = buffers.result;
	auto &download = buffers.download;
	if (!x.Valid())
	{
		buffers.fits_fp16 = !fp64 && coopmat && vk::CoopmatAvailable() && vk::ActualSubgroupSize() >= 16;
		x = ctx.CreateBuffer(rows * width * dim, vk::BufferKind::Device);
		c = ctx.CreateBuffer(k * width * dim, vk::BufferKind::Device);
		buffers.stage = ctx.CreateBuffer(std::max(rows, k) * width * dim, vk::BufferKind::Upload);
		result = ctx.CreateBuffer(bytes, vk::BufferKind::Device);
		download = ctx.CreateBuffer(bytes, vk::BufferKind::Download);
		if (!result.Valid() || !download.Valid())
			throw std::runtime_error("cannot allocate result buffers");
		upload_points(ctx, x, buffers.stage, points, static_cast<size_t>(rows) * dim,
					  fp64, buffers.fits_fp16);
	}
	bool cm = buffers.fits_fp16;
	upload_points(ctx, c, buffers.stage, centers, static_cast<size_t>(k) * dim, fp64, cm);

	auto &pipeline = kmeans_pipelines[cm ? 2 : fp64 ? 1 : 0];
	if (!pipeline.Valid())
	{
		const uint32_t *code = cm ? kmeans_cm : fp64 ? kmeans64 : kmeans32;
		size_t len = cm ? sizeof(kmeans_cm) : fp64 ? sizeof(kmeans64) : sizeof(kmeans32);
		std::vector<vk::SpecConstant> spec;
		if (cm)
			spec.push_back({0, vk::ActualSubgroupSize()});
		pipeline = ctx.CreatePipeline(code, len / sizeof(uint32_t), 3, sizeof(Params), spec);
		if (!pipeline.Valid())
			throw std::runtime_error("cannot create K-means compute pipeline");
	}
	ctx.BindBuffers(pipeline, {&x, &c, &result});

	// Bound a single submission for cancellation and driver watchdogs.
	const uint32_t block = cm ? 16 : 64;
	const uint32_t cap = std::min<uint64_t>(info.max_workgroup_count_x,
		std::max<uint64_t>(1, 64000000ULL / dim / k / block));
	Params params{uint32_t(rows), uint32_t(dim), uint32_t(k), 0};
	while (params.first < params.rows)
	{
		uint32_t count = std::min(cap, (params.rows - params.first + block - 1) / block);
		if (!ctx.Dispatch(pipeline, &params, sizeof(params), count, 1, 1))
			throw std::runtime_error("shader dispatch failed");
		params.first += count * block;
	}
	if (!ctx.CopyBuffer(download, result, bytes))
		throw std::runtime_error("result download failed");
	if (fp64)
		std::memcpy(out, download.Mapped(), bytes);
	else
	{
		auto *p = static_cast<const FloatResult *>(download.Mapped());
		for (int i = 0; i < rows; ++i)
			out[i] = {p[i].squared, p[i].cluster, 0};
	}
	std::snprintf(detail, size, "%s (%s)", info.name.c_str(),
				  cm ? "coopmat fp16/fp32" : fp64 ? "fp64" : "fp32");
}
#endif

extern "C" void
vxc_kmeans_finish(void)
{
#ifdef HDBSCAN_HAVE_VULKAN
	resident.reset();
#endif
}

extern "C" bool
vxc_kmeans_gpu(bool fp64, bool automatic, bool coopmat, bool reuse_input, const char *device,
			   const double *points, int rows, int dim, const double *centers, int k,
			   VxcNearest *out, char *detail, size_t size)
{
#ifdef HDBSCAN_HAVE_VULKAN
	try
	{
		select_device(device);
		if (automatic && !vk::AutoEligible())
			throw std::runtime_error("no eligible Vulkan device");
		auto *ctx = vk::Acquire();
		if (!ctx)
			throw std::runtime_error(vk::Context::LastError());
		if (ctx->Info().software && !*device)
			throw std::runtime_error("software Vulkan requires an explicit device selector");
		nearest_gpu(*ctx, points, rows, dim, centers, k, fp64, coopmat, reuse_input, out, detail, size);
		return true;
	}
	catch (const std::exception &e)
	{
		std::snprintf(detail, size, "%s", e.what());
	}
	catch (...)
	{
		std::snprintf(detail, size, "Vulkan error");
	}
	release_resources();
#else
	std::snprintf(detail, size, "built without Vulkan support");
#endif
	return false;
}
