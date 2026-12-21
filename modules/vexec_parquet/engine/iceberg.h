// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "engine.h"
#include <string>

namespace vpq
{
constexpr int64_t max_metadata_bytes = 128 * 1024 * 1024;
struct MetadataFile
{
	std::string path;
	int64_t size = -1;
	std::string data;
};

void read_metadata(MetadataFile *files, int count);
std::string hadoop_metadata(const std::string &location);
std::string rest_metadata(const vpq_catalog &catalog, const std::string &table);
bool same_metadata(const vpq_iceberg *snapshot, const std::string &metadata);

vpq_iceberg *load_iceberg(const std::string &metadata, int64_t snapshot_id, int ncols,
						  const char *const *names, int *ids, int threads);
}
