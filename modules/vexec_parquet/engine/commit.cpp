// SPDX-License-Identifier: Apache-2.0
// Iceberg v2, unpartitioned tables. Reuse prior manifests in order, then
// append this statement's manifest. Only the catalog publishes the result.
#include "iceberg.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <stdexcept>
#include <string_view>

namespace
{
using Json = nlohmann::json;
using Text = std::string_view;

struct Avro
{
	std::string data;

	void number(int64_t n)
	{
		uint64_t u = (uint64_t(n) << 1) ^ uint64_t(-(n < 0));
		while (u >= 128)
		{
			data += char((u & 127) | 128);
			u >>= 7;
		}
		data += char(u);
	}

	void bytes(Text s)
	{
		number(s.size());
		data.append(s);
	}

	void bounds(const vpq_data_file &file, bool lower)
	{
		number(file.nbounds ? 1 : 0);
		if (!file.nbounds)
			return;
		number(file.nbounds);
		for (int i = 0; i < file.nbounds; ++i)
		{
			auto &b = file.bounds[i];
			uint64_t value = lower ? b.lo : b.hi;
			number(b.field_id);
			number(b.width);
			for (int j = 0; j < b.width; ++j)
				data += char(value >> (8 * j));
		}
		number(0);
	}

	std::string container(const Json &schema, std::map<std::string, std::string> properties,
						  int64_t count, Text sync) const
	{
		Avro out;
		out.data = "Obj\1";
		properties["avro.schema"] = schema.dump();
		properties["avro.codec"] = "null";
		out.number(properties.size());
		for (auto &[key, value] : properties)
		{
			out.bytes(key);
			out.bytes(value);
		}
		out.number(0);
		out.data.append(sync);
		out.number(count);
		out.bytes(data);
		out.data.append(sync);
		return std::move(out.data);
	}
};

Json
field(int id, Text name, Json type)
{
	return {{"name", name}, {"type", type}, {"field-id", id}};
}

Json
record(Text name, Json fields)
{
	return {{"type", "record"}, {"name", name}, {"fields", fields}};
}

Json
bounds_type(int id)
{
	auto pair = record("k" + std::to_string(id) + "_v" + std::to_string(id + 1),
					   {field(id, "key", "int"), field(id + 1, "value", "bytes")});
	return Json::array({"null", Json{{"type", "array"}, {"logicalType", "map"}, {"items", pair}}});
}

Json
manifest_schema()
{
	auto file = record("r2", {
		field(134, "content", "int"), field(100, "file_path", "string"), field(101, "file_format", "string"),
		field(102, "partition", record("r102", Json::array())), field(103, "record_count", "long"),
		field(104, "file_size_in_bytes", "long"), field(125, "lower_bounds", bounds_type(126)),
		field(128, "upper_bounds", bounds_type(129))});
	return record("manifest_entry", {
		field(0, "status", "int"), field(1, "snapshot_id", {"null", "long"}),
		field(3, "sequence_number", {"null", "long"}), field(4, "file_sequence_number", {"null", "long"}),
		field(2, "data_file", file)});
}

Json
list_schema()
{
	return record("manifest_file", {
		field(500, "manifest_path", "string"), field(501, "manifest_length", "long"),
		field(502, "partition_spec_id", "int"), field(517, "content", "int"),
		field(515, "sequence_number", "long"), field(516, "min_sequence_number", "long"),
		field(503, "added_snapshot_id", "long"), field(504, "added_files_count", "int"),
		field(505, "existing_files_count", "int"), field(506, "deleted_files_count", "int"),
		field(512, "added_rows_count", "long"), field(513, "existing_rows_count", "long"),
		field(514, "deleted_rows_count", "long")});
}

std::string
sync_marker(const char *path)
{
	// The random 128-bit statement nonce starts each metadata filename.
	std::string_view name(path);
	return std::string(name.substr(name.rfind('/') + 1, 16));
}
} // namespace

void
vpq::commit_iceberg(const vpq_iceberg &snapshot, const vpq_change &change)
{
	MetadataFile base{snapshot.metadata, -1, {}};
	read_metadata(&base, 1);
	auto table = Json::parse(base.data);
	const auto spec = table.at("default-spec-id").get<int>();
	const auto schema_id = table.at("current-schema-id").get<int>();
	auto seq = table.at("last-sequence-number").get<int64_t>();
	if (seq < 0 || seq == INT64_MAX)
		throw std::runtime_error("invalid Iceberg sequence number");
	++seq;
	const auto id = change.id;
	auto &&schemas = table.at("schemas");
	auto schema = std::find_if(schemas.begin(), schemas.end(), [&](const auto &s) {
		return s.at("schema-id") == schema_id;
	});
	if (schema == schemas.end() || snapshot.root.empty())
		throw std::runtime_error("invalid Iceberg write schema");
	Avro list;
	for (auto &m : snapshot.manifests)
	{
		list.bytes(m.uri);
		for (auto v : m.attributes)
			list.number(v);
	}

	int64_t added = 0;
	Avro manifest;
	for (int i = 0; i < change.nfiles; ++i)
	{
		auto &file = change.files[i];
		added += file.rows;
		manifest.number(1); // ADDED
		manifest.number(1);
		manifest.number(id);
		manifest.number(0); // inherit sequence numbers from the list
		manifest.number(0);
		manifest.number(0); // DATA
		manifest.bytes(file.path);
		manifest.bytes("PARQUET");
		manifest.number(file.rows);
		manifest.number(file.size);
		manifest.bounds(file, true);
		manifest.bounds(file, false);
	}
	auto bytes = manifest.container(manifest_schema(),
		{{"schema", schema->dump()}, {"partition-spec", "[]"}, {"partition-spec-id", std::to_string(spec)},
		 {"format-version", "2"}, {"content", "data"}}, change.nfiles, sync_marker(change.manifest));
	write_metadata(change.manifest, bytes, change.sync);
	list.bytes(change.manifest);
	for (auto v : std::array<int64_t, 12>{int64_t(bytes.size()), spec, 0, seq, seq, id,
										 change.nfiles, 0, 0, added, 0, 0})
		list.number(v);

	auto parent = table.contains("current-snapshot-id") && !table["current-snapshot-id"].is_null() ?
		table["current-snapshot-id"].get<int64_t>() : -1;
	auto ts = change.timestamp_ms;
	Json next = {{"sequence-number", seq}, {"snapshot-id", id}, {"timestamp-ms", ts},
				 {"manifest-list", change.list}, {"schema-id", schema_id},
				 {"summary", {{"operation", "append"}, {"added-data-files", std::to_string(change.nfiles)},
							  {"added-records", std::to_string(added)}}}};
	if (parent >= 0)
		next["parent-snapshot-id"] = parent;
	auto entries = list.container(list_schema(),
		{{"snapshot-id", std::to_string(id)}, {"parent-snapshot-id", parent < 0 ? "null" : std::to_string(parent)},
		 {"sequence-number", std::to_string(seq)}, {"format-version", "2"}},
		snapshot.manifests.size() + 1, sync_marker(change.list));
	write_metadata(change.list, entries, change.sync);

	table["metadata-log"].push_back({{"timestamp-ms", table.at("last-updated-ms")}, {"metadata-file", snapshot.metadata}});
	table["last-updated-ms"] = ts;
	table["current-snapshot-id"] = id;
	table["last-sequence-number"] = seq;
	table["snapshots"].push_back(next);
	table["snapshot-log"].push_back({{"timestamp-ms", ts}, {"snapshot-id", id}});
	auto &main = table["refs"]["main"];
	main["snapshot-id"] = id;
	main["type"] = "branch";
	write_metadata(change.metadata, table.dump(), change.sync);
}
