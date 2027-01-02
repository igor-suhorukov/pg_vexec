// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
// Read the immutable metadata chain of one Iceberg snapshot. The Avro
// projection below understands the writer schemas used by Iceberg v1/v2.
// Compile a schema once per container, skip unused values in place and
// retain only the file list and conservative bounds for declared columns.
#include "iceberg.h"

#include <nlohmann/json.hpp>
#include <curl/curl.h>
#include <snappy.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <charconv>
#include <ctime>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
using Json = nlohmann::json;
using Bytes = std::string_view;

void
require(bool ok, const char *message)
{
	if (!ok)
		throw std::runtime_error(message);
}

Json
parse_json(Bytes bytes)
{
	return Json::parse(bytes, [](int depth, Json::parse_event_t, Json &) {
		require(depth < 64, "Iceberg JSON is too deeply nested");
		return true;
	});
}

int64_t
number(const Json &v)
{
	require(v.is_number_integer() && (!v.is_number_unsigned() || v.get<uint64_t>() <= INT64_MAX),
			"invalid integer in Iceberg metadata");
	return v.get<int64_t>();
}

// Avro binary encoding. Lengths and counts are signed zigzag longs, including
// negative counts followed by a byte length for blocked arrays and maps.
struct Cursor
{
	Bytes rest;

	Bytes take(int64_t n)
	{
		require(n >= 0 && uint64_t(n) <= rest.size(), "invalid Avro length or truncated container");
		auto result = rest.substr(0, n);
		rest.remove_prefix(n);
		return result;
	}

	int64_t integer()
	{
		uint64_t u = 0;

		for (int shift = 0; shift <= 63; shift += 7)
		{
			auto byte = uint8_t(take(1)[0]);
			require(shift < 63 || byte <= 1, "invalid Avro integer");
			u |= uint64_t(byte & 127) << shift;
			if (byte < 128)
				return int64_t(u >> 1) ^ -int64_t(u & 1);
		}
		throw std::runtime_error("invalid Avro integer");
	}

	Bytes bytes() { return take(integer()); }

	template<class F>
	void array(F item)
	{
		while (auto count = integer())
		{
			require(count >= -vpq::max_metadata_bytes && count <= vpq::max_metadata_bytes,
					"invalid Avro array count");
			if (count < 0)
			{
				Cursor block{bytes()};
				for (; count < 0; ++count)
					item(block);
				require(block.rest.empty(), "incorrect Avro array block size");
			}
			else
				for (; count > 0; --count)
					item(*this);
		}
	}
};

std::string
decompress(Bytes codec, Bytes block)
{
	std::string out;

	if (codec == "snappy")
	{
		size_t size;
		require(block.size() >= 4 &&
				snappy::GetUncompressedLength(block.data(), block.size() - 4, &size) &&
				size <= vpq::max_metadata_bytes, "invalid Avro Snappy block");
		out.resize(size);
		require(snappy::RawUncompress(block.data(), block.size() - 4, out.data()), "corrupt Avro Snappy block");
		uint32_t crc = 0;
		for (unsigned char c : block.substr(block.size() - 4))
			crc = (crc << 8) | c;
		require(crc == crc32(0, (const Bytef *) out.data(), size), "Avro Snappy checksum mismatch");
	}
	else if (codec == "zstandard")
	{
		auto size = ZSTD_getFrameContentSize(block.data(), block.size());
		require(size <= vpq::max_metadata_bytes, "invalid or unsized Avro Zstandard block");
		out.resize(size);
		require(ZSTD_decompress(out.data(), size, block.data(), block.size()) == size,
				"corrupt Avro Zstandard block");
	}
	else if (codec == "deflate")
	{
		z_stream stream{};
		stream.next_in = (Bytef *) block.data();
		stream.avail_in = block.size();
		require(inflateInit2(&stream, -MAX_WBITS) == Z_OK, "cannot initialize Avro deflate");
		std::unique_ptr<z_stream, decltype(&inflateEnd)> end(&stream, inflateEnd);
		int rc;
		do
		{
			require(out.size() < vpq::max_metadata_bytes, "Avro deflate block too large");
			out.resize(out.size() + 65536);
			stream.next_out = (Bytef *) out.data() + stream.total_out;
			stream.avail_out = out.size() - stream.total_out;
			rc = inflate(&stream, Z_NO_FLUSH);
		} while (rc == Z_OK);
		require(rc == Z_STREAM_END, "corrupt Avro deflate block");
		out.resize(stream.total_out);
	}
	else
		throw std::runtime_error("unsupported Iceberg Avro codec");
	return out;
}

// Use field IDs, including for the logical maps of field ID to bound.
// Named recursive types and arbitrary Avro records are outside this subset.
struct Type
{
	enum Kind { Null, Integer, Binary, Fixed, Union, Array, Record };
	Kind kind;
	int id = -1;
	int size = 0;
	std::vector<Type> children;

	explicit Type(const Json &schema)
	{
		if (schema.is_array())
		{
			kind = Union;
			for (auto &branch : schema)
				children.emplace_back(branch);
			return;
		}
		const auto name = (schema.is_string() ? schema : schema.at("type")).get<std::string>();

		if (name == "record")
		{
			kind = Record;
			std::unordered_set<int> ids;
			for (auto &field : schema.at("fields"))
			{
				int64_t field_id = number(field.at("field-id"));
				require(field_id >= 0 && field_id <= INT32_MAX && ids.insert(field_id).second,
						"invalid or duplicate Avro field ID");
				children.emplace_back(field.at("type")).id = field_id;
			}
		}
		else if (name == "array")
		{
			kind = Array;
			children.emplace_back(schema.at("items"));
		}
		else if (name == "null")
			kind = Null;
		else if (name == "int" || name == "long")
			kind = Integer;
		else if (name == "string" || name == "bytes")
			kind = Binary;
		else
		{
			kind = Fixed;
			int64_t n = name == "boolean" ? 1 : name == "float" ? 4 : name == "double" ? 8 :
				name == "fixed" ? number(schema.at("size")) : -1;
			require(n > 0 && n <= INT32_MAX, "unsupported Iceberg Avro type");
			size = n;
		}
	}

	const Type &branch(Cursor &in) const
	{
		if (kind != Union)
			return *this;
		auto i = in.integer();
		require(i >= 0 && uint64_t(i) < children.size(), "invalid Avro union index");
		return children[i];
	}

	void skip(Cursor &in) const
	{
		switch (kind)
		{
			case Null: break;
			case Fixed: in.take(size); break;
			case Integer: in.integer(); break;
			case Binary: in.bytes(); break;
			case Union: branch(in).skip(in); break;
			case Record:
				for (auto &field : children)
					field.skip(in);
				break;
			case Array:
				in.array([&](Cursor &c) {
					auto before = c.rest.size();
					children.front().skip(c);
					require(before != c.rest.size(), "invalid empty Avro array element");
				});
				break;
		}
	}

	template<class F>
	void fields(Cursor &in, F visit) const
	{
		require(kind == Record, "expected Iceberg Avro record");
		for (auto &field : children)
		{
			const auto &type = field.branch(in);
			if (type.kind != Null)
				visit(field.id, type);
		}
	}

	int64_t integer(Cursor &in) const
	{
		require(kind == Integer, "expected Iceberg Avro integer");
		return in.integer();
	}

	Bytes bytes(Cursor &in) const
	{
		require(kind == Binary, "expected Iceberg Avro string or bytes");
		return in.bytes();
	}
};

template<class F>
void
records(Bytes container, F visit, bool deletes = false, int64_t *spec = nullptr)
{
	Cursor in{container};
	require(in.take(4) == "Obj\x01", "invalid Avro container");
	Bytes schema;
	Bytes codec = "null";
	in.array([&](Cursor &c) {
		auto key = c.bytes();
		auto value = c.bytes();
		if (key == "avro.schema")
			schema = value;
		else if (key == "avro.codec")
			codec = value;
		else if (spec && key == "partition-spec-id")
		{
			auto end = value.data() + value.size();
			auto parsed = std::from_chars(value.data(), end, *spec);
			require(parsed.ec == std::errc() && parsed.ptr == end && *spec >= 0, "invalid Iceberg spec ID");
		}
		else if (key == "content")
			require(value == (deletes ? "deletes" : "data"), "wrong Iceberg manifest content");
	});
	auto sync = in.take(16);
	Type record(parse_json(schema));
	while (!in.rest.empty())
	{
		auto count = in.integer();
		require(count > 0, "invalid Avro block count");
		auto block = in.bytes();
		require(in.take(16) == sync, "Avro sync marker mismatch");
		std::string decoded;
		if (codec != "null")
		{
			decoded = decompress(codec, block);
			block = decoded;
		}
		require(uint64_t(count) <= block.size(), "invalid Avro block count");
		Cursor data{block};
		for (; count > 0; --count)
			visit(record, data);
		require(data.rest.empty(), "incorrect Avro block length");
	}
}

// A manifest is data supplied by the table writer. Never let it select a
// different bucket, endpoint or filesystem, or escape a local table root.
std::string
checked_path(std::string path, const std::string &root = "")
{
	if (path.starts_with("file://"))
		path.erase(0, 7);
	bool s3 = path.starts_with("s3://");
	require(root.empty() || s3 == root.starts_with("s3://"), "Iceberg path outside the table root");
	require((s3 || path.starts_with('/')) && path.find_first_of("?#\\") == std::string::npos &&
			path.find('\0') == std::string::npos, "invalid Iceberg path");
	if (s3)
		require(path.find_first_of("%@") == std::string::npos && path.find('/', 5) != std::string::npos &&
				path.find("/./") == std::string::npos && !path.ends_with("/."), "invalid Iceberg S3 URI");
	else
		path = std::filesystem::weakly_canonical(path).string();
	require(path.starts_with(root) && path.find("/../") == std::string::npos &&
			!path.ends_with("/.."), "Iceberg path outside the table root");
	return path;
}

using Widths = std::unordered_map<int, int>;

void
read_bounds(const Type &map, Cursor &in, const Widths &widths, bool lower,
			std::unordered_map<int, int64_t> &values)
{
	require(map.kind == Type::Array, "expected Iceberg bounds map");
	in.array([&](Cursor &c) {
		int64_t key = -1;
		Bytes value;

		map.children.front().fields(c, [&](int id, const Type &t) {
			if (id == (lower ? 126 : 129))
				key = t.integer(c);
			else if (id == (lower ? 127 : 130))
				value = t.bytes(c);
			else
				t.skip(c);
		});
		require(key > 0 && key <= INT32_MAX, "invalid Iceberg bound field ID");
		auto it = widths.find(key);
		if (it == widths.end() || value.size() != size_t(std::abs(it->second)))
			return; // omitted metrics or an old type after promotion
		uint64_t u = 0;
		for (size_t i = 0; i < value.size(); ++i)
			u |= uint64_t(uint8_t(value[i])) << (8 * i);
		require(values.emplace(key, value.size() == 4 ? int32_t(u) : int64_t(u)).second,
				"duplicate Iceberg bound");
	});
}

// A v2 manifest carries its own spec ID, including after partition
// evolution. Only use transforms that encode the exact source value.
using PartitionKeys = std::unordered_map<int, int>;

void
read_manifest(const vpq::MetadataFile &manifest, const std::string &root, const Widths &widths,
			  std::unordered_set<std::string> &seen, vpq_iceberg &result,
			  vpq_iceberg::Manifest *legacy = nullptr, const PartitionKeys *keys = nullptr)
{
	records(manifest.data, [&](const Type &entry, Cursor &in) {
		int64_t status = -1;
		IcebergFile file;
		file.spec = legacy ? legacy->attributes[1] : manifest.spec;
		int64_t added_by = -1;
		Bytes format;
		std::unordered_map<int, int64_t> lower, upper;

		entry.fields(in, [&](int id, const Type &field) {
			if (id == 0)
				status = field.integer(in);
			else if (legacy && id == 1)
				added_by = field.integer(in);
			else if (id == 3)
			{
				file.sequence = field.integer(in);
				require(file.sequence >= 0, "invalid Iceberg data sequence number");
			}
			else if (id == 2)
				field.fields(in, [&](int key, const Type &t) {
					switch (key)
					{
						case 134: file.content = t.integer(in); break;
						case 100: file.uri = t.bytes(in); break;
						case 101: format = t.bytes(in); break;
						case 102:
							// Match by field ID even for reordered partition tuples.
							require(t.kind == Type::Record, "invalid Iceberg partition");
							for (auto &part : t.children)
							{
								const auto &type = part.branch(in);
								auto start = in.rest;
								if (keys && type.kind == Type::Integer && keys->contains(part.id))
								{
									int source = keys->at(part.id);
									auto value = type.integer(in);
									if (widths.at(source) == 8 || (value >= INT32_MIN && value <= INT32_MAX))
										file.bounds.push_back({source, widths.at(source), value, value});
								}
								else
									type.skip(in);
								file.partition[part.id] = start.substr(0, start.size() - in.rest.size());
							}
							break;
						case 103: file.rows = t.integer(in); break;
						case 104: file.size = t.integer(in); break;
						case 125: read_bounds(t, in, widths, true, lower); break;
						case 128: read_bounds(t, in, widths, false, upper); break;
						case 135:
							require(t.kind == Type::Array, "invalid Iceberg equality IDs");
							in.array([&](Cursor &c) {
								auto id = t.children.front().integer(c);
								require(id > 0 && id <= INT32_MAX, "invalid Iceberg equality ID");
								file.equality_ids.push_back(id);
							});
							break;
						default: t.skip(in); break;
					}
				});
			else
				field.skip(in);
		});
		if (legacy && status == 1 && added_by >= 0)
			legacy->attributes[5] = added_by;
		if (status == 2)
			return;
		require(status == 0 || status == 1, "invalid Iceberg manifest entry status");
		require(format == "PARQUET" || format == "parquet", "only Iceberg Parquet data files are supported");
		require(file.rows >= 0 && file.size > 0, "invalid Iceberg data file counts");
		if (file.sequence == -1)
			file.sequence = manifest.sequence;
		require(manifest.deletes ? file.content == 1 || file.content == 2 : file.content == 0,
				"Iceberg manifest and file content disagree");
		file.path = checked_path(file.uri, root);
		require(seen.insert(file.path).second, "duplicate live Iceberg file");
		for (auto [id, lo] : lower)
		{
			auto hi = upper.find(id);
			if (hi != upper.end() && hi->second >= lo)
			{
				if (keys)
					std::erase_if(file.bounds, [id](const auto &b) { return b.field_id == id; });
				file.bounds.push_back({id, widths.at(id), lo, hi->second});
			}
		}
		if (manifest.deletes)
		{
			auto &ids = file.equality_ids;
			std::sort(ids.begin(), ids.end());
			require((file.content == 2) == !ids.empty() &&
					std::adjacent_find(ids.begin(), ids.end()) == ids.end(), "invalid Iceberg equality IDs");
			for (int id : ids)
				require(result.types.contains(id), "unknown or nested Iceberg equality field");
			static_cast<IcebergFile &>(result.deletes.emplace_back()) = std::move(file);
		}
		else
		{
			require(result.files.size() < INT32_MAX, "too many Iceberg files");
			result.files.push_back(std::move(file));
		}
	}, manifest.deletes, legacy ? &legacy->attributes[1] : nullptr);
}

const Json &
by_id(const Json &items, const char *key, int64_t id)
{
	const Json *found = nullptr;
	require(items.is_array(), "expected Iceberg metadata array");
	for (auto &item : items)
		if (number(item.at(key)) == id)
		{
			require(!found, "duplicate Iceberg metadata ID");
			found = &item;
		}
	if (!found)
		throw std::runtime_error(std::string("Iceberg ") + key + " not found");
	return *found;
}

Widths
bind_schema(const Json &schema, int ncols, const char *const *names, int *ids)
{
	Widths widths;
	std::unordered_map<std::string, int> fields;
	std::unordered_set<int> seen;

	for (auto &field : schema.at("fields"))
	{
		auto id = number(field.at("id"));
		require(id > 0 && id <= INT32_MAX && seen.insert(id).second &&
				fields.emplace(field.at("name").get<std::string>(), id).second,
				"invalid or duplicate Iceberg field");
		auto &type = field.at("type");
		if (type == "int" || type == "long" || type == "date")
			widths.emplace(id, type == "int" ? 4 : type == "date" ? -4 : 8);
	}
	std::unordered_set<int> projected;
	for (int i = 0; i < ncols; ++i)
	{
		if (!names[i])
			continue;
		auto field = fields.find(names[i]);
		if (field == fields.end())
			throw std::runtime_error(std::string("column \"") + names[i] + "\" is not in the Iceberg schema");
		ids[i] = field->second;
		projected.insert(ids[i]);
	}
	std::erase_if(widths, [&](const auto &item) { return !projected.contains(item.first); });
	return widths;
}
} // namespace

// Iceberg table JSON may use gzip independently of each Avro block codec.
// A compressed size or gzip trailer cannot bound the expanded document.
Json
vpq::metadata_json(Bytes bytes)
{
	if (!bytes.starts_with("\x1f\x8b"))
		return parse_json(bytes);
	z_stream stream{};
	stream.next_in = (Bytef *) bytes.data();
	stream.avail_in = bytes.size();
	require(inflateInit2(&stream, MAX_WBITS + 16) == Z_OK, "cannot initialize gzip");
	std::unique_ptr<z_stream, decltype(&inflateEnd)> end(&stream, inflateEnd);
	std::string data;
	int rc;
	do
	{
		Bytef chunk[16384];
		stream.next_out = chunk;
		stream.avail_out = sizeof(chunk);
		rc = inflate(&stream, Z_NO_FLUSH);
		require(stream.total_out <= max_metadata_bytes, "Iceberg gzip metadata too large");
		data.append((const char *) chunk, sizeof(chunk) - stream.avail_out);
	} while (rc == Z_OK);
	require(rc == Z_STREAM_END && !stream.avail_in, "corrupt Iceberg gzip metadata");
	return parse_json(data);
}

std::string
vpq::gzip_metadata(std::string data)
{
	require(data.size() <= max_metadata_bytes, "Iceberg metadata object too large");
	z_stream stream{};
	require(deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16,
						 8, Z_DEFAULT_STRATEGY) == Z_OK, "cannot initialize gzip");
	std::unique_ptr<z_stream, decltype(&deflateEnd)> end(&stream, deflateEnd);
	std::string out(deflateBound(&stream, data.size()), '\0');
	stream.next_in = (Bytef *) data.data();
	stream.avail_in = data.size();
	stream.next_out = (Bytef *) out.data();
	stream.avail_out = out.size();
	require(deflate(&stream, Z_FINISH) == Z_STREAM_END, "cannot compress Iceberg metadata");
	out.resize(stream.total_out);
	return out;
}

namespace
{
size_t
receive_catalog(char *data, size_t size, size_t count, void *arg) noexcept
{
	auto &body = *static_cast<std::string *>(arg);
	if (size != 1 || count > vpq::max_metadata_bytes - body.size())
		return 0;
	try
	{
		body.append(data, count);
		return count;
	}
	catch (...)
	{
		return 0;
	}
}

std::string
catalog_base(const vpq_catalog &catalog)
{
	std::string url(catalog.url);
	require((url.starts_with("https://") || url.starts_with("http://127.0.0.1:")) &&
			url.find_first_of("?#@\\\r\n") == std::string::npos,
			"set vexec_parquet.iceberg_catalog_url to an HTTPS REST endpoint");
	if (!url.ends_with('/'))
		url += '/';
	return url;
}

std::string
table_url(const vpq_catalog &catalog, const std::string &table)
{
	auto url = catalog_base(catalog);
	if (*catalog.prefix)
		url += std::string(catalog.prefix) + '/';
	if (table.empty())
		return url + "transactions/commit";
	url += "namespaces/";
	auto last = table.rfind('.');
	require(last != std::string::npos && !table.starts_with('.') && !table.ends_with('.') &&
			table.find("..") == std::string::npos, "expected Iceberg namespace.table");
	for (size_t i = 0; i < table.size(); ++i)
	{
		char c = table[i];
		if (c == '.')
			url += i == last ? "/tables/" : "%1F";
		else
		{
			require((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
					(c >= '0' && c <= '9') || c == '-' || c == '_', "invalid Iceberg identifier");
			url += c;
		}
	}
	return url;
}

std::string catalog_token(const vpq_catalog &catalog);

Json
catalog_request(const vpq_catalog &catalog, const std::string &url,
				const std::string &request = {}, bool *preserve = nullptr, bool *conflict = nullptr,
				bool exchange = false, bool load = false)
{
	std::string body;
	std::string token = exchange ? "" : catalog_token(catalog);
	require(token.find_first_of("\r\n") == std::string::npos, "invalid Iceberg bearer token");
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
	auto handle = curl.get();
	require(handle && !curl_easy_setopt(handle, CURLOPT_URL, url.c_str()) &&
			!curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L) &&
			!curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 5L) &&
			!curl_easy_setopt(handle, CURLOPT_TIMEOUT, 30L) &&
			!curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive_catalog) &&
			!curl_easy_setopt(handle, CURLOPT_WRITEDATA, &body), "cannot configure Iceberg REST request");
	if (!token.empty())
		require(!curl_easy_setopt(handle, CURLOPT_HTTPAUTH, long(CURLAUTH_BEARER)) &&
				!curl_easy_setopt(handle, CURLOPT_XOAUTH2_BEARER, token.c_str()),
				"cannot configure Iceberg authentication");
	std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
	auto add_header = [&](const std::string &header) {
		auto next = curl_slist_append(headers.get(), header.c_str());
		require(next != nullptr, "cannot allocate Iceberg request headers");
		headers.release();
		headers.reset(next);
	};
	if (!exchange && catalog.trace && *catalog.trace->id)
		add_header(std::string("X-Request-ID: ") + catalog.trace->id);
	if (load && catalog.vending)
		add_header("X-Iceberg-Access-Delegation: vended-credentials");
	if (*catalog.realm)
	{
		Bytes realm(catalog.realm);
		require(std::all_of(realm.begin(), realm.end(), [](unsigned char c) {
			return c >= 32 && c < 127;
		}), "invalid Iceberg catalog realm");
		add_header(std::string("Polaris-Realm: ") + catalog.realm);
	}
	if (!request.empty())
		add_header(exchange ? "Content-Type: application/x-www-form-urlencoded" : "Content-Type: application/json");
	require(!curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers.get()), "cannot set Iceberg request headers");
	if (!request.empty())
	{
		require(!curl_easy_setopt(handle, CURLOPT_POSTFIELDS, request.c_str()),
				"cannot configure Iceberg commit");
		// A connection loss can mean that the response was lost after the
		// catalog committed. Never remove potentially published files.
		if (preserve)
			*preserve = true;
	}
	auto rc = curl_easy_perform(handle);
	if (rc != CURLE_OK)
		throw std::runtime_error(std::string("Iceberg REST request failed: ") + curl_easy_strerror(rc));
	long status = 0;
	curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
	if (!exchange && catalog.trace)
		catalog.trace->status = status;
	if (preserve && status >= 400 && status < 500 && status != 408)
	{
		*preserve = false;
		*conflict = status == 409;
	}
	// Some Lakekeeper releases acknowledge an atomic batch with an
	// empty HTTP 200. A single CommitTable still requires its result.
	if (preserve && (status == 204 || (status == 200 && body.empty() && url.ends_with("/transactions/commit"))))
		return nullptr;
	if (status != 200)
		throw std::runtime_error("Iceberg REST catalog returned HTTP " + std::to_string(status));
	// Never echo a malformed response, which may contain vended secrets.
	try
	{
		return parse_json(body);
	}
	catch (...)
	{
		throw std::runtime_error("invalid Iceberg REST response");
	}
}

std::string
form_field(const char *value)
{
	std::unique_ptr<char, decltype(&curl_free)> field(curl_easy_escape(nullptr, value, 0), curl_free);
	require(field != nullptr, "cannot encode Iceberg OAuth parameters");
	return field.get();
}

std::string
catalog_token(const vpq_catalog &catalog)
{
	if (!catalog.oauth)
	{
		require(!*catalog.client_id && !*catalog.client_secret && !*catalog.scope,
				"set iceberg_oauth_url for Iceberg OAuth");
		return catalog.token;
	}
	require(!*catalog.token && *catalog.client_id && *catalog.client_secret,
			"Iceberg OAuth requires a client ID and secret and excludes a static token");
	// Only the administrator can select the token endpoint. A catalog's
	// configuration response must never redirect a client secret.
	std::string url(catalog.oauth_url);
	require((url.starts_with("https://") || url.starts_with("http://127.0.0.1:")) &&
			url.find_first_of("?#@\\\r\n") == std::string::npos, "invalid Iceberg OAuth URL");
	auto &state = *catalog.oauth;
	auto now = std::time(nullptr);
	if (now < state.expires)
		return state.bearer;
	auto form = "grant_type=client_credentials&client_id=" + form_field(catalog.client_id) +
		"&client_secret=" + form_field(catalog.client_secret);
	if (*catalog.scope)
		form += "&scope=" + form_field(catalog.scope);
	auto reply = catalog_request(catalog, url, form, nullptr, nullptr, true);
	require(reply.contains("access_token") && reply["access_token"].is_string() &&
			reply.contains("token_type") && reply["token_type"].is_string() &&
			curl_strequal(reply["token_type"].get_ref<const std::string &>().c_str(), "Bearer"),
			"invalid Iceberg OAuth token response");
	auto &token = reply["access_token"].get_ref<const std::string &>();
	require(!token.empty() && token.size() < sizeof(state.bearer) &&
			std::all_of(token.begin(), token.end(), [](unsigned char c) { return c > 32 && c < 127; }),
			"invalid Iceberg OAuth bearer token");
	// Without a lifetime, use the result once. Refresh before a commit
	// when necessary, never by resubmitting a failed commit.
	if (reply.contains("expires_in"))
	{
		auto lifetime = number(reply["expires_in"]);
		require(lifetime > 0, "expired Iceberg OAuth token");
		state.expires = now + std::min<int64_t>(lifetime, 86400) - 30;
		std::copy(token.begin(), token.end(), state.bearer);
		state.bearer[token.size()] = '\0';
	}
	return token;
}

// Polaris already encodes the catalog as a URL path segment. Validate the
// decoded value, but send the original to avoid encoding percent signs twice.
bool
valid_prefix(Bytes prefix)
{
	std::string decoded;
	while (!prefix.empty())
	{
		unsigned char c = prefix.front();
		prefix.remove_prefix(1);
		if (c == '%')
		{
			if (prefix.size() < 2)
				return false;
			auto end = prefix.data() + 2;
			auto parsed = std::from_chars(prefix.data(), end, c, 16);
			if (parsed.ec != std::errc() || parsed.ptr != end || c < 32 || c == 127)
				return false;
			prefix.remove_prefix(2);
		}
		else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
				   (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~'))
			return false;
		decoded += c;
	}
	return decoded != "." && decoded != ".." && decoded.find_first_of("/\\?#%") == std::string::npos;
}
} // namespace

// Never substitute a server-supplied origin or storage root. Only import
// routing properties understood by this client, in REST precedence order.
void
vpq::discover(vpq_catalog &catalog)
{
	catalog.can_commit = catalog.can_batch = true;
	if (!*catalog.name && !catalog.discover)
		return;
	auto url = catalog_base(catalog);
	require(url.ends_with("/v1/"), "Iceberg discovery requires a catalog URL ending in /v1");
	url += "config";
	if (*catalog.name)
	{
		std::unique_ptr<char, decltype(&curl_free)> name(curl_easy_escape(nullptr, catalog.name, 0), curl_free);
		require(name != nullptr, "cannot encode Iceberg warehouse name");
		url += std::string("?warehouse=") + name.get();
	}
	auto config = catalog_request(catalog, url);
	require(config.is_object(), "invalid Iceberg catalog configuration");
	std::string prefix;
	for (auto section : {"defaults", "overrides"})
	{
		if (!config.contains(section))
			continue;
		auto &props = config.at(section);
		require(props.is_object(), "invalid Iceberg catalog properties");
		if (props.contains("prefix"))
		{
			require(props.at("prefix").is_string(), "invalid Iceberg catalog prefix");
			prefix = props.at("prefix").get<std::string>();
		}
		if (props.contains("namespace-separator"))
			require(props.at("namespace-separator") == "%1F" || props.at("namespace-separator") == "%1f" ||
					props.at("namespace-separator") == "\x1f", "unsupported Iceberg namespace separator");
	}
	require(prefix.size() < sizeof(catalog.prefix) && valid_prefix(prefix), "invalid Iceberg catalog prefix");
	std::copy(prefix.begin(), prefix.end(), catalog.prefix);
	catalog.prefix[prefix.size()] = '\0';

	if (config.contains("endpoints"))
	{
		auto &endpoints = config.at("endpoints");
		require(endpoints.is_array(), "invalid Iceberg catalog endpoints");
		auto supports = [&](const char *endpoint) {
			return std::find(endpoints.begin(), endpoints.end(), endpoint) != endpoints.end();
		};
		require(supports("GET /v1/{prefix}/namespaces/{namespace}/tables/{table}"),
				"Iceberg catalog does not advertise LoadTable");
		catalog.can_commit = supports("POST /v1/{prefix}/namespaces/{namespace}/tables/{table}");
		catalog.can_batch = supports("POST /v1/{prefix}/transactions/commit");
	}
}

static void
storage_grant(const Json &response, const std::string &root, vpq_grant &grant)
{
	require(root.size() < sizeof(grant.root), "Iceberg table root too long");
	std::copy(root.begin(), root.end(), grant.root);
	const Json *props = nullptr;
	// Prefer the most specific grant covering the entire table. A grant
	// restricted to metadata cannot authorize opening arbitrary data files.
	if (response.contains("storage-credentials") && !response.at("storage-credentials").empty())
	{
		const auto &all = response.at("storage-credentials");
		require(all.is_array(), "invalid Iceberg storage credentials");
		size_t best = 0;
		for (auto &item : all)
		{
			require(item.contains("prefix") && item.at("prefix").is_string() && item.contains("config"),
					"invalid Iceberg storage credential");
			auto prefix = item.at("prefix").get<std::string>();
			if (!prefix.ends_with('/'))
				prefix += '/';
			if (!root.starts_with(prefix) || prefix.size() < best)
				continue;
			require(prefix.size() > best, "ambiguous Iceberg storage credentials");
			best = prefix.size();
			props = &item.at("config");
		}
	}
	else if (response.contains("config"))
		props = &response.at("config");
	require(props && props->is_object(), "no Iceberg credentials covering this S3 table");
	auto field = [&](const char *name, auto &out) {
		require(props->contains(name) && props->at(name).is_string(), "missing Iceberg S3 session credentials");
		auto &value = props->at(name).get_ref<const std::string &>();
		require(!value.empty() && value.size() < sizeof(out) &&
				std::all_of(value.begin(), value.end(), [](unsigned char c) { return c > 32 && c < 127; }),
				"invalid Iceberg S3 session credentials");
		std::copy(value.begin(), value.end(), out);
	};
	field("s3.access-key-id", grant.access);
	field("s3.secret-access-key", grant.secret);
	field("s3.session-token", grant.session);
	if (props->contains("s3.session-token-expires-at-ms"))
	{
		auto &expiry = props->at("s3.session-token-expires-at-ms");
		if (expiry.is_string())
		{
			auto &value = expiry.get_ref<const std::string &>();
			auto end = value.data() + value.size();
			auto parsed = std::from_chars(value.data(), end, grant.expires_ms);
			require(parsed.ec == std::errc{} && parsed.ptr == end, "invalid Iceberg S3 session expiry");
		}
		else
			grant.expires_ms = number(expiry);
		require(grant.expires_ms > std::time(nullptr) * 1000, "expired Iceberg S3 credentials");
	}
}

std::string
vpq::rest_metadata(const vpq_catalog &catalog, const std::string &table, vpq_grant *grant, char *policy)
{
	require(*catalog.warehouse, "set vexec_parquet.iceberg_warehouse for REST tables");
	std::string root(catalog.warehouse);
	if (root.starts_with("s3://") && root.find('/', 5) == std::string::npos)
		root += '/';
	root = checked_path(root);
	if (!root.ends_with('/'))
		root += '/';
	require(!table.empty(), "expected Iceberg namespace.table");
	auto response = catalog_request(catalog, table_url(catalog, table), {}, nullptr, nullptr, false, true);
	// A metadata-only aggregate is also a read. Check restrictions before
	// any cached file, footer, row count or parallel listing is usable.
	if (response.contains("read-restrictions"))
	{
		auto &rules = response.at("read-restrictions");
		require(rules.is_object(), "invalid Iceberg read restrictions");
		if (!rules.empty())
		{
			auto encoded = rules.dump();
			require(encoded.size() < VPQ_POLICY_BYTES, "Iceberg read restrictions too large");
			memcpy(policy, encoded.c_str(), encoded.size() + 1);
		}
	}
	require(response.contains("metadata-location") && response["metadata-location"].is_string(),
			"missing Iceberg metadata-location");
	auto path = checked_path(response["metadata-location"].get<std::string>(), root);
	if (grant)
	{
		auto dir = path.substr(0, path.rfind('/') + 1);
		require(path.starts_with("s3://") && dir.ends_with("/metadata/"),
				"Iceberg vending requires an S3 metadata location");
		storage_grant(response, dir.substr(0, dir.size() - Bytes("metadata/").size()), *grant);
	}
	return path;
}

// The generic API shares the discovered warehouse and authentication,
// but has its own endpoint and no Iceberg snapshot or commit protocol.
void
vpq::load_generic(const vpq_catalog &catalog, const char *table, vpq_grant &grant)
{
	constexpr Bytes api = "/catalog/v1/";
	constexpr Bytes route = "/tables/";
	auto base = catalog_base(catalog);
	require(catalog.vending && *catalog.prefix && base.ends_with(api) && *table,
			"generic tables require /catalog/v1, warehouse discovery and vending");
	std::string identifier(table);
	auto url = table_url(catalog, identifier);
	url.replace(url.rfind(route), route.size(), "/generic-tables/");
	url.replace(base.size() - api.size(), api.size(), "/lakekeeper/v1/");
	auto reply = catalog_request(catalog, url, {}, nullptr, nullptr, false, true);
	require(reply.contains("table") && !reply.contains("read-restrictions"),
			"invalid or restricted generic table");
	auto &info = reply.at("table");
	require(info.at("format") == "parquet" && info.at("name") == identifier.substr(identifier.rfind('.') + 1),
			"expected a Parquet generic table");
	std::string root(catalog.warehouse);
	require(root.starts_with("s3://"), "generic tables require an S3 warehouse");
	if (!root.ends_with('/'))
		root += '/';
	auto path = checked_path(info.at("base-location").get<std::string>(), checked_path(root));
	require(path.size() > root.size() && path.find_first_of("*[") == std::string::npos,
			"expected a generic table directory inside the warehouse");
	if (!path.ends_with('/'))
		path += '/';
	storage_grant(reply, path, grant);
}

// As in pg_lake's external_rest_catalog_table.c, the request checks
// identity, branch head, schema and spec before applying any changes.
static Json
table_change(vpq_rest_change &change)
{
	vpq::MetadataFile files[] = {{change.base, -1, {}}, {change.staged, -1, {}}};
	vpq::read_metadata(files, 2, change.grant);
	auto before = vpq::metadata_json(files[0].data);
	auto after = vpq::metadata_json(files[1].data);
	std::string name(change.table);
	Json ns = Json::array();
	size_t start = 0;
	for (size_t dot; (dot = name.find('.', start)) != std::string::npos; start = dot + 1)
		ns.push_back(name.substr(start, dot - start));
	change.snapshot_id = number(after.at("current-snapshot-id"));
	auto current = before["current-snapshot-id"];
	if (current == -1)
		current = nullptr;
	Json requirements = {
		{{"type", "assert-table-uuid"}, {"uuid", before.at("table-uuid")}},
		{{"type", "assert-ref-snapshot-id"}, {"ref", "main"}, {"snapshot-id", current}},
		{{"type", "assert-current-schema-id"}, {"current-schema-id", before.at("current-schema-id")}},
		{{"type", "assert-last-assigned-field-id"}, {"last-assigned-field-id", before.at("last-column-id")}},
		{{"type", "assert-default-spec-id"}, {"default-spec-id", before.at("default-spec-id")}},
		{{"type", "assert-last-assigned-partition-id"},
		 {"last-assigned-partition-id", before.at("last-partition-id")}}};
	Json updates = Json::array();
	auto &snapshots = after.at("snapshots");
	for (size_t i = before["snapshots"].size(); i < snapshots.size(); ++i)
	{
		updates.push_back({{"action", "add-snapshot"}, {"snapshot", snapshots[i]}});
		auto ref = after.at("refs").at("main");
		ref["action"] = "set-snapshot-ref";
		ref["ref-name"] = "main";
		ref["snapshot-id"] = snapshots[i].at("snapshot-id");
		updates.push_back(ref);
	}
	require(!updates.empty(), "no snapshots in Iceberg commit");
	return {{"identifier", {{"namespace", ns}, {"name", name.substr(start)}}},
			{"requirements", requirements}, {"updates", updates}};
}

void
vpq::publish(const vpq_catalog &catalog, vpq_rest_change *changes, int count,
			 bool *preserve, bool *conflict)
{
	if (count == 1)
	{
		auto result = catalog_request(catalog, table_url(catalog, changes->table), table_change(*changes).dump(), preserve, conflict);
		require(result.contains("metadata-location") && result.at("metadata-location").is_string(),
				"missing Iceberg commit result");
		return;
	}
	// Build every change before issuing the one atomic request. Never
	// fall back to a sequence of single-table commits.
	Json batch = Json::array();
	for (int i = 0; i < count; ++i)
		batch.push_back(table_change(changes[i]));
	Json request = {{"table-changes", std::move(batch)}};
	catalog_request(catalog, table_url(catalog, ""), request.dump(), preserve, conflict);
}

// Only the Hadoop convention publishes by atomically creating the next
// numbered file. Never guess at the latest UUID-named catalog metadata.
std::string
vpq::hadoop_metadata(const std::string &location)
{
	auto root = checked_path(location);
	if (!root.ends_with('/'))
		root += '/';
	auto dir = checked_path(root + "metadata", root) + "/";
	MetadataFile hint{dir + "version-hint.text", -1, {}};
	vpq_entry info{};
	int version = 1;
	int rc = vpq_stat(hint.path.c_str(), &info);
	if (rc == VPQ_OK)
	{
		require(info.size > 0 && info.size <= 32, "invalid Iceberg version hint");
		hint.size = info.size;
		read_metadata(&hint, 1);
		auto &s = hint.data;
		while (!s.empty() && (s.back() == '\r' || s.back() == '\n'))
			s.pop_back();
		auto end = s.data() + s.size();
		auto parsed = std::from_chars(s.data(), end, version);
		require(parsed.ec == std::errc() && parsed.ptr == end && version >= 1,
				"invalid Iceberg version hint");
	}
	else
		require(rc == VPQ_NOT_FOUND, "could not check Iceberg version hint");
	std::string last;
	for (;;)
	{
		auto stem = dir + "v" + std::to_string(version);
		std::string path;
		for (auto suffix : {".metadata.json", ".gz.metadata.json", ".metadata.json.gz"})
		{
			path = checked_path(stem + suffix, root);
			rc = vpq_stat(path.c_str(), &info);
			if (rc != VPQ_NOT_FOUND)
				break;
		}
		if (rc == VPQ_NOT_FOUND)
		{
			require(!last.empty(), "Iceberg versioned metadata not found");
			return last;
		}
		require(rc == VPQ_OK && version < INT32_MAX, "could not check Iceberg metadata version");
		last = std::move(path);
		++version;
	}
}

bool
vpq::same_metadata(const vpq_iceberg *snapshot, const std::string &metadata)
{
	return snapshot && snapshot->metadata == metadata;
}

void
vpq::create_iceberg(const std::string &root, const char *path, const char *uuid, int64_t ms,
					const vpq_schema_field *fields, int count, const char *partition, bool sync)
{
	auto dir = checked_path(root) + "/metadata";
	require(checked_path(path, dir + "/").starts_with(dir + "/"), "invalid Iceberg metadata directory");
	vpq_entry *entries;
	int64_t n;
	if (vpq_list_dir(dir.c_str(), &entries, &n) != VPQ_OK)
		throw std::runtime_error(vpq_error());
	vpq_list_free(entries, n);
	require(n == 0, "Iceberg metadata directory is not empty");
	Json columns = Json::array();
	int last = count;
	for (int i = 0; i < count; ++i)
	{
		Json type = fields[i].type;
		if (type == "list<int>" || type == "list<long>")
			type = {{"type", "list"}, {"element-id", ++last}, {"element-required", false},
					{"element", type == "list<int>" ? "int" : "long"}};
		else if (type == "map<string,string>")
		{
			int key = ++last;
			type = {{"type", "map"}, {"key-id", key}, {"key", "string"}, {"value-id", ++last},
					{"value", "string"}, {"value-required", false}};
		}
		columns.push_back({{"id", i + 1}, {"name", fields[i].name}, {"required", fields[i].required},
						   {"type", type}});
	}
	Json schema = {{"type", "struct"}, {"schema-id", 0}, {"fields", columns}};
	Json parts = Json::array();
	for (const auto &p : new_spec(partition, fields, count))
		parts.push_back({{"field-id", p.id}, {"source-id", p.source}, {"name", p.name}, {"transform", p.transform}});
	Json spec = {{"spec-id", 0}, {"fields", parts}};
	Json order = {{"order-id", 0}, {"fields", Json::array()}};
	Json table = {{"format-version", 2}, {"table-uuid", uuid}, {"location", root},
				  {"last-updated-ms", ms}, {"last-column-id", last}, {"last-sequence-number", 0},
				  {"current-schema-id", 0}, {"schemas", Json::array({schema})},
				  {"default-spec-id", 0}, {"partition-specs", Json::array({spec})},
				  {"last-partition-id", 999 + parts.size()}, {"default-sort-order-id", 0},
				  {"sort-orders", Json::array({order})}, {"snapshots", Json::array()}};
	if (vpq_make_dir(dir.c_str()) != VPQ_OK)
		throw std::runtime_error(vpq_error());
	write_metadata(path, table.dump(), sync);
}

vpq_iceberg *
vpq::load_iceberg(const std::string &metadata, const char *policy, int64_t snapshot_id, const char *ref, int ncols,
				  const char *const *names, int *ids, int threads)
{
	auto read = [](const std::string &location) {
		MetadataFile file{location, -1, {}};
		read_metadata(&file, 1);
		return std::move(file.data);
	};
	auto out = std::make_unique<vpq_iceberg>();
	out->metadata = metadata;
	auto path = checked_path(metadata);
	Json table;
	{
		auto bytes = read(path);
		table = metadata_json(bytes);
		out->gzip = bytes.starts_with("\x1f\x8b");
	}
	if (table.contains("properties") && table.at("properties").contains("write.metadata.compression-codec"))
		out->gzip = table.at("properties").at("write.metadata.compression-codec") == "gzip";
	auto version = number(table.at("format-version"));
	require(version == 1 || version == 2, "only Iceberg format versions 1 and 2 are supported");
	// Anchor the trust boundary in the user-supplied path. A JSON document
	// cannot widen it to another table, its parent directory or a bucket.
	auto dir = path.substr(0, path.rfind('/') + 1);
	require(dir.ends_with("/metadata/"), "expected Iceberg metadata under the table's metadata directory");
	auto root = dir.substr(0, dir.size() - Bytes("metadata/").size());
	std::string declared = table.at("location").get<std::string>();
	if (declared.starts_with("file://"))
		declared.erase(0, 7);
	if (!declared.ends_with('/'))
		declared += '/';
	require(declared == root, "Iceberg location does not match metadata directory");

	bool historical = snapshot_id >= 0;
	if (ref)
	{
		// A branch follows the current schema. A tag, like an explicit
		// snapshot ID, uses the schema at the referenced snapshot.
		require(table.contains("refs") && table.at("refs").contains(ref), "Iceberg reference not found");
		const auto &entry = table.at("refs").at(ref);
		require(entry.at("type") == "tag" || entry.at("type") == "branch", "invalid Iceberg reference type");
		historical = entry.at("type") == "tag";
		snapshot_id = number(entry.at("snapshot-id"));
		require(snapshot_id >= 0, "invalid Iceberg reference snapshot");
	}
	else if (!historical && table.contains("current-snapshot-id") && !table.at("current-snapshot-id").is_null())
		snapshot_id = number(table.at("current-snapshot-id"));
	require(snapshot_id >= -1, "invalid Iceberg snapshot ID");
	out->snapshot_id = snapshot_id;
	const Json *snapshot = snapshot_id < 0 ? nullptr :
		&by_id(table.at("snapshots"), "snapshot-id", snapshot_id);
	const Json &schema = version == 1 && !table.contains("schemas") ? table.at("schema") :
		by_id(table.at("schemas"), "schema-id", number(historical && snapshot->contains("schema-id") ?
													  snapshot->at("schema-id") : table.at("current-schema-id")));
	out->table_uuid = table.value("table-uuid", "");
	out->schema_id = schema.contains("schema-id") ? number(schema.at("schema-id")) : -1;
	auto widths = bind_schema(schema, ncols, names, ids);
	// Unbound optional fields are null on append. A replacement must preserve them.
	if (!ref && !historical && (table.contains("partition-specs") || version == 1))
	{
		out->spec = version == 1 ? table.value("default-spec-id", 0) : table.at("default-spec-id").get<int>();
		auto &spec = table.contains("partition-specs") ?
			by_id(table.at("partition-specs"), "spec-id", out->spec).at("fields") : table["partition-spec"];
		for (auto &p : spec)
			out->transforms.push_back({p.value("field-id", 1000 + int(out->transforms.size())), p.at("source-id").get<int>(),
									   p.at("name").get<std::string>(), p.at("transform").get<std::string>()});
		out->root = table.at("location").get<std::string>();
		if (!out->root.ends_with('/'))
			out->root += '/';
		if (!root.starts_with("s3://") &&
			std::filesystem::weakly_canonical(root + "data").string() != root + "data")
			out->root.clear();
		for (auto &field : schema.at("fields"))
		{
			auto id = number(field.at("id"));
			if (std::find(ids, ids + ncols, id) == ids + ncols)
			{
				out->projected = true;
				if (field.value("required", false))
					out->root.clear();
			}
			if (field.value("required", false))
				out->required.insert(id);
		}
	}
	{
		// Dropping a key from the current schema does not undo old deletes.
		for (auto &s : table["schemas"])
			for (auto &f : s.at("fields"))
				if (f.at("type").is_string())
					out->types[number(f.at("id"))] = f.at("type").get<std::string>();
		for (auto &f : schema.at("fields"))
		{
			int id = number(f.at("id"));
			const auto &t = f.at("type");
			if (!ncols)
			{
				const auto &name = f.at("name").get_ref<const std::string &>();
				require(name.find('\0') == std::string::npos && t.dump().find("\\u0000") == std::string::npos,
						"invalid Iceberg schema string");
				out->fields.emplace_back(id, name);
			}
			if (t.is_string())
				out->types[id] = t.get<std::string>();
			else if (t.is_object() && t.at("type") == "list" &&
					 (t.at("element") == "int" || t.at("element") == "long"))
			{
				out->types[id] = "list<" + t.at("element").get<std::string>() + ">";
				out->children[id] = {0, t.at("element-id").get<int>(), t.at("element-required").get<bool>()};
			}
			else if (t.is_object() && t.at("type") == "map" &&
					 t.at("key") == "string" && t.at("value") == "string")
			{
				out->types[id] = "map<string,string>";
				out->children[id] = {t.at("key-id").get<int>(), t.at("value-id").get<int>(),
									 t.at("value-required").get<bool>()};
			}
			else
				out->types.erase(id);
		}
	}
	if (*policy)
		bind_policy(*out, schema, parse_json(policy));
	if (!snapshot)
		return out.release();

	std::unordered_set<std::string> seen;
	if (snapshot->contains("manifest-list"))
	{
		auto list = checked_path(snapshot->at("manifest-list").get<std::string>(), root);
		// Bound in-flight metadata independently of the number of manifests.
		// Decode in list order so TIDs never depend on I/O completion order.
		std::unordered_map<int64_t, PartitionKeys> sources;
		if (version == 2 && table.contains("partition-specs"))
			for (const auto &spec : table.at("partition-specs"))
				for (const auto &p : spec.at("fields"))
				{
					int id = p.at("source-id").get<int>();
					auto w = widths.find(id);
					if (w != widths.end() && (p.at("transform") == "identity" ||
						(w->second == -4 && p.at("transform") == "day")))
						sources[number(spec.at("spec-id"))].emplace(p.at("field-id").get<int>(), id);
				}
		std::vector<MetadataFile> batch;
		int64_t bytes = 0;
		auto flush = [&]() {
			if (batch.empty())
				return;
			read_metadata(batch.data(), batch.size());
			for (auto &file : batch)
			{
				auto it = sources.find(file.spec);
				read_manifest(file, root, widths, seen, *out, nullptr,
							  file.deletes || it == sources.end() ? nullptr : &it->second);
			}
			batch.clear();
			bytes = 0;
		};
		records(read(list), [&](const Type &entry, Cursor &in) {
			auto &saved = out->manifests.emplace_back();
			// Missing or null counts are unknown. Never infer zero from a default.
			bool no_added = false, no_existing = false;
			if (version == 1)
				std::fill(saved.attributes.begin() + 6, saved.attributes.end(), -1);
			constexpr int fields[] = {501, 502, 517, 515, 516, 503, 504, 505, 506, 512, 513, 514};
			std::string manifest;
			int64_t length = -1;
			int64_t sequence = 0, spec = 0, content = 0;
			entry.fields(in, [&](int id, const Type &field) {
				auto it = std::find(std::begin(fields), std::end(fields), id);
				if (id == 500)
					manifest = field.bytes(in);
				else if (it != std::end(fields))
				{
					auto value = field.integer(in);
					saved.attributes[it - fields] = value;
					if (id == 504)
						no_added = value == 0;
					if (id == 505)
						no_existing = value == 0;
				}
				else
				{
					if (id == 519)
						out->root.clear(); // encrypted manifests cannot be rewritten
					field.skip(in);
				}
			});
			saved.uri = manifest;
			length = saved.attributes[0];
			spec = saved.attributes[1];
			content = saved.attributes[2];
			sequence = saved.attributes[3];
			require(length > 0 && length <= max_metadata_bytes, "invalid Iceberg manifest length");
			if (batch.size() >= size_t(threads) || bytes + length > 32 * 1024 * 1024)
				flush();
			require(spec >= 0 && sequence >= 0 && (content == 0 || (version == 2 && content == 1)),
					"invalid Iceberg manifest attributes");
			auto path = checked_path(manifest, root);
			if (version == 2 && no_added && no_existing)
				return; // only deleted entries, keep the descriptor for commits
			batch.push_back({path, length, {}, sequence, spec, content == 1});
			bytes += length;
		});
		flush();
	}
	else
	{
		require(version == 1 && snapshot->at("manifests").is_array(), "missing Iceberg manifest list");
		for (auto &manifest : snapshot->at("manifests"))
		{
			auto &saved = out->manifests.emplace_back();
			saved.uri = manifest.get<std::string>();
			auto data = read(checked_path(saved.uri, root));
			saved.attributes[0] = data.size();
			saved.attributes[5] = snapshot_id;
			std::fill(saved.attributes.begin() + 6, saved.attributes.end(), -1);
			read_manifest({"", -1, std::move(data)}, root, widths, seen, *out, &saved);
		}
	}
	if (!out->deletes.empty())
	{
		auto check_partition = [&](const IcebergFile &file) {
			auto &fields = by_id(table.at("partition-specs"), "spec-id", file.spec).at("fields");
			require(fields.size() == file.partition.size(), "invalid Iceberg delete partition");
			for (auto &field : fields)
				require(file.partition.contains(number(field.at("field-id"))), "unknown partition field");
		};
		for (auto &file : out->files)
			check_partition(file);
		for (auto &file : out->deletes)
			check_partition(file);
	}
	return out.release();
}

extern "C" bool
vpq_iceberg_has_deletes(const vpq_iceberg *snapshot)
{
	return snapshot->restricted || !snapshot->deletes.empty();
}

extern "C" bool
vpq_iceberg_projected(const vpq_iceberg *snapshot)
{
	return snapshot->projected;
}

extern "C" bool
vpq_iceberg_gzip(const vpq_iceberg *snapshot)
{
	return snapshot->gzip;
}

extern "C" const char *
vpq_iceberg_root(const vpq_iceberg *snapshot)
{
	return snapshot->root.empty() ? nullptr : snapshot->root.c_str();
}

extern "C" const char *
vpq_iceberg_type(const vpq_iceberg *snapshot, int id, bool *required)
{
	*required = snapshot->required.contains(id);
	auto it = snapshot->types.find(id);
	return it == snapshot->types.end() ? "" : it->second.c_str();
}

extern "C" void
vpq_iceberg_children(const vpq_iceberg *snapshot, vpq_column_spec *spec)
{
	auto it = snapshot->children.find(spec->field_id);
	if (it != snapshot->children.end())
	{
		spec->key_field_id = it->second.key;
		spec->value_field_id = it->second.value;
		spec->value_required = it->second.required;
	}
}

extern "C" void
vpq_iceberg_close(vpq_iceberg *snapshot)
{
	delete snapshot;
}

extern "C" int
vpq_iceberg_count(const vpq_iceberg *snapshot)
{
	return snapshot->files.size();
}

extern "C" vpq_data_file
vpq_iceberg_get(const vpq_iceberg *snapshot, int index)
{
	const auto &f = snapshot->files[index];
	return {f.path.c_str(), f.size, f.rows, int(f.bounds.size()), f.bounds.data(), nullptr, 0};
}

extern "C" const char *
vpq_iceberg_identity(const vpq_iceberg *snapshot, int64_t *schema_id)
{
	*schema_id = snapshot->schema_id;
	return snapshot->table_uuid.c_str();
}

extern "C" int64_t
vpq_snapshot_id(const vpq_iceberg *snapshot)
{
	return snapshot->snapshot_id;
}

extern "C" const char *
vpq_iceberg_field(const vpq_iceberg *snapshot, size_t index, int *id)
{
	if (index >= snapshot->fields.size())
		return nullptr;
	auto &field = snapshot->fields[index];
	*id = field.first;
	return field.second.c_str();
}
