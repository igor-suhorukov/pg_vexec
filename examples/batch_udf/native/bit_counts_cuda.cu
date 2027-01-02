// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
#include <cuda_runtime.h>
#include <stdint.h>

__global__ static void
count_bits(uint32_t *values, size_t n)
{
	size_t i = blockIdx.x * blockDim.x + threadIdx.x;
	if (i < n)
		values[i] = __popc(values[i]);
}

/* Each block contributes one sum. Only the final eight bytes come back. */
__global__ static void
sum_bits(const uint32_t *values, size_t n, unsigned long long *total)
{
	__shared__ unsigned int partial[256];
	unsigned int lane = threadIdx.x;
	size_t i = (size_t) blockIdx.x * blockDim.x + lane;
	partial[lane] = i < n ? __popc(values[i]) : 0;
	for (unsigned int stride = blockDim.x / 2; stride; stride /= 2)
	{
		__syncthreads();
		if (lane < stride)
			partial[lane] += partial[lane + stride];
	}
	if (lane == 0)
		atomicAdd(total, (unsigned long long) partial[0]);
}

extern "C" const char *
bit_counts_cuda(uint32_t *values, size_t n, bool optional, bool *used, uint64_t *sum)
{
	uint32_t *buffer;
	unsigned long long *total = nullptr;
	int devices = 0;
	cudaError_t status = cudaGetDeviceCount(&devices);

	if (optional && (status == cudaErrorNoDevice || status == cudaErrorInsufficientDriver ||
					 (status == cudaSuccess && devices == 0)))
		return nullptr;
	if (status != cudaSuccess || devices == 0)
		return cudaGetErrorString(status != cudaSuccess ? status : cudaErrorNoDevice);
	status = cudaMalloc(&buffer, n * sizeof(*buffer));
	if (status != cudaSuccess)
		return cudaGetErrorString(status);
	status = cudaMemcpy(buffer, values, n * sizeof(*buffer), cudaMemcpyHostToDevice);
	if (status == cudaSuccess && sum)
		status = cudaMalloc(&total, sizeof(*total));
	if (status == cudaSuccess && sum)
		status = cudaMemset(total, 0, sizeof(*total));
	if (status == cudaSuccess)
	{
		if (sum)
			sum_bits<<<(n + 255) / 256, 256>>>(buffer, n, total);
		else
			count_bits<<<(n + 255) / 256, 256>>>(buffer, n);
		status = cudaGetLastError();
	}
	if (status == cudaSuccess)
		status = sum ? cudaMemcpy(sum, total, sizeof(*sum), cudaMemcpyDeviceToHost)
					 : cudaMemcpy(values, buffer, n * sizeof(*buffer), cudaMemcpyDeviceToHost);
	if (total)
	{
		cudaError_t freed = cudaFree(total);
		if (status == cudaSuccess)
			status = freed;
	}
	cudaError_t freed = cudaFree(buffer);
	if (status == cudaSuccess)
		status = freed;
	*used = status == cudaSuccess;
	return *used ? nullptr : cudaGetErrorString(status);
}

#include "vector_bits.h"

/* One thread per selected row. Expanded dictionary payloads and dense
 * result staging arrays are unnecessary on the host. */
__global__ static void
vector_bits(VectorBits call)
{
	int i = blockDim.x * blockIdx.x + threadIdx.x;
	if (i >= call.count)
		return;
	int row = call.rows ? call.rows[i] : call.first + i;
	int slot = call.slots ? call.slots[i] : (call.constant ? 0 : row);
	unsigned int bits = __popc(call.values[slot]);
	if (call.output)
		call.output[row] = bits;
	else
		atomicAdd((unsigned long long *) &call.sums[call.groups ? call.groups[i] : 0],
				  (unsigned long long) bits);
}

extern "C" const char *
vector_bits_cuda(const VectorBits *host, bool optional, bool *used)
{
	VectorBits device = *host;
	int devices = 0;
	cudaError_t rc = cudaGetDeviceCount(&devices);
	if (optional && (rc == cudaErrorNoDevice || rc == cudaErrorInsufficientDriver ||
					 (rc == cudaSuccess && !devices)))
		return nullptr;
	if (rc != cudaSuccess || !devices)
		return cudaGetErrorString(rc == cudaSuccess ? cudaErrorNoDevice : rc);

	/* One allocation for input, optional indices and result. */
	size_t index_bytes = (size_t) host->count * sizeof(int);
	size_t in_bytes = (size_t) host->nvalues * sizeof(uint32_t);
	size_t out_bytes = host->output ? (size_t) host->nrows * sizeof(uint32_t)
								   : (size_t) host->ngroups * sizeof(uint64_t);
	size_t inputs = in_bytes + index_bytes * (!!host->rows + !!host->slots + !!host->groups);
	size_t aligned = (inputs + 7) & ~(size_t) 7;
	char *buffer = nullptr;
	rc = cudaMalloc(&buffer, aligned + out_bytes);
	if (rc != cudaSuccess)
		return cudaGetErrorString(rc);
	char *next = buffer;
	auto upload = [&](const void *source, size_t bytes) -> void * {
		if (!source) return nullptr;
		char *address = next;
		next += bytes;
		if (rc == cudaSuccess)
			rc = cudaMemcpy(address, source, bytes, cudaMemcpyHostToDevice);
		return address;
	};
	device.values = (const uint32_t *) upload(host->values, in_bytes);
	device.rows = (const int *) upload(host->rows, index_bytes);
	device.slots = (const int *) upload(host->slots, index_bytes);
	device.groups = (const int *) upload(host->groups, index_bytes);
	device.output = host->output ? (uint32_t *) (buffer + aligned) : nullptr;
	device.sums = host->sums ? (uint64_t *) (buffer + aligned) : nullptr;
	if (rc == cudaSuccess)
		rc = cudaMemset(buffer + aligned, 0, out_bytes);
	if (rc == cudaSuccess)
	{
		vector_bits<<<(host->count + 255) / 256, 256>>>(device);
		rc = cudaGetLastError();
	}
	if (rc == cudaSuccess)
		rc = cudaMemcpy(host->output ? (void *) host->output : host->sums,
						buffer + aligned, out_bytes, cudaMemcpyDeviceToHost);
	cudaError_t freed = cudaFree(buffer);
	if (rc == cudaSuccess)
		rc = freed;
	*used = rc == cudaSuccess;
	return *used ? nullptr : cudaGetErrorString(rc);
}
