// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace vpq
{
// Fit request time = latency + bytes / bandwidth to recent completed GETs.
// The byte gap worth fetching to save one request is latency * bandwidth.
class RangeCost
{
  public:
	int64_t gap(bool parallel = false) const
	{
		std::lock_guard lock(mutex_);
		// Concurrent point reads already overlap GET latency. Avoid expanding
		// their serial prefetch at the expense of independent page requests.
		return parallel ? std::min(gap_, initial_gap) : gap_;
	}

	void observe(int64_t bytes, double seconds)
	{
		if (bytes <= 0 || !(seconds > 0) || !std::isfinite(seconds))
			return;
		std::lock_guard lock(mutex_);
		// Warm up with equally weighted observations, then decay older ones.
		samples_ = std::min(samples_ + 1, 32);
		const double weight = 1.0 / samples_;
		const double dx = bytes - mean_bytes_;
		const double dy = seconds - mean_seconds_;
		mean_bytes_ += weight * dx;
		mean_seconds_ += weight * dy;
		variance_ = (1 - weight) * (variance_ + weight * dx * dx);
		covariance_ = (1 - weight) * (covariance_ + weight * dx * dy);

		// Similar-sized reads cannot distinguish fixed latency from transfer time.
		const double spread = std::max(4096.0, mean_bytes_ / 8);
		if (samples_ < 8 || variance_ < spread * spread || covariance_ <= 0)
			return;
		const double slope = covariance_ / variance_;
		const double gap = mean_seconds_ / slope - mean_bytes_;
		if (std::isfinite(gap) && gap >= 0)
			gap_ = static_cast<int64_t>(std::clamp(gap, 4096.0, 1024.0 * 1024));
	}

  private:
	mutable std::mutex mutex_;
	int samples_ = 0;
	static constexpr int64_t initial_gap = 64 * 1024;
	int64_t gap_ = initial_gap;
	double mean_bytes_ = 0, mean_seconds_ = 0;
	double variance_ = 0, covariance_ = 0;
};
}
