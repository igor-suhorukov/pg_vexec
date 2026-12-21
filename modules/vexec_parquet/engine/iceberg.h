// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "engine.h"
#include <array>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct IcebergFile
{
	std::string path;
	std::string uri;
	int64_t size = -1;
	int64_t rows = -1;
	int64_t sequence = -1;
	int64_t spec = 0;
	int64_t content = 0;
	std::map<int, std::string> partition;
	std::vector<vpq_bound> bounds;
	std::vector<int> equality_ids;
	std::vector<int64_t> dead;
	bool loaded = false;
};

struct DeleteFile : IcebergFile
{
	std::unordered_map<std::string, std::vector<int64_t>> positions;
	std::unordered_set<std::string> keys;
};

struct vpq_iceberg
{
	std::string metadata;
	std::string root;
	bool projected = false;
	std::unordered_set<int> required;
	struct Manifest
	{
		std::string uri;
		std::array<int64_t, 12> attributes{};
	};
	std::vector<Manifest> manifests;
	std::vector<IcebergFile> files;
	std::vector<DeleteFile> deletes;
	std::unordered_map<int, std::string> types;
	struct Children
	{
		int key;
		int value;
		bool required;
	};
	std::unordered_map<int, Children> children;
};

namespace vpq
{
constexpr int64_t max_metadata_bytes = 128 * 1024 * 1024;
struct MetadataFile
{
	std::string path;
	int64_t size = -1;
	std::string data;
	int64_t sequence = 0;
	int64_t spec = 0;
	bool deletes = false;
};

void apply_deletes(vpq_iceberg &snapshot, IcebergFile &data);
void commit_iceberg(const vpq_iceberg &snapshot, const vpq_change &change);
void create_iceberg(const std::string &root, const char *path, const char *uuid, int64_t ms,
					const vpq_schema_field *fields, int count, bool sync);
void write_metadata(const std::string &path, const std::string &data, bool sync);
void read_metadata(MetadataFile *files, int count);
std::string hadoop_metadata(const std::string &location);
std::string rest_metadata(const vpq_catalog &catalog, const std::string &table);
void publish(const vpq_catalog &catalog, const vpq_rest_change *changes, int count,
			  bool *preserve, bool *conflict);
bool same_metadata(const vpq_iceberg *snapshot, const std::string &metadata);

vpq_iceberg *load_iceberg(const std::string &metadata, int64_t snapshot_id, int ncols,
						  const char *const *names, int *ids, int threads);
}
