// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
#pragma once

#include "engine.h"
#include <nlohmann/json_fwd.hpp>
#include <array>
#include <functional>
#include <map>
#include <string>
#include <string_view>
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
	const vpq_grant *grant = nullptr;
	using Filter = std::function<bool(const std::vector<const vpq_array *> &, int64_t)>;
	bool restricted = false;
	Filter filter;
	std::vector<int> filter_ids;
	std::unordered_map<int, vpq_mask> masks;
	int64_t snapshot_id = -1;
	std::string table_uuid;
	int64_t schema_id = -1;
	std::string metadata;
	std::string root;
	bool gzip = false;
	bool projected = false;
	int spec = 0;
	struct Transform
	{
		int id, source;
		std::string name, transform;
	};
	std::vector<Transform> transforms;
	// Scratch groups belong to the pinned snapshot, including on PG errors.
	struct Group
	{
		std::string tuple;
		std::vector<int64_t> rows;
	};
	std::vector<Group> groups;
	using Positions = std::map<std::string_view, std::vector<int64_t>>;
	std::map<std::string, Positions> positions;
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
	std::vector<std::pair<int, std::string>> fields;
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

nlohmann::json metadata_json(std::string_view bytes);
std::string gzip_metadata(std::string data);
void bind_policy(vpq_iceberg &snapshot, const nlohmann::json &schema, const nlohmann::json &rules);
void apply_deletes(vpq_iceberg &snapshot, IcebergFile &data);
void commit_iceberg(const vpq_iceberg &snapshot, const vpq_change &change);
void split_deletes(vpq_iceberg &snapshot, vpq_change &change);
std::vector<vpq_iceberg::Transform> new_spec(const char *partition, const vpq_schema_field *fields, int count);
void split_data(vpq_iceberg &snapshot, int ncols, const vpq_column_spec *specs,
				const vpq_column_data *cols, int64_t nrows);
void create_iceberg(const std::string &root, const char *path, const char *uuid, int64_t ms,
					const vpq_schema_field *fields, int count, const char *partition, bool sync);
void write_metadata(const std::string &path, const std::string &data, bool sync);
void read_metadata(MetadataFile *files, int count, const vpq_grant *grant = nullptr);
std::string hadoop_metadata(const std::string &location);
void discover(vpq_catalog &catalog);
void load_generic(const vpq_catalog &catalog, const char *table, vpq_grant &grant);
std::string rest_metadata(const vpq_catalog &catalog, const std::string &table, vpq_grant *grant, char *policy);
void publish(const vpq_catalog &catalog, vpq_rest_change *changes, int count,
			  bool *preserve, bool *conflict);
bool same_metadata(const vpq_iceberg *snapshot, const std::string &metadata);

vpq_iceberg *load_iceberg(const std::string &metadata, const char *policy, int64_t snapshot_id, const char *ref, int ncols,
						  const char *const *names, int *ids, int threads);
}
