// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec)
// Only this translation unit depends on DuckDB's storage ABI.
#include "engine.h"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/types/geometry.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/statistics/geometry_stats.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/storage/table/row_group_collection.hpp"
#include "duckdb/storage/table/scan_state.hpp"

#include <memory>
#include <limits>

using namespace duckdb;

static_assert(STANDARD_VECTOR_SIZE == VD_VECTOR, "DuckDB vector size mismatch");

namespace {
constexpr char required_version[] = "v2.0.1";
char error_message[2048];

template <class F>
const char *checked(F fn) noexcept {
	try {
		fn();
		return nullptr;
	} catch (const std::exception &e) {
		snprintf(error_message, sizeof(error_message), "%s", e.what());
	} catch (...) {
		snprintf(error_message, sizeof(error_message), "unexpected DuckDB exception");
	}
	return error_message;
}

LogicalType logical(VDType type) {
	switch (type) {
	case VD_BOOL: return LogicalType::BOOLEAN;
	case VD_INT2: return LogicalType::SMALLINT;
	case VD_INT4: return LogicalType::INTEGER;
	case VD_INT8: return LogicalType::BIGINT;
	case VD_FLOAT4: return LogicalType::FLOAT;
	case VD_FLOAT8: return LogicalType::DOUBLE;
	case VD_DATE: return LogicalType::DATE;
	case VD_TIMESTAMP: return LogicalType::TIMESTAMP;
	case VD_TIMESTAMPTZ: return LogicalType::TIMESTAMP_TZ;
	case VD_TEXT: return LogicalType::VARCHAR;
	case VD_GEOMETRY: return LogicalType::GEOMETRY();
	case VD_GEOGRAPHY:
	case VD_NUMERIC:
	case VD_JSONB:
	case VD_BLOB: return LogicalType::BLOB;
	}
	throw std::runtime_error("unknown column type");
}

// PostgreSQL's finite upper timestamp range extends past the maximum
// DuckDB microsecond timestamp after shifting to the Unix epoch. Keep the
// original signed microseconds (including infinity sentinels) in new files.
LogicalType stored_type(VDType type) {
	if (type == VD_TIMESTAMP || type == VD_TIMESTAMPTZ) {
		return LogicalType::BIGINT;
	}
	// PostgreSQL functions can construct text datums containing arbitrary
	// bytes. DuckDB's VARCHAR statistics require valid UTF-8.
	if (type == VD_TEXT) {
		return LogicalType::BLOB;
	}
	return logical(type);
}

// DuckDB normalizes EWKB to little-endian ISO WKB, without a per-value SRID.
// Keep the SRID separately. Shapes outside DuckDB's model (e.g. curves) have
// an EWKB value instead of a geometry. A NULL SRID denotes a SQL NULL.
constexpr uint32_t ewkb_srid = 0x20000000;

void append_geometry(Vector &geom, Vector &srid, Vector &fallback, const VDColumn &input, int n) {
	auto &heap = StringVector::GetStringHeap(geom);
	auto shapes = FlatVector::GetDataMutable<string_t>(geom);
	auto srids = FlatVector::GetDataMutable<int32_t>(srid);
	auto other = FlatVector::GetDataMutable<string_t>(fallback);
	auto &valid = FlatVector::ValidityMutable(geom);
	auto &srid_valid = FlatVector::ValidityMutable(srid);
	auto &other_valid = FlatVector::ValidityMutable(fallback);
	auto offsets = static_cast<const int32_t *>(input.data);
	for (int j = 0; j < n; j++) {
		if (!valid.RowIsValid(j)) {
			srid_valid.SetInvalid(j);
			other_valid.SetInvalid(j);
			continue;
		}
		const char *p = input.bytes + offsets[j];
		auto len = offsets[j + 1] - offsets[j];
		if (len < 5 || p[0] != 1) {
			throw std::runtime_error("expected little-endian PostGIS EWKB");
		}
		auto has_srid = (Load<uint32_t>(const_data_ptr_cast(p + 1)) & ewkb_srid) != 0;
		if (has_srid && len < 9) {
			throw std::runtime_error("truncated PostGIS EWKB");
		}
		srids[j] = has_srid ? Load<int32_t>(const_data_ptr_cast(p + 5)) : 0;
		if (Geometry::FromBinary(string_t(p, len), shapes[j], heap, false)) {
			other_valid.SetInvalid(j);
		} else {
			valid.SetInvalid(j);
			other[j] = StringVector::AddStringOrBlob(fallback, p, len);
		}
	}
}

std::unique_ptr<DuckDB> database(const char *path, bool writing) {
	if (strcmp(DuckDB::LibraryVersion(), required_version) != 0) {
		throw std::runtime_error(string("vexec_duckdb requires DuckDB ") + required_version +
		                         ", loaded " + DuckDB::LibraryVersion());
	}
	DBConfig config;
	config.options.maximum_threads = 1;
	// Direct local file scans and appends need no asynchronous I/O pool.
	// DuckDB sizes it independently of maximum_threads for every file open.
	config.options.async_threads = 0;
	config.options.maximum_memory = (writing ? 1024ULL : 128ULL) << 20;
	config.options.access_mode = writing ? AccessMode::READ_WRITE : AccessMode::READ_ONLY;
	config.SetOptionByName("autoload_known_extensions", Value::BOOLEAN(false));
	config.SetOptionByName("autoinstall_known_extensions", Value::BOOLEAN(false));
	return std::make_unique<DuckDB>(path, &config);
}

// Immutable files have no DuckDB-local changes, deletes or uncommitted rows.
// Keep one read-only handle per process. Active cursors hold their own pin.
struct File {
	string path;
	std::unique_ptr<DuckDB> db;
	Connection con;
	DataTable *table;
	vector<LogicalType> types;
	vector<idx_t> srid_column;
	idx_t natts = 0;

	explicit File(const char *name) : path(name), db(database(name, false)), con(*db) {
		con.BeginTransaction();
		auto &entry = Catalog::GetEntry<TableCatalogEntry>(
		    *con.context, QualifiedName(INVALID_CATALOG, DEFAULT_SCHEMA, "data"));
		table = &entry.GetStorage();
		types = table->GetTypes();
		while (natts < types.size()) {
			Identifier name("c" + std::to_string(natts + 1));
			if (!entry.ColumnExists(name)) {
				break;
			}
			natts++;
		}
		for (idx_t i = 0; i < types.size(); i++) {
			if (types[i].id() == LogicalTypeId::GEOMETRY) {
				if (srid_column.empty()) {
					srid_column.resize(types.size());
				}
				Identifier name("c" + std::to_string(i + 1) + "_srid");
				auto col = entry.GetColumnIndex(name).index;
				if (col + 1 >= types.size() || types[col] != LogicalType::INTEGER ||
				    types[col + 1] != LogicalType::BLOB) {
					throw std::runtime_error("missing DuckDB geometry metadata");
				}
				srid_column[i] = col;
			}
		}
	}
};
std::shared_ptr<File> last_file;

std::shared_ptr<File> open_file(const char *path, int64_t rows) {
	if (!last_file || last_file->path != path) {
		last_file = std::make_shared<File>(path);
	}
	if (last_file->table->GetRowGroupCollection()->GetTotalRows() != idx_t(rows)) {
		throw std::runtime_error("DuckDB file row count differs from manifest");
	}
	return last_file;
}

template <class T>
void change_epoch(const void *src, void *dst, const uint64_t *valid, idx_t n, T delta) {
	constexpr auto high = std::numeric_limits<T>::max();
	constexpr auto low = std::numeric_limits<T>::min();
	for (idx_t i = 0; i < n; i++) {
		if (valid && !(valid[i / 64] & (uint64_t(1) << (i % 64)))) {
			continue;
		}
		T x = static_cast<const T *>(src)[i];
		if (x == low || x == high) {
			x = x == high ? high : (delta > 0 ? -high : low);
		} else if (delta < 0 && x == -high) {
			x = low;
		} else if ((delta > 0 && x >= high - delta) || (delta < 0 && x <= low - delta)) {
			throw std::overflow_error("date or timestamp out of range");
		} else {
			x += delta;
		}
		static_cast<T *>(dst)[i] = x;
	}
}

bool temporal(VDType t, const void *src, void *dst, const uint64_t *valid, idx_t n, int direction) {
	if (t == VD_DATE) {
		change_epoch<int32_t>(src, dst, valid, n, direction * 10957);
	} else if (t == VD_TIMESTAMP || t == VD_TIMESTAMPTZ) {
		change_epoch<int64_t>(src, dst, valid, n, direction * 946684800000000LL);
	} else {
		return false;
	}
	return true;
}
} // namespace

struct VDWriter {
	std::unique_ptr<DuckDB> db;
	Connection con;
	vector<VDType> kinds;
	DataChunk chunk;
	std::unique_ptr<Appender> appender;

	void execute(const string &sql) {
		auto result = con.Query(sql);
		if (result->HasError()) {
			result->ThrowError();
		}
	}

	VDWriter(const char *path, int n, const VDType *types)
	    : db(database(path, true)), con(*db), kinds(types, types + n) {
		string sql = "CREATE TABLE data (";
		vector<LogicalType> cols;
		// DuckDB requires a physical column even for a PostgreSQL table with
		// no attributes. Its name must not match any cN, because a later
		// ADD COLUMN must read that attribute's missing value in this file.
		if (n == 0) {
			sql += "_vd_row BOOLEAN";
			cols.push_back(LogicalType::BOOLEAN);
		}
		for (int i = 0; i < n; i++) {
			cols.push_back(stored_type(types[i]));
			sql += (i ? ", c" : "c") + std::to_string(i + 1) + " " + cols.back().ToString();
		}
		// Append metadata after the original columns so physical attribute
		// numbers stay stable across renames, dropped columns and appends.
		for (int i = 0; i < n; i++) {
			if (types[i] == VD_GEOMETRY) {
				auto name = "c" + std::to_string(i + 1);
				sql += ", " + name + "_srid INTEGER, " + name + "_ewkb BLOB";
				cols.push_back(LogicalType::INTEGER);
				cols.push_back(LogicalType::BLOB);
			}
		}
		execute(sql + ")");
		con.BeginTransaction();
		appender = std::make_unique<Appender>(con, "data");
		chunk.Initialize(Allocator::DefaultAllocator(), cols);
	}
};

const char *vd_create(VDWriter **out, const char *path, int n, const VDType *types) {
	return checked([&] { *out = new VDWriter(path, n, types); });
}

const char *vd_append(VDWriter *w, int nrows, const VDColumn *columns) {
	return checked([&] {
		w->chunk.Reset();
		w->chunk.SetChildCardinality(nrows);
		if (w->kinds.empty()) {
			auto values = FlatVector::GetDataMutable<bool>(w->chunk.data[0]);
			std::fill_n(values, nrows, false);
		}
		idx_t extra = w->kinds.size();
		for (idx_t i = 0; i < w->kinds.size(); i++) {
			auto &v = w->chunk.data[i];
			auto &input = columns[i];
			auto dst = FlatVector::GetDataMutable(v);
			auto &mask = FlatVector::ValidityMutable(v);
			if (input.valid) {
				mask.EnsureWritable();
				memcpy(mask.GetData(), input.valid, ((nrows + 63) / 64) * sizeof(uint64_t));
			}
			if (w->kinds[i] == VD_GEOMETRY) {
				append_geometry(v, w->chunk.data[extra], w->chunk.data[extra + 1], input, nrows);
				extra += 2;
			} else if (w->kinds[i] == VD_TEXT || w->kinds[i] == VD_BLOB || w->kinds[i] == VD_GEOGRAPHY || w->kinds[i] == VD_NUMERIC || w->kinds[i] == VD_JSONB) {
				auto offsets = static_cast<const int32_t *>(input.data);
				auto strings = FlatVector::GetDataMutable<string_t>(v);
				for (int j = 0; j < nrows; j++) {
					if (mask.RowIsValid(j)) {
						strings[j] = StringVector::AddStringOrBlob(v, input.bytes + offsets[j],
						                                           offsets[j + 1] - offsets[j]);
					}
				}
			} else if (w->kinds[i] == VD_DATE) {
				temporal(VD_DATE, input.data, dst, input.valid, nrows, 1);
			} else {
				memcpy(dst, input.data, nrows * GetTypeIdSize(v.GetType().InternalType()));
			}
		}
		w->appender->AppendDataChunk(w->chunk);
	});
}

const char *vd_finish(VDWriter *w) {
	return checked([&] {
		w->appender->Close();
		w->appender.reset();
		w->con.Commit();
		w->execute("CHECKPOINT");
	});
}

void vd_destroy(VDWriter *w) {
	delete w;
}

struct VDReader {
	std::shared_ptr<File> file;
	vector<StorageIndex> ids;
	vector<VDType> kinds;
	std::vector<int> physical;
	std::vector<int> metadata;
	DataChunk chunk;
	std::unique_ptr<TableScanState> scan;
	int64_t next = -1;
	struct Scratch {
		std::vector<int64_t> dates;
		std::vector<VDGeometry> geometries;
		std::vector<int32_t> offsets;
		std::vector<char> bytes;
	};
	std::vector<Scratch> scratch;

	VDReader(const char *path, int64_t rows, int n, const int16_t *attnums, const VDType *types)
	    : kinds(types, types + n), physical(n, -1), metadata(n, -1), scratch(n) {
		file = open_file(path, rows);
		vector<LogicalType> cols;
		for (int i = 0; i < n; i++) {
			idx_t col = attnums[i] - 1;
			if (col >= file->natts) {
				continue;
			}
			if (file->types[col] != stored_type(types[i]) && file->types[col] != logical(types[i])) {
				throw std::runtime_error("DuckDB column type differs from table definition");
			}
			physical[i] = cols.size();
			cols.push_back(file->types[col]);
			ids.emplace_back(col);
		}
		for (int i = 0; i < n; i++) {
			if (physical[i] >= 0 && types[i] == VD_GEOMETRY) {
				metadata[i] = cols.size();
				auto col = file->srid_column[attnums[i] - 1];
				for (idx_t j = col; j <= col + 1; j++) {
					ids.emplace_back(j);
					cols.push_back(file->types[j]);
				}
			}
		}
		// A projection consisting solely of added columns still needs a
		// physical vector to drive the storage scan.
		if (cols.empty()) {
			ids.emplace_back(0);
			cols.push_back(file->types[0]);
		}
		chunk.Initialize(Allocator::DefaultAllocator(), cols);
	}

	void expose_geometry(idx_t i, idx_t extra, VDColumn &col) {
		auto &geom = chunk.data[physical[i]];
		auto &srid = chunk.data[extra];
		auto &fallback = chunk.data[extra + 1];
		auto shapes = FlatVector::GetData<string_t>(geom);
		auto srids = FlatVector::GetData<int32_t>(srid);
		auto other = FlatVector::GetData<string_t>(fallback);
		auto &valid = FlatVector::Validity(srid);
		auto &values = scratch[i].geometries;
		values.resize(chunk.size());
		auto &primary = FlatVector::Validity(geom);
		auto &secondary = FlatVector::Validity(fallback);
		for (idx_t j = 0; j < chunk.size(); j++) {
			if (!valid.RowIsValid(j)) {
				continue;
			}
			bool native = primary.RowIsValid(j);
			if (native == secondary.RowIsValid(j)) {
				throw std::runtime_error("inconsistent DuckDB geometry storage");
			}
			auto &value = native ? shapes[j] : other[j];
			auto len = value.GetSize();
			auto data = value.GetData();
			if (len < 5 || data[0] != 1 || len > INT32_MAX - 5) {
				throw std::runtime_error("invalid or oversized DuckDB geometry");
			}
			values[j] = {data, static_cast<int32_t>(len), native ? srids[j] : 0};
		}
		col.valid = valid.GetData();
		col.data = values.data();
	}

	void expose(VDColumn *out) {
		chunk.Flatten();
		for (idx_t i = 0; i < kinds.size(); i++) {
			auto &col = out[i];
			col = {};
			if (physical[i] < 0) {
				col.missing = true;
				continue;
			}
			auto &v = chunk.data[physical[i]];
			auto data = FlatVector::GetData(v);
			auto &mask = FlatVector::Validity(v);
			col.valid = mask.GetData();
			col.data = data;
			if (kinds[i] == VD_GEOMETRY) {
				expose_geometry(i, metadata[i], col);
			} else if (kinds[i] == VD_TEXT || kinds[i] == VD_BLOB || kinds[i] == VD_GEOGRAPHY || kinds[i] == VD_NUMERIC || kinds[i] == VD_JSONB) {
				auto &buf = scratch[i];
				auto input = FlatVector::GetData<string_t>(v);
				buf.offsets.resize(chunk.size() + 1);
				idx_t size = 0;
				for (idx_t j = 0; j < chunk.size(); j++) {
					buf.offsets[j] = size;
					if (mask.RowIsValid(j)) {
						size += input[j].GetSize();
					}
				}
				if (size > INT32_MAX) {
					throw std::overflow_error("DuckDB string vector exceeds 2 GB");
				}
				buf.offsets[chunk.size()] = size;
				buf.bytes.resize(std::max<idx_t>(1, size));
				for (idx_t j = 0; j < chunk.size(); j++) {
					auto len = buf.offsets[j + 1] - buf.offsets[j];
					if (len) {
						memcpy(buf.bytes.data() + buf.offsets[j], input[j].GetData(), len);
					}
				}
				col.data = buf.offsets.data();
				col.bytes = buf.bytes.data();
			} else if (kinds[i] == VD_DATE ||
			           ((kinds[i] == VD_TIMESTAMP || kinds[i] == VD_TIMESTAMPTZ) &&
			            v.GetType() != LogicalType::BIGINT)) {
				// Flat vectors may reference the file's buffer pool directly.
				auto &dates = scratch[i].dates;
				dates.resize(chunk.size());
				temporal(kinds[i], data, dates.data(), col.valid, chunk.size(), -1);
				col.data = dates.data();
			}
		}
	}
};

const char *vd_open(VDReader **out, const char *path, int64_t rows, int n, const int16_t *attnums,
                    const VDType *types) {
	return checked([&] { *out = new VDReader(path, rows, n, attnums, types); });
}

const char *vd_read(VDReader *r, int64_t start, int nrows, VDColumn *out) {
	return checked([&] {
		r->chunk.Reset();
		if (r->next != start) {
			auto &groups = *r->file->table->GetRowGroupCollection();
			r->scan = std::make_unique<TableScanState>();
			r->scan->Initialize(r->ids);
			groups.InitializeScanWithOffset(QueryContext(), r->scan->table_state, r->ids, start,
			                                groups.GetTotalRows());
		}
		r->scan->table_state.Scan(r->chunk, TableScanType::TABLE_SCAN_ALL_ROWS);
		if (r->chunk.size() != idx_t(nrows)) {
			throw std::runtime_error("unexpected DuckDB vector length");
		}
		r->next = start + nrows;
		r->expose(out);
	});
}

const char *vd_point(VDReader *r, int64_t row, VDColumn *out) {
	return checked([&] {
		ColumnFetchState state;
		Vector id(LogicalType::BIGINT, data_ptr_cast(&row), 1);
		r->chunk.Reset();
		r->file->table->FetchCommitted(r->chunk, r->ids, id, 1, state);
		if (r->chunk.size() != 1) {
			throw std::runtime_error("missing DuckDB row");
		}
		r->expose(out);
	});
}

// Bounds are advisory. Check physical alignment up to each group, and
// never prune by the native geometry if the EWKB fallback could be used.
const char *vd_extents(const char *path, int64_t rows, int16_t att, VDExtent *bounds) {
	return checked([&] {
		auto file = open_file(path, rows);
		idx_t col = att - 1;
		if (col >= file->natts || file->types[col].id() != LogicalTypeId::GEOMETRY) {
			return;
		}
		auto &groups = *file->table->GetRowGroupCollection();
		for (idx_t i = 0; i * VD_GROUP < idx_t(rows); i++) {
			auto group = groups.GetRowGroup(i);
			auto expected = std::min<idx_t>(VD_GROUP, rows - i * VD_GROUP);
			if (!group || group->GetCommittedRowCount() != expected) {
				break;
			}
			auto fallback = group->GetStatistics(file->srid_column[col] + 1);
			auto stats = group->GetStatistics(col);
			if (!fallback || fallback->CanHaveNoNull() || !stats) {
				continue;
			}
			auto &xy = GeometryStats::GetExtent(*stats);
			if (xy.HasXY()) {
				bounds[i] = {{xy.x_min, xy.x_max, xy.y_min, xy.y_max}, 1};
			}
		}
	});
}

void vd_close(VDReader *reader) {
	delete reader;
}

void vd_forget(const char *path) {
	if (last_file && (!path || last_file->path == path)) {
		last_file.reset();
	}
}
