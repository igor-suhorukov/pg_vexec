// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
// Iceberg snapshot publication. Reuse prior manifests in order, then
// append this statement's manifest. Only the catalog publishes the result.
#include "iceberg.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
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
		if (count)
		{
			out.number(count);
			out.bytes(data);
			out.data.append(sync);
		}
		return std::move(out.data);
	}
};

// Iceberg bucket uses Murmur3 x86_32, seed zero. Widen int and date to
// little-endian long before hashing, including for negative source values.
uint32_t
bucket_hash(Text input)
{
	auto mix = [](uint32_t k) { return std::rotl(k * 0xcc9e2d51U, 15) * 0x1b873593U; };
	uint32_t hash = 0, len = input.size();
	while (input.size() >= 4)
	{
		uint32_t word = 0;
		for (int i = 0; i < 4; ++i)
			word |= uint32_t(uint8_t(input[i])) << (8 * i);
		hash = std::rotl(hash ^ mix(word), 13) * 5 + 0xe6546b64U;
		input.remove_prefix(4);
	}
	uint32_t tail = 0;
	for (size_t i = 0; i < input.size(); ++i)
		tail |= uint32_t(uint8_t(input[i])) << (8 * i);
	hash ^= mix(tail) ^ len;
	hash = (hash ^ (hash >> 16)) * 0x85ebca6bU;
	hash = (hash ^ (hash >> 13)) * 0xc2b2ae35U;
	return hash ^ (hash >> 16);
}

int
width_of(Text transform, Text prefix)
{
	if (!transform.starts_with(prefix) || !transform.ends_with(']'))
		return 0;
	int width;
	auto end = transform.data() + transform.size() - 1;
	auto r = std::from_chars(transform.data() + prefix.size(), end, width);
	if (r.ec != std::errc() || r.ptr != end || width <= 0)
		throw std::runtime_error("invalid Iceberg partition width");
	return width;
}

Json
partition_type(const vpq_iceberg &snapshot, const vpq_iceberg::Transform &p)
{
	auto &type = snapshot.types.at(p.source);
	auto &op = p.transform;
	bool numeric = type == "int" || type == "long";
	bool bytes = type == "string" || type == "binary";
	bool timestamp = type == "timestamp" || type == "timestamptz";
	if ((op == "year" || op == "month" || op == "day") && (type == "date" || timestamp))
		return op == "day" ? Json{{"type", "int"}, {"logicalType", "date"}} : Json("int");
	if ((op == "hour" && timestamp) ||
		(width_of(op, "bucket[") && (numeric || bytes || timestamp || type == "date" ||
									 type == "time" || type == "uuid")))
		return "int";
	if (op == "identity" || op == "void" || (width_of(op, "truncate[") && (numeric || bytes)))
	{
		if (numeric || type == "string" || type == "boolean" || type == "float" || type == "double")
			return type;
		if (type == "binary")
			return "bytes";
		if (type == "date")
			return {{"type", "int"}, {"logicalType", "date"}};
		if (type == "time")
			return {{"type", "long"}, {"logicalType", "time-micros"}};
		if (timestamp)
			return {{"type", "long"}, {"logicalType", "timestamp-micros"}, {"adjust-to-utc", type == "timestamptz"}};
	}
	throw std::runtime_error("unsupported Iceberg partition transform " + op + " on " + type);
}

struct Encoder
{
	const vpq_column_data *col = nullptr;
	int type = VPQ_T_INT32;
	Text op;
	int bucket, truncate;

	void append(Avro &tuple, int64_t row) const
	{
		if (!col || op == "void" || (col->validity && !(col->validity[row >> 3] & (1 << (row & 7)))))
		{
			tuple.number(0);
			return;
		}
		tuple.number(1);
		const auto *src = col->values;
		if (type == VPQ_T_STRING || type == VPQ_T_BINARY || type == VPQ_T_FIXED_BINARY)
		{
			Text bytes;
			if (type == VPQ_T_FIXED_BINARY)
				bytes = Text(reinterpret_cast<const char *>(src + row * 16), 16);
			else
			{
				auto offsets = reinterpret_cast<const int32_t *>(src);
				auto length = offsets[row + 1] - offsets[row];
				if (length)
					bytes = Text(reinterpret_cast<const char *>(col->data + offsets[row]), length);
			}
			if (bucket)
			{
				tuple.number((bucket_hash(bytes) & INT32_MAX) % bucket);
				return;
			}
			if (truncate && type == VPQ_T_STRING)
			{
				int remaining = truncate;
				size_t n = 0;
				while (n < bytes.size() && ((bytes[n] & 0xc0) == 0x80 || remaining-- > 0))
					++n;
				bytes = bytes.substr(0, n);
			}
			else if (truncate)
				bytes = bytes.substr(0, truncate);
			tuple.bytes(bytes);
			return;
		}
		if (type == VPQ_T_BOOL)
		{
			tuple.data.push_back((src[row >> 3] >> (row & 7)) & 1);
			return;
		}
		if (type == VPQ_T_FLOAT32 || type == VPQ_T_FLOAT64)
		{
			int size = type == VPQ_T_FLOAT32 ? 4 : 8;
			tuple.data.append(reinterpret_cast<const char *>(src + row * size), size);
			return;
		}
		int64_t v = type == VPQ_T_INT32 || type == VPQ_T_DATE32 ?
			reinterpret_cast<const int32_t *>(src)[row] : reinterpret_cast<const int64_t *>(src)[row];
		if (bucket)
		{
			char bytes[8];
			for (int i = 0; i < 8; i++)
				bytes[i] = char(uint64_t(v) >> (8 * i));
			v = (bucket_hash(Text(bytes, 8)) & INT32_MAX) % bucket;
		}
		else if (truncate)
		{
			int64_t delta = (v % truncate + truncate) % truncate;
			if (v < (type == VPQ_T_INT32 ? INT32_MIN : INT64_MIN) + delta)
				throw std::runtime_error("Iceberg truncate would overflow");
			v -= delta;
		}
		else if (op != "identity")
		{
			using namespace std::chrono;
			if (op == "hour")
				v = floor<hours>(microseconds(v)).count();
			else
			{
				if (type == VPQ_T_TIMESTAMP)
					v = floor<days>(microseconds(v)).count();
				if (op != "day")
				{
					if (v < sys_days{year::min()/January/1}.time_since_epoch().count() ||
						v > sys_days{year::max()/December/31}.time_since_epoch().count())
						throw std::runtime_error("Iceberg calendar year out of range");
					year_month_day date{sys_days{days(v)}};
					v = int(date.year()) - 1970;
					if (op == "month")
						v = v * 12 + unsigned(date.month()) - 1;
				}
			}
			if (v < INT32_MIN || v > INT32_MAX)
				throw std::runtime_error("Iceberg partition value out of range");
		}
		tuple.number(v);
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
manifest_schema(const Json &partition, bool v1)
{
	if (v1)
	{
		auto data = record("r2", {
			field(100, "file_path", "string"), field(101, "file_format", "string"),
			field(102, "partition", record("r102", partition)), field(103, "record_count", "long"),
			field(104, "file_size_in_bytes", "long"), field(105, "block_size_in_bytes", "long"),
			field(125, "lower_bounds", bounds_type(126)), field(128, "upper_bounds", bounds_type(129))});
		return record("manifest_entry", {field(0, "status", "int"), field(1, "snapshot_id", "long"),
										 field(2, "data_file", data)});
	}
	auto file = record("r2", {
		field(134, "content", "int"), field(100, "file_path", "string"), field(101, "file_format", "string"),
		field(102, "partition", record("r102", partition)), field(103, "record_count", "long"),
		field(104, "file_size_in_bytes", "long"), field(125, "lower_bounds", bounds_type(126)),
		field(128, "upper_bounds", bounds_type(129))});
	return record("manifest_entry", {
		field(0, "status", "int"), field(1, "snapshot_id", {"null", "long"}),
		field(3, "sequence_number", {"null", "long"}), field(4, "file_sequence_number", {"null", "long"}),
		field(2, "data_file", file)});
}

Json
list_schema(bool v1)
{
	if (v1)
		return record("manifest_file", {
			field(500, "manifest_path", "string"), field(501, "manifest_length", "long"),
			field(502, "partition_spec_id", "int"), field(503, "added_snapshot_id", "long"),
			field(504, "added_files_count", {"null", "int"}), field(505, "existing_files_count", {"null", "int"}),
			field(506, "deleted_files_count", {"null", "int"}), field(512, "added_rows_count", {"null", "long"}),
			field(513, "existing_rows_count", {"null", "long"}), field(514, "deleted_rows_count", {"null", "long"})});
	return record("manifest_file", {
		field(500, "manifest_path", "string"), field(501, "manifest_length", "long"),
		field(502, "partition_spec_id", "int"), field(517, "content", "int"),
		field(515, "sequence_number", "long"), field(516, "min_sequence_number", "long"),
		field(503, "added_snapshot_id", "long"), field(504, "added_files_count", "int"),
		field(505, "existing_files_count", "int"), field(506, "deleted_files_count", "int"),
		field(512, "added_rows_count", "long"), field(513, "existing_rows_count", "long"),
		field(514, "deleted_rows_count", "long")});
}

// Positions in a v2 delete file are ordered by original file URI, then
// physical row offset. Preserve each writer's URI spelling, including file://.
vpq_data_file
write_positions(const char *path, const std::string &tuple, const vpq_iceberg::Positions &by_file, bool sync)
{
	std::vector<int32_t> offsets{0};
	std::vector<int64_t> positions;
	std::string paths;
	for (auto &[uri, rows] : by_file)
		for (auto row : rows)
		{
			if (paths.size() + uri.size() > INT32_MAX)
				throw std::runtime_error("Iceberg delete paths exceed 2 GiB");
			paths.append(uri);
			offsets.push_back(paths.size());
			positions.push_back(row);
		}
	vpq_column_spec fields[2]{};
	fields[0].name = "file_path";
	fields[0].field_id = 2147483546;
	fields[0].type.id = VPQ_T_STRING;
	fields[1].name = "pos";
	fields[1].field_id = 2147483545;
	fields[1].type.id = VPQ_T_INT64;
	vpq_column_data cols[2]{};
	cols[0].values = reinterpret_cast<const uint8_t *>(offsets.data());
	cols[0].values_size = offsets.size() * sizeof(int32_t);
	cols[0].data = reinterpret_cast<const uint8_t *>(paths.data());
	cols[0].data_size = paths.size();
	cols[1].values = reinterpret_cast<const uint8_t *>(positions.data());
	cols[1].values_size = positions.size() * sizeof(int64_t);
	vpq_write_options opts{"zstd", INT32_MIN, 131072, 0, true, false, sync, nullptr, nullptr, nullptr};
	int64_t size;
	if (vpq_write_file(path, 2, fields, cols, positions.size(), &opts,
					   &size, nullptr, nullptr, nullptr) != VPQ_OK)
		throw std::runtime_error(vpq_error());
	return {path, size, int64_t(positions.size()), 0, nullptr, tuple.data(), tuple.size()};
}

std::string
sync_marker(const char *path)
{
	// The random 128-bit statement nonce starts each metadata filename.
	std::string_view name(path);
	return std::string(name.substr(name.rfind('/') + 1, 16));
}
} // namespace

// pg_lake-style expressions. Parse identifiers and positive widths only.
// Never evaluate an expression supplied through a storage option.
std::vector<vpq_iceberg::Transform>
vpq::new_spec(const char *partition, const vpq_schema_field *fields, int count)
{
	if (!partition)
		return {};
	Text input(partition);
	auto space = [&] {
		while (!input.empty() && Text(" \t\r\n").find(input.front()) != Text::npos)
			input.remove_prefix(1);
	};
	auto take = [&](char c) {
		space();
		if (!input.starts_with(c))
			return false;
		input.remove_prefix(1);
		return true;
	};
	auto identifier = [&] {
		space();
		size_t n = 0;
		for (char c : input)
		{
			if (c != '_' && !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
				!(n && c >= '0' && c <= '9'))
				break;
			++n;
		}
		if (!n)
			throw std::runtime_error("expected an Iceberg partition column or transform");
		std::string word(input.substr(0, n));
		input.remove_prefix(n);
		return word;
	};
	vpq_iceberg schema;
	std::unordered_set<std::string> names;
	do
	{
		std::string col = identifier(), op = "identity", suffix;
		if (take('('))
		{
			op = col;
			suffix = "_" + op;
			if (op == "bucket" || op == "truncate")
			{
				space();
				int width;
				auto r = std::from_chars(input.data(), input.data() + input.size(), width);
				if (r.ec != std::errc() || width <= 0)
					throw std::runtime_error("expected a positive partition width");
				input.remove_prefix(r.ptr - input.data());
				if (!take(','))
					throw std::runtime_error("expected a column after partition width");
				op += "[" + std::to_string(width) + "]";
			}
			col = identifier();
			if (!take(')'))
				throw std::runtime_error("expected closing parenthesis in Iceberg partition transform");
		}
		int source = 0;
		for (int i = 0; i < count; ++i)
			if (col == fields[i].name)
				source = i + 1;
		if (!source)
			throw std::runtime_error("unknown Iceberg partition source " + col);
		if (!names.insert(col + suffix).second)
			throw std::runtime_error("duplicate Iceberg partition name " + col + suffix);
		schema.types[source] = fields[source - 1].type;
		schema.transforms.push_back({1000 + int(schema.transforms.size()), source, col + suffix, op});
		partition_type(schema, schema.transforms.back());
	} while (take(','));
	if (!input.empty())
		throw std::runtime_error("invalid Iceberg partition expression");
	return std::move(schema.transforms);
}

void
vpq::split_data(vpq_iceberg &snapshot, int ncols, const vpq_column_spec *specs,
				const vpq_column_data *cols, int64_t nrows)
{
	if (snapshot.transforms.empty())
		return;
	snapshot.groups.clear();
	std::vector<Encoder> encoders;
	for (auto &p : snapshot.transforms)
	{
		partition_type(snapshot, p);
		auto &e = encoders.emplace_back();
		e.op = p.transform;
		e.bucket = width_of(e.op, "bucket[");
		e.truncate = width_of(e.op, "truncate[");
		for (int i = 0; i < ncols; ++i)
			if (specs[i].field_id == p.source)
			{
				e.type = specs[i].type.id;
				e.col = &cols[i];
				break;
			}
	}
	std::unordered_map<std::string, size_t> index;
	Avro key;
	for (int64_t i = 0; i < nrows; ++i)
	{
		key.data.clear();
		for (auto &encoder : encoders)
			encoder.append(key, i);
		auto [it, added] = index.try_emplace(key.data, snapshot.groups.size());
		if (added)
			snapshot.groups.push_back({key.data, {}});
		snapshot.groups[it->second].rows.push_back(i);
	}
}

void
vpq::split_deletes(vpq_iceberg &snapshot, vpq_change &change)
{
	snapshot.positions.clear();
	std::sort(change.rowids, change.rowids + change.ndeletes);
	uint64_t first = 0;
	int i = 0;
	for (auto &file : snapshot.files)
	{
		if (i < change.ndeletes && change.rowids[i] < first + file.rows)
		{
			if (file.spec != snapshot.spec || file.partition.size() != snapshot.transforms.size())
				throw std::runtime_error("cannot delete across Iceberg partition specs");
			Avro tuple;
			for (auto &p : snapshot.transforms)
			{
				const auto &value = file.partition.at(p.id);
				tuple.number(value.empty() ? 0 : 1);
				tuple.data.append(value);
			}
			auto &rows = snapshot.positions[tuple.data][file.uri];
			do
				rows.push_back(change.rowids[i++] - first);
			while (i < change.ndeletes && change.rowids[i] < first + file.rows);
		}
		first += file.rows;
	}
	if (i != change.ndeletes)
		throw std::runtime_error("invalid Iceberg delete position");
}

void
vpq::commit_iceberg(const vpq_iceberg &snapshot, const vpq_change &change)
{
	MetadataFile base{snapshot.metadata, -1, {}};
	read_metadata(&base, 1);
	auto table = metadata_json(base.data);
	const bool v1 = table.at("format-version") == 1;
	if (v1 && change.ndeletes)
		throw std::runtime_error("Iceberg position deletes require format version 2");
	const auto spec = snapshot.spec;
	const auto schema_id = v1 ? table.value("current-schema-id", 0) : table.at("current-schema-id").get<int>();
	auto seq = v1 ? int64_t(0) : table.at("last-sequence-number").get<int64_t>();
	if (seq < 0 || seq == INT64_MAX)
		throw std::runtime_error("invalid Iceberg sequence number");
	if (!v1)
		++seq;
	const auto id = change.id;
	const Json *schema = nullptr;
	if (v1 && !table.contains("schemas"))
		schema = &table.at("schema");
	else
		for (auto &candidate : table.at("schemas"))
			if (candidate.at("schema-id") == schema_id)
				schema = &candidate;
	if (!schema || snapshot.root.empty())
		throw std::runtime_error("invalid Iceberg write schema");
	Avro list;
	auto list_entry = [&](Text path, const std::array<int64_t, 12> &attrs) {
		list.bytes(path);
		for (size_t i = 0; i < attrs.size(); ++i)
		{
			if (v1 && i >= 2 && i < 5)
				continue;
			if (v1 && i >= 6)
			{
				list.number(attrs[i] < 0 ? 0 : 1);
				if (attrs[i] < 0)
					continue;
			}
			list.number(attrs[i]);
		}
	};
	// An overwrite retains the previous snapshot for time travel but
	// starts the new manifest list without old data or position deletes.
	if (!change.overwrite)
		for (auto &m : snapshot.manifests)
			list_entry(m.uri, m.attributes);

	Json partition = Json::array(), spec_fields = Json::array();
	for (auto &p : snapshot.transforms)
	{
		partition.push_back(field(p.id, p.name, Json::array({"null", partition_type(snapshot, p)})));
		spec_fields.push_back({{"field-id", p.id}, {"source-id", p.source}, {"name", p.name},
							   {"transform", p.transform}});
	}
	auto add_manifest = [&](const char *path, const vpq_data_file *files, int count, bool deletes) {
		int64_t added = 0;
		Avro manifest;
		for (int i = 0; i < count; ++i)
		{
			auto &file = files[i];
			added += file.rows;
			manifest.number(1); // ADDED
			if (!v1)
				manifest.number(1);
			manifest.number(id);
			if (!v1)
			{
				manifest.number(0); // inherit sequence numbers from the list
				manifest.number(0);
				manifest.number(deletes ? 1 : 0);
			}
			manifest.bytes(file.path);
			manifest.bytes("PARQUET");
			if (file.partition_size)
				manifest.data.append(file.partition, file.partition_size);
			manifest.number(file.rows);
			manifest.number(file.size);
			if (v1)
				manifest.number(64 * 1024 * 1024); // deprecated block size, required in v1
			manifest.bounds(file, true);
			manifest.bounds(file, false);
		}
		auto bytes = manifest.container(manifest_schema(partition, v1),
			{{"schema", schema->dump()}, {"partition-spec", spec_fields.dump()}, {"partition-spec-id", std::to_string(spec)},
			 {"format-version", v1 ? "1" : "2"}, {"content", deletes ? "deletes" : "data"}}, count, sync_marker(path));
		write_metadata(path, bytes, change.sync);
		list_entry(path, {int64_t(bytes.size()), spec, deletes ? 1 : 0, seq, seq, id, count, 0, 0, added, 0, 0});

		return added;
	};
	int64_t added = 0;
	if (change.nfiles)
		added = add_manifest(change.manifest, change.files, change.nfiles, false);
	if (change.ndeletes)
	{
		std::vector<vpq_data_file> files;
		for (auto &[tuple, by_file] : snapshot.positions)
			files.push_back(write_positions(change.delete_files[files.size()], tuple, by_file, change.sync));
		add_manifest(change.delete_manifest, files.data(), files.size(), true);
	}

	auto parent = table.contains("current-snapshot-id") && !table["current-snapshot-id"].is_null() ?
		table["current-snapshot-id"].get<int64_t>() : -1;
	auto ts = change.timestamp_ms;
	Json next = {{"sequence-number", seq}, {"snapshot-id", id}, {"timestamp-ms", ts},
				 {"manifest-list", change.list}, {"schema-id", schema_id},
				 {"summary", {{"operation", "append"}, {"added-data-files", std::to_string(change.nfiles)},
							  {"added-records", std::to_string(added)}}}};
	if (change.ndeletes)
	{
		auto &summary = next["summary"];
		summary["operation"] = change.nfiles ? "overwrite" : "delete";
		summary["added-position-deletes"] = std::to_string(change.ndeletes);
		summary["added-delete-files"] = std::to_string(snapshot.positions.size());
	}
	if (change.overwrite)
		next["summary"]["operation"] = "overwrite";
	if (parent >= 0)
		next["parent-snapshot-id"] = parent;
	if (v1)
		next.erase("sequence-number");
	auto entries = list.container(list_schema(v1),
		{{"snapshot-id", std::to_string(id)}, {"parent-snapshot-id", parent < 0 ? "null" : std::to_string(parent)},
		 {"sequence-number", std::to_string(seq)}, {"format-version", v1 ? "1" : "2"}},
		(change.overwrite ? 0 : snapshot.manifests.size()) + (change.nfiles > 0) + (change.ndeletes > 0),
		sync_marker(change.list));
	write_metadata(change.list, entries, change.sync);

	// Only a complete replacement can retire all earlier generations.
	// Refuse tables with references that would be left dangling.
	if (change.expire)
	{
		if (v1 || !change.overwrite || change.ndeletes ||
			(table.contains("refs") && (table["refs"].size() != 1 || !table["refs"].contains("main"))) ||
			!table.value("statistics", Json::array()).empty() ||
			!table.value("partition-statistics", Json::array()).empty())
			throw std::runtime_error("cannot expire shared or referenced Iceberg snapshots");
		table["metadata-log"] = Json::array();
		table["snapshots"] = Json::array();
		table["snapshot-log"] = Json::array();
	}
	else
		table["metadata-log"].push_back({{"timestamp-ms", table.at("last-updated-ms")}, {"metadata-file", snapshot.metadata}});
	table["last-updated-ms"] = ts;
	table["current-snapshot-id"] = id;
	if (!v1)
		table["last-sequence-number"] = seq;
	table["snapshots"].push_back(next);
	table["snapshot-log"].push_back({{"timestamp-ms", ts}, {"snapshot-id", id}});
	auto &main = table["refs"]["main"];
	main["snapshot-id"] = id;
	main["type"] = "branch";
	write_metadata(change.metadata, snapshot.gzip ? gzip_metadata(table.dump()) : table.dump(), change.sync);
}
