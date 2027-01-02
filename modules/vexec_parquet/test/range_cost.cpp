// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
#include "../engine/range_cost.h"
#include <cassert>
#include <limits>

static void
sample(vpq::RangeCost &cost, double latency, double throughput)
{
	for (int i = 0; i < 512; i++)
	{
		int64_t bytes = (i % 4 + 1) * 32768;
		cost.observe(bytes, latency + bytes / throughput);
	}
}

int
main()
{
	vpq::RangeCost cost;
	for (int i = 0; i < 100; i++)
		cost.observe(16384, 0.1);
	assert(cost.gap() == 65536);
	constexpr double bandwidth = 16 * 1024 * 1024;
	sample(cost, 0.125, bandwidth);
	assert(cost.gap() == 1024 * 1024);
	assert(cost.gap(true) == 65536);
	sample(cost, 0.03125, bandwidth);
	assert(std::abs(cost.gap() - 524288) <= 1);
	sample(cost, 0.0001, bandwidth);
	assert(cost.gap() == 4096);
	cost.observe(1048576, std::numeric_limits<double>::infinity());
	cost.observe(0, 10);
	assert(cost.gap() == 4096);
}
