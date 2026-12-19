// SPDX-License-Identifier: Apache-2.0
// Only this translation unit depends on DuckDB's storage ABI.
#include "engine.h"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/storage/data_table.hpp"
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
	case VD_BLOB: return LogicalType::BLOB;
	}
	throw std::runtime_error("unknown column type");
}

std::unique_ptr<DuckDB> database(const char *path, bool writing) {
	if (strcmp(DuckDB::LibraryVersion(), required_version) != 0) {
		throw std::runtime_error(string("vexec_duckdb requires DuckDB ") + required_version +
		                         ", loaded " + DuckDB::LibraryVersion());
	}
	DBConfig config;
	config.options.maximum_threads = 1;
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

	explicit File(const char *name) : path(name), db(database(name, false)), con(*db) {
		con.BeginTransaction();
		auto &entry = Catalog::GetEntry<TableCatalogEntry>(
		    *con.context, QualifiedName(INVALID_CATALOG, DEFAULT_SCHEMA, "data"));
		table = &entry.GetStorage();
		types = table->GetTypes();
	}
};
std::shared_ptr<File> last_file;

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
		for (int i = 0; i < n; i++) {
			cols.push_back(logical(types[i]));
			sql += (i ? ", c" : "c") + std::to_string(i + 1) + " " + cols.back().ToString();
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
		for (idx_t i = 0; i < w->kinds.size(); i++) {
			auto &v = w->chunk.data[i];
			auto &input = columns[i];
			auto dst = FlatVector::GetDataMutable(v);
			auto &mask = FlatVector::ValidityMutable(v);
			if (input.valid) {
				mask.EnsureWritable();
				memcpy(mask.GetData(), input.valid, ((nrows + 63) / 64) * sizeof(uint64_t));
			}
			if (w->kinds[i] == VD_TEXT || w->kinds[i] == VD_BLOB) {
				auto offsets = static_cast<const int32_t *>(input.data);
				auto strings = FlatVector::GetDataMutable<string_t>(v);
				for (int j = 0; j < nrows; j++) {
					if (mask.RowIsValid(j)) {
						strings[j] = StringVector::AddStringOrBlob(v, input.bytes + offsets[j],
						                                           offsets[j + 1] - offsets[j]);
					}
				}
			} else if (!temporal(w->kinds[i], input.data, dst, input.valid, nrows, 1)) {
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
	DataChunk chunk;
	std::unique_ptr<TableScanState> scan;
	int64_t next = -1;
	struct Scratch {
		std::vector<int64_t> dates;
		std::vector<int32_t> offsets;
		std::vector<char> bytes;
	};
	std::vector<Scratch> scratch;

	VDReader(const char *path, int64_t rows, int n, const int16_t *attnums, const VDType *types)
	    : kinds(types, types + n), scratch(n) {
		if (!last_file || last_file->path != path) {
			last_file = std::make_shared<File>(path);
		}
		file = last_file;
		if (file->table->GetRowGroupCollection()->GetTotalRows() != idx_t(rows)) {
			throw std::runtime_error("DuckDB file row count differs from manifest");
		}
		vector<LogicalType> cols;
		for (int i = 0; i < n; i++) {
			idx_t col = attnums[i] - 1;
			if (col >= file->types.size() || file->types[col] != logical(types[i])) {
				throw std::runtime_error("DuckDB column type differs from table definition");
			}
			cols.push_back(file->types[col]);
			ids.emplace_back(col);
		}
		chunk.Initialize(Allocator::DefaultAllocator(), cols);
	}

	void expose(VDColumn *out) {
		chunk.Flatten();
		for (idx_t i = 0; i < ids.size(); i++) {
			auto &v = chunk.data[i];
			auto data = FlatVector::GetData(v);
			auto &mask = FlatVector::Validity(v);
			auto &col = out[i];
			col.valid = mask.GetData();
			col.data = data;
			if (kinds[i] == VD_TEXT || kinds[i] == VD_BLOB) {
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
			} else if (kinds[i] == VD_DATE || kinds[i] == VD_TIMESTAMP || kinds[i] == VD_TIMESTAMPTZ) {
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

void vd_close(VDReader *reader) {
	delete reader;
}

void vd_forget(const char *path) {
	if (last_file && (!path || last_file->path == path)) {
		last_file.reset();
	}
}
