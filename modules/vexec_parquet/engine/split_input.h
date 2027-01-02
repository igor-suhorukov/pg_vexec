/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2027 Igor Suhorukov (pg_vexec) */
/* Included only in engine.cpp. A COPY source addresses immutable objects
 * through the caller's range API, even when an Iceberg manifest names S3. */
class SplitInput final : public arrow::io::RandomAccessFile
{
  public:
	SplitInput(vpq_split_io io, std::string path, int64_t size)
		: io_(io), path_(std::move(path)), size_(size) {}

	arrow::Status Close() override { closed_ = true; return arrow::Status::OK(); }
	bool closed() const override { return closed_; }
	arrow::Result<int64_t> GetSize() override { return size_; }
	arrow::Result<int64_t> Tell() const override { return pos_; }
	arrow::Status Seek(int64_t pos) override
	{
		if (pos < 0 || pos > size_)
			return arrow::Status::Invalid("invalid split offset");
		pos_ = pos;
		return arrow::Status::OK();
	}

	arrow::Result<int64_t> ReadAt(int64_t off, int64_t n, void *out) override
	{
		if (closed_ || off < 0 || n < 0 || off > size_)
			return arrow::Status::Invalid("invalid split range");
		n = std::min(n, size_ - off);
		if (n && io_.read_at(io_.context, path_.c_str(), off, n, out) != n)
			return arrow::Status::IOError("pinned range read failed");
		return n;
	}

	arrow::Result<std::shared_ptr<arrow::Buffer>> ReadAt(int64_t off, int64_t n) override
	{
		if (off < 0 || n < 0 || off > size_)
			return arrow::Status::Invalid("invalid split range");
		n = std::min(n, size_ - off);
		ARROW_ASSIGN_OR_RAISE(auto buffer, arrow::AllocateBuffer(n));
		ARROW_RETURN_NOT_OK(ReadAt(off, n, buffer->mutable_data()).status());
		return std::shared_ptr<arrow::Buffer>(std::move(buffer));
	}

	arrow::Result<int64_t> Read(int64_t n, void *out) override
	{
		ARROW_ASSIGN_OR_RAISE(auto got, ReadAt(pos_, n, out));
		pos_ += got;
		return got;
	}

	arrow::Result<std::shared_ptr<arrow::Buffer>> Read(int64_t n) override
	{
		ARROW_ASSIGN_OR_RAISE(auto buf, ReadAt(pos_, n));
		pos_ += buf->size();
		return buf;
	}

  private:
	vpq_split_io io_;
	std::string path_;
	int64_t size_;
	int64_t pos_ = 0;
	bool closed_ = false;
};

thread_local const vpq_split_io *split_io;

static arrow::Result<std::shared_ptr<arrow::io::RandomAccessFile>>
split_input(const fs::FileInfo &info)
{
	auto size = split_io->read_at(split_io->context, info.path().c_str(), 0, 0, nullptr);

	if (size < 0 || (info.size() >= 0 && size != info.size()))
		return arrow::Status::IOError("split object missing or changed");
	return std::make_shared<SplitInput>(*split_io, info.path(), size);
}
