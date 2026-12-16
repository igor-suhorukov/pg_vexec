// SPDX-License-Identifier: Apache-2.0
#include "hdbscan.h"

#include <cstdio>
#include <exception>
#include "cpu_hdbscan.hpp"

// No PostgreSQL calls that can longjmp across live C++ objects.
extern "C" void
vxc_run_hdbscan(const float *points, int rows, int dim, int min_size, int samples,
                int64_t *labels, float *probabilities, char *error, size_t size)
{
	error[0] = '\0';
	try
	{
		duckdb_hdbscan::HdbscanCpuParams params;
		params.min_cluster_size = min_size;
		params.min_samples = samples;
		params.num_threads = 1;
		duckdb_hdbscan::RunCpuHdbscan(points, rows, dim, params, labels, probabilities);
	}
	catch (const std::exception &e)
	{
		std::snprintf(error, size, "%s", e.what());
	}
	catch (...)
	{
		std::snprintf(error, size, "unknown C++ exception");
	}
}
