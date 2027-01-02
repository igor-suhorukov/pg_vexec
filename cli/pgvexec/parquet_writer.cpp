// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
#include "parquet_api.h"
#include <arrow/api.h>
#include <arrow/extension/json.h>
#include <arrow/extension/uuid.h>
#include <arrow/io/interfaces.h>
#include <parquet/arrow/writer.h>
#include <cerrno>
#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
thread_local std::string last_error;
void check(const arrow::Status &s) { if (!s.ok()) throw std::runtime_error(s.ToString()); }
template<class T> T take(arrow::Result<T> r) { check(r.status()); return std::move(r).ValueOrDie(); }

class Output : public arrow::io::OutputStream {
    FILE *file_; int64_t position_=0; bool closed_=false;
public:
    explicit Output(FILE *f):file_(f) {}
    arrow::Status Close() override { closed_=true; return arrow::Status::OK(); }
    bool closed() const override { return closed_; }
    arrow::Result<int64_t> Tell() const override { return position_; }
    arrow::Status Write(const void *p,int64_t n) override {
        if (closed_) return arrow::Status::IOError("closed Parquet stream");
        if (fwrite(p,1,static_cast<size_t>(n),file_)!=static_cast<size_t>(n)) return arrow::Status::IOError("Parquet write: ",strerror(errno));
        position_+=n; return arrow::Status::OK();
    }
};

std::shared_ptr<arrow::DataType> storage_type(PGresult *r,int i)
{
    switch(PQftype(r,i)) {
        case 16:return arrow::boolean();
        case 18:return arrow::int8();
        case 21:return arrow::int16();
        case 23:return arrow::int32();
        case 20:return arrow::int64();
        case 26:return arrow::uint32();
        case 700:return arrow::float32();
        case 701:return arrow::float64();
        case 17:return arrow::binary();
        case 1082:return arrow::date32();
        case 1083:return arrow::time64(arrow::TimeUnit::MICRO);
        case 1114:return arrow::timestamp(arrow::TimeUnit::MICRO);
        case 1184:return arrow::timestamp(arrow::TimeUnit::MICRO,"UTC");
        case 2950:return arrow::fixed_size_binary(16);
        case 1700: {
            int mod=PQfmod(r,i);
            if (mod>=4) {
                int p=((mod-4)>>16)&0xffff;
                int scale=(((mod-4)&0x7ff)^1024)-1024;
                p=std::max(p,scale);
                if (p>0 && p<=76 && scale>=0) {
                    if (p<=38) return take(arrow::Decimal128Type::Make(p,scale));
                    return take(arrow::Decimal256Type::Make(p,scale));
                }
            }
            return arrow::utf8(); // unconstrained numeric retains all digits
        }
        default:return arrow::utf8();
    }
}

struct Writer {
    std::shared_ptr<Output> output;
    std::shared_ptr<arrow::Schema> schema;
    std::unique_ptr<parquet::arrow::FileWriter> file;
    std::vector<std::unique_ptr<arrow::ArrayBuilder>> builders;
    std::vector<std::shared_ptr<arrow::DataType>> types;
    std::vector<Oid> oids;
    int64_t rows=0,bytes=0;

    void flush() {
        if (!rows) return;
        std::vector<std::shared_ptr<arrow::Array>> arrays;
        for(size_t i=0;i<builders.size();i++) {
            auto a=take(builders[i]->Finish());
            if (schema->field(static_cast<int>(i))->type()->id()==arrow::Type::EXTENSION)
                a=arrow::ExtensionType::WrapArray(schema->field(static_cast<int>(i))->type(),a);
            arrays.push_back(a);
        }
        auto batch=arrow::RecordBatch::Make(schema,rows,std::move(arrays));
        check(batch->ValidateFull()); check(file->WriteRecordBatch(*batch));
        rows=bytes=0;
    }

    void append(PGresult *r,int row) {
        for(size_t i=0;i<builders.size();i++) {
            int col=static_cast<int>(i);
            if (PQgetisnull(r,row,col)) { check(builders[i]->AppendNull()); continue; }
            const char *p=PQgetvalue(r,row,col); int len=PQgetlength(r,row,col); bytes+=len;
            if (oids[i]==16) check(static_cast<arrow::BooleanBuilder *>(builders[i].get())->Append(*p=='t'));
            else if (oids[i]==18) check(static_cast<arrow::Int8Builder *>(builders[i].get())->Append(static_cast<int8_t>(*p)));
            else if (oids[i]==17) {
                size_t n=0; unsigned char *raw=PQunescapeBytea(reinterpret_cast<const unsigned char *>(p),&n);
                if (!raw) throw std::runtime_error("invalid bytea output");
                auto status=static_cast<arrow::BinaryBuilder *>(builders[i].get())->Append(raw,static_cast<int32_t>(n)); PQfreemem(raw); check(status);
            } else if (oids[i]==2950) {
                uint8_t raw[16]={0}; int n=0,half=-1;
                for(int j=0;j<len;j++) {
                    if (p[j]=='-') continue;
                    int x=p[j]>='0'&&p[j]<='9'?p[j]-'0':p[j]>='a'&&p[j]<='f'?p[j]-'a'+10:p[j]>='A'&&p[j]<='F'?p[j]-'A'+10:-1;
                    if (x<0 || n>=16) throw std::runtime_error("invalid UUID output");
                    if (half<0) half=x; else { raw[n++]=static_cast<uint8_t>(half*16+x); half=-1; }
                }
                if (n!=16 || half>=0) throw std::runtime_error("invalid UUID output");
                check(static_cast<arrow::FixedSizeBinaryBuilder *>(builders[i].get())->Append(raw));
            } else if (types[i]->id()==arrow::Type::STRING) check(static_cast<arrow::StringBuilder *>(builders[i].get())->Append(p,len));
            else if (types[i]->id()==arrow::Type::DECIMAL128) {
                arrow::Decimal128 value; int32_t precision=0,scale=0;
                check(arrow::Decimal128::FromString(std::string_view(p,static_cast<size_t>(len)),&value,&precision,&scale));
                value=take(value.Rescale(scale,std::static_pointer_cast<arrow::Decimal128Type>(types[i])->scale()));
                check(static_cast<arrow::Decimal128Builder *>(builders[i].get())->Append(value));
            } else if (types[i]->id()==arrow::Type::DECIMAL256) {
                arrow::Decimal256 value; int32_t precision=0,scale=0;
                check(arrow::Decimal256::FromString(std::string_view(p,static_cast<size_t>(len)),&value,&precision,&scale));
                value=take(value.Rescale(scale,std::static_pointer_cast<arrow::Decimal256Type>(types[i])->scale()));
                check(static_cast<arrow::Decimal256Builder *>(builders[i].get())->Append(value));
            }
            else {
                auto scalar=take(arrow::Scalar::Parse(types[i],std::string(p,static_cast<size_t>(len))));
                check(builders[i]->AppendScalar(*scalar));
            }
        }
        rows++;
        if (rows>=65536 || bytes>=64*1024*1024) flush();
    }
};

void *open_writer(PGresult *r,FILE *out,const char **error)
{
    try {
        auto w=std::make_unique<Writer>();
        if (!PQnfields(r)) throw std::runtime_error("Parquet requires at least one result column");
        std::vector<std::shared_ptr<arrow::Field>> fields;
        std::unordered_set<std::string> names;
        for(int i=0;i<PQnfields(r);i++) {
            std::string name=PQfname(r,i);
            if (!names.insert(name).second) throw std::runtime_error("duplicate Parquet column name; assign unique SQL aliases");
            auto type=storage_type(r,i), field_type=type;
            Oid oid=PQftype(r,i);
            if (oid==114 || oid==3802) field_type=arrow::extension::json(arrow::utf8());
            else if (oid==2950) field_type=arrow::extension::uuid();
            fields.push_back(arrow::field(name,field_type,true));
            w->types.push_back(type); w->oids.push_back(oid);
            w->builders.push_back(take(arrow::MakeBuilder(type)));
        }
        w->schema=arrow::schema(fields); w->output=std::make_shared<Output>(out);
        parquet::WriterProperties::Builder props;
        props.compression(arrow::Compression::ZSTD); props.enable_dictionary();
        props.max_row_group_length(65536);
        props.enable_store_decimal_as_integer(); props.version(parquet::ParquetVersion::PARQUET_2_6);
        parquet::ArrowWriterProperties::Builder arrow_props;
        arrow_props.store_schema(); arrow_props.set_use_threads(false);
        w->file=take(parquet::arrow::FileWriter::Open(*w->schema,arrow::default_memory_pool(),w->output,props.build(),arrow_props.build()));
        return w.release();
    } catch(const std::exception &e) { last_error=e.what(); *error=last_error.c_str(); return nullptr; }
}

bool append_writer(void *handle,PGresult *r,int row,const char **error)
{
    try { static_cast<Writer *>(handle)->append(r,row); return true; }
    catch(const std::exception &e) { last_error=e.what(); *error=last_error.c_str(); return false; }
}

bool close_writer(void *handle,bool complete,const char **error)
{
    std::unique_ptr<Writer> w(static_cast<Writer *>(handle));
    try { if (complete) w->flush(); check(w->file->Close()); return true; }
    catch(const std::exception &e) { last_error=e.what(); *error=last_error.c_str(); return false; }
}
}

extern "C" const PgvParquetAPI *pgvexec_parquet_api(void)
{
    static const PgvParquetAPI api={PGVEXEC_PARQUET_ABI,open_writer,append_writer,close_writer};
    return &api;
}
