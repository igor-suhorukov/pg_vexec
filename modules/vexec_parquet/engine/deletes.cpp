// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
// Iceberg v2 delete indexes. Read only the key columns, on demand, after
// file pruning. Positions are physical offsets in the original data file.
#include "iceberg.h"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace
{
void
check(int rc)
{
	if (rc != VPQ_OK)
		throw std::runtime_error(vpq_error());
}

void
require(bool ok, const char *message)
{
	if (!ok)
		throw std::runtime_error(message);
}

template<class T>
T
value(const vpq_array &a, int64_t i)
{
	T v;
	memcpy(&v, a.values + sizeof(T) * i, sizeof(T));
	return v;
}

bool
null_at(const vpq_array &a, int64_t i)
{
	return a.validity && !(a.validity[i >> 3] & (1 << (i & 7)));
}

std::string_view
bytes(const vpq_array &a, int64_t i)
{
	bool large = a.type.id == VPQ_T_LARGE_STRING || a.type.id == VPQ_T_LARGE_BINARY;
	int64_t start = large ? value<int64_t>(a, i) : value<int32_t>(a, i);
	int64_t end = large ? value<int64_t>(a, i + 1) : value<int32_t>(a, i + 1);
	require(start >= 0 && end >= start && end <= a.data_size, "invalid Iceberg key offsets");
	if (start == end)
		return {};
	return {reinterpret_cast<const char *>(a.data) + start, size_t(end - start)};
}

void
check_type(const vpq_type &t, const std::string &expected)
{
	bool ok = false;
	switch (t.id)
	{
		case VPQ_T_INT32: ok = expected == "int" || expected == "long"; break;
		case VPQ_T_INT64: ok = expected == "long"; break;
		case VPQ_T_BOOL: ok = expected == "boolean"; break;
		case VPQ_T_DATE32: ok = expected == "date"; break;
		case VPQ_T_TIME64: ok = expected == "time" && t.unit == VPQ_UNIT_US; break;
		case VPQ_T_TIMESTAMP:
			ok = t.unit == VPQ_UNIT_US && expected == (t.has_tz ? "timestamptz" : "timestamp");
			break;
		case VPQ_T_STRING: case VPQ_T_LARGE_STRING: ok = expected == "string"; break;
		case VPQ_T_BINARY: case VPQ_T_LARGE_BINARY: ok = expected == "binary"; break;
		case VPQ_T_FIXED_BINARY:
			ok = (expected == "uuid" && t.byte_width == 16) ||
				expected == "fixed[" + std::to_string(t.byte_width) + "]";
			break;
		case VPQ_T_DECIMAL128:
			ok = expected.starts_with("decimal(") &&
				(expected.ends_with("," + std::to_string(t.scale) + ")") ||
				 expected.ends_with(", " + std::to_string(t.scale) + ")"));
			break;
	}
	require(ok, "incompatible or unsupported Iceberg delete key type");
}

// Non-null components have a fixed width for their field ID, or a length
// prefix. Missing columns in older data files have the same key as NULL.
void
append_key(std::string &key, const vpq_array *a, int64_t row)
{
	if (!a || null_at(*a, row + a->offset))
	{
		key += '\0';
		return;
	}
	key += '\1';
	auto i = row + a->offset;
	int width;
	switch (a->type.id)
	{
		case VPQ_T_BOOL:
			key += char((a->values[i >> 3] >> (i & 7)) & 1);
			return;
		case VPQ_T_INT32:
		{
			int64_t v = value<int32_t>(*a, i);
			key.append(reinterpret_cast<const char *>(&v), sizeof(v));
			return;
		}
		case VPQ_T_BINARY: case VPQ_T_STRING: case VPQ_T_LARGE_BINARY: case VPQ_T_LARGE_STRING:
		{
			auto v = bytes(*a, i);
			auto n = v.size();
			key.append(reinterpret_cast<const char *>(&n), sizeof(n));
			key.append(v);
			return;
		}
		case VPQ_T_DATE32: width = 4; break;
		case VPQ_T_INT64: case VPQ_T_TIME64: case VPQ_T_TIMESTAMP: width = 8; break;
		case VPQ_T_FIXED_BINARY: width = a->type.byte_width; break;
		case VPQ_T_DECIMAL128: width = 16; break;
		default: throw std::runtime_error("unsupported Iceberg equality key");
	}
	key.append(reinterpret_cast<const char *>(a->values) + i * width, width);
}

using Columns = std::vector<const vpq_array *>;
constexpr int file_path_id = 2147483546;
constexpr int pos_id = 2147483545;

template<class Visit>
void
project(const vpq_iceberg &snapshot, const IcebergFile &file, const std::vector<int> &ids, Visit visit)
{
	vpq_file *f = nullptr;
	check(vpq_file_open(snapshot.grant, file.path.c_str(), file.size, INT64_MAX, &f));
	std::unique_ptr<vpq_file, decltype(&vpq_file_close)> handle(f, vpq_file_close);
	require(vpq_file_rows(f) == file.rows, "Iceberg delete projection row count mismatch");
	std::vector<int> cols, order;
	for (int id : ids)
	{
		int index = -1;
		for (int c = 0; c < vpq_file_columns(f); ++c)
		{
			const char *name;
			int fid;
			bool nullable;
			vpq_type type;
			bool flat = vpq_file_column(f, c, &name, &fid, &type, &nullable);
			require(fid > 0, "missing Parquet field ID for Iceberg delete");
			if (fid != id)
				continue;
			require(index == -1 && flat, "duplicate or nested Iceberg delete key");
			check_type(type, id == file_path_id ? "string" : id == pos_id ? "long" : snapshot.types.at(id));
			if (id == pos_id)
				require(type.id == VPQ_T_INT64, "invalid Iceberg position type");
			index = cols.size();
			cols.push_back(c);
		}
		require(index >= 0 || !file.content, "missing Iceberg delete key");
		order.push_back(index);
	}

	Columns arrays(ids.size());
	vpq_reader *reader = nullptr;
	if (!cols.empty())
		check(vpq_reader_open(f, nullptr, &reader));
	std::unique_ptr<vpq_reader, decltype(&vpq_reader_close)> input(reader, vpq_reader_close);
	int64_t base = 0;
	for (int rg = 0; rg < vpq_file_row_groups(f); ++rg)
	{
		int64_t n = vpq_file_row_group_rows(f, rg);
		vpq_chunk *chunk = nullptr;
		if (reader)
			check(vpq_reader_read(reader, rg, cols.data(), cols.size(), &chunk));
		std::unique_ptr<vpq_chunk, decltype(&vpq_chunk_release)> guard(chunk, vpq_chunk_release);
		require(!chunk || vpq_chunk_rows(chunk) == n, "invalid Iceberg delete projection");
		for (size_t i = 0; i < ids.size(); ++i)
			if (order[i] >= 0)
				arrays[i] = vpq_chunk_array(chunk, order[i]);
		for (int64_t i = 0; i < n; ++i)
			visit(arrays, i, base + i);
		base += n;
	}
}

void
load_delete(vpq_iceberg &snapshot, DeleteFile &file)
{
	if (file.loaded)
		return;
	if (file.content == 1)
	{
		file.positions.clear();
		project(snapshot, file, {file_path_id, pos_id}, [&](const Columns &cols, int64_t i, int64_t) {
			auto &paths = *cols[0];
			auto &positions = *cols[1];
			require(!null_at(paths, i + paths.offset) && !null_at(positions, i + positions.offset),
					"NULL Iceberg position delete");
			auto pos = value<int64_t>(positions, i + positions.offset);
			require(pos >= 0, "negative Iceberg position delete");
			file.positions[std::string(bytes(paths, i + paths.offset))].push_back(pos);
		});
	}
	else
	{
		std::string key;
		project(snapshot, file, file.equality_ids, [&](const Columns &cols, int64_t i, int64_t) {
			key.clear();
			for (auto col : cols)
				append_key(key, col, i);
			file.keys.insert(key);
		});
	}
	file.loaded = true;
}
} // namespace

static bool
applies(const DeleteFile &file, const IcebergFile &data)
{
	bool global = file.content == 2 && file.partition.empty();
	if (!global && (file.spec != data.spec || file.partition != data.partition))
		return false;
	return data.sequence < file.sequence || (file.content == 1 && data.sequence == file.sequence);
}

// Bind precisely the files whose contents may affect this data file.
extern "C" int
vpq_split_deletes(const vpq_iceberg *snapshot, int index, const vpq_split_io *io)
{
	for (const auto &file : snapshot->deletes)
		if (applies(file, snapshot->files.at(index)) &&
			io->read_at(io->context, file.path.c_str(), 0, 0, nullptr) != file.size)
			return VPQ_ERROR;
	return VPQ_OK;
}

void
vpq::apply_deletes(vpq_iceberg &snapshot, IcebergFile &data)
{
	std::map<std::vector<int>, std::vector<const DeleteFile *>> groups;
	std::vector<int64_t> dead;
	for (auto &file : snapshot.deletes)
	{
		if (!applies(file, data))
			continue;
		load_delete(snapshot, file);
		if (file.content == 1)
		{
			auto it = file.positions.find(data.uri);
			if (it != file.positions.end())
				dead.insert(dead.end(), it->second.begin(), it->second.end());
		}
		else
			groups[file.equality_ids].push_back(&file);
	}
	// One key projection per distinct equality tuple, even if many commits
	// produced delete files for the tuple.
	for (auto &[ids, files] : groups)
	{
		std::string key;
		project(snapshot, data, ids, [&](const Columns &cols, int64_t i, int64_t row) {
			key.clear();
			for (auto col : cols)
				append_key(key, col, i);
			for (auto file : files)
				if (file->keys.contains(key))
				{
					dead.push_back(row);
					break;
				}
		});
	}
	// Policies see the unmasked source columns, even on count(*) or when
	// PostgreSQL did not project a predicate column.
	if (snapshot.filter)
		project(snapshot, data, snapshot.filter_ids, [&](const Columns &cols, int64_t i, int64_t row) {
			if (!snapshot.filter(cols, i))
				dead.push_back(row);
		});
	std::sort(dead.begin(), dead.end());
	require(dead.empty() || dead.back() < data.rows, "Iceberg position beyond end of data file");
	dead.erase(std::unique(dead.begin(), dead.end()), dead.end());
	data.dead = std::move(dead);
	data.loaded = true;
}

namespace
{
using Json = nlohmann::json;

int
field_id(const Json &id)
{
	require(id.is_number_integer() && id > 0 && id <= INT32_MAX, "invalid restriction field ID");
	return id.get<int>();
}

// Bind the whole tree, including both arms of AND/OR, before the first
// scan. No catalog input is interpreted as SQL or a function name.
vpq_iceberg::Filter
predicate(vpq_iceberg &s, const Json &expr, const std::unordered_map<int, bool> &fields)
{
	if (expr.is_boolean())
		return [v = expr.get<bool>()](const Columns &, int64_t) { return v; };
	auto op = expr.at("type").get<std::string>();
	if ((op == "true" || op == "false") && expr.size() == 1)
		return [v = op == "true"](const Columns &, int64_t) { return v; };
	if ((op == "and" || op == "or") && expr.size() == 3)
	{
		auto left = predicate(s, expr.at("left"), fields);
		auto right = predicate(s, expr.at("right"), fields);
		return [=](const Columns &c, int64_t i) {
			return op == "and" ? left(c, i) && right(c, i) : left(c, i) || right(c, i);
		};
	}
	if (op == "not" && expr.size() == 2)
		return [child = predicate(s, expr.at("child"), fields)](const Columns &c, int64_t i) {
			return !child(c, i);
		};
	bool unary = op == "is-null" || op == "not-null";
	auto &ref = expr.at(unary ? "child" : "left");
	require(expr.size() == (unary ? 2 : 3) && ref.size() == 2 && ref.at("type") == "reference",
			"expected field reference");
	auto id = field_id(ref.at("id"));
	auto &type = s.types.at(id);
	require(fields.contains(id) && (type == "int" || type == "long" || type == "string" || type == "boolean"),
			"unsupported restriction type");
	auto &ids = s.filter_ids;
	auto col = size_t(std::find(ids.begin(), ids.end(), id) - ids.begin());
	if (col == ids.size())
		ids.push_back(id);
	if (unary)
		return [=](const Columns &c, int64_t i) {
			auto a = c[col];
			return (op == "is-null") == (!a || null_at(*a, i + a->offset));
		};
	require(op == "eq" || op == "not-eq" || op == "lt" || op == "lt-eq" ||
			op == "gt" || op == "gt-eq", "unsupported comparison");
	auto &right = expr.at("right");
	if (right.is_object())
		require(right.at("type") == "literal" && (right.size() == 2 ||
				(right.size() == 3 && right.at("data-type") == type)), "invalid literal");
	auto &lit = right.is_object() ? right.at("value") : right;
	std::string text;
	int64_t number = 0;
	if (type == "string")
		text = lit.get<std::string>();
	else if (type == "boolean")
		number = lit.get<bool>();
	else
	{
		require(lit.is_number_integer() && (!lit.is_number_unsigned() || lit.get<uint64_t>() <= INT64_MAX),
				"invalid integer literal");
		number = lit.get<int64_t>();
		require(type != "int" || (number >= INT32_MIN && number <= INT32_MAX), "literal out of range");
	}
	return [=](const Columns &c, int64_t row) {
		auto a = c[col];
		if (!a || null_at(*a, row + a->offset))
			return op == "not-eq";
		auto i = row + a->offset;
		int cmp;
		if (type == "string")
		{
			require(a->type.id == VPQ_T_STRING || a->type.id == VPQ_T_LARGE_STRING,
					"unsupported encoded filter column");
			cmp = bytes(*a, i).compare(text);
		}
		else
		{
			int64_t v = type == "boolean" ? (a->values[i >> 3] >> (i & 7)) & 1 :
				a->type.id == VPQ_T_INT32 ? value<int32_t>(*a, i) : value<int64_t>(*a, i);
			cmp = (v > number) - (v < number);
		}
		if (op == "eq") return cmp == 0;
		if (op == "not-eq") return cmp != 0;
		if (op == "lt") return cmp < 0;
		if (op == "lt-eq") return cmp <= 0;
		if (op == "gt") return cmp > 0;
		return cmp >= 0;
	};
}
} // namespace

void
vpq::bind_policy(vpq_iceberg &s, const Json &schema, const Json &rules)
{
	try
	{
		std::unordered_map<int, bool> fields;
		for (auto &field : schema.at("fields"))
		{
			auto id = field_id(field.at("id"));
			require(fields.emplace(id, field.at("required").get<bool>()).second, "duplicate field");
			require(!field.contains("initial-default"), "unsupported field default");
		}
		for (auto &[key, rule] : rules.items())
		{
			if (key == "required-row-filter")
			{
				if (!rule.is_null())
					s.filter = predicate(s, rule, fields);
				continue;
			}
			require(key == "required-column-projections" && rule.is_array(), "unknown restriction");
			for (auto &p : rule)
			{
				int id = field_id(p.at("field-id"));
				require(p.size() == 2 && fields.contains(id) && !s.masks.contains(id), "invalid projection");
				auto &action = p.at("action");
				if (action == "replace-with-null" && !fields.at(id))
					s.masks[id] = VPQ_MASK_NULL;
				else
				{
					auto &type = s.types.at(id);
					require(action == "mask-to-fixed-value" && (type == "string" || type == "int" ||
							type == "long" || type == "boolean"), "unsupported projection");
					s.masks[id] = type == "string" ? VPQ_MASK_TEXT : VPQ_MASK_ZERO;
				}
			}
		}
		s.restricted = true;
	}
	catch (const std::exception &)
	{
		throw std::runtime_error("unsupported Iceberg read restrictions");
	}
}

extern "C" vpq_mask
vpq_iceberg_mask(const vpq_iceberg *snapshot, int id)
{
	auto it = snapshot->masks.find(id);
	return it == snapshot->masks.end() ? VPQ_VISIBLE : it->second;
}
