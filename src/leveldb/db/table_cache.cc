// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "db/table_cache.h"

#include <cstring>

#include "db/filename.h"
#include "leveldb/env.h"
#include "leveldb/table.h"
#include "util/coding.h"

namespace leveldb {

struct TableAndFile {
  RandomAccessFile* file;
  Table* table;
};

static void DeleteEntry(const Slice&, void* value) {
  TableAndFile* tf = reinterpret_cast<TableAndFile*>(value);
  delete tf->table;
  delete tf->file;
  delete tf;
}

static void UnrefEntry(void* arg1, void* arg2) {
  Cache* cache = reinterpret_cast<Cache*>(arg1);
  Cache::Handle* h = reinterpret_cast<Cache::Handle*>(arg2);
  cache->Release(h);
}

namespace {

// Serves reads at increasing offsets from a SequentialFile, skipping any gap,
// and sends a read before the current position to "fallback". Unlike other
// RandomAccessFiles it is not safe for concurrent use: it serves a single
// iterator.
class SequentialReadFile final : public RandomAccessFile {
 public:
  SequentialReadFile(SequentialFile* file, const RandomAccessFile* fallback)
      : file_(file), fallback_(fallback) {}
  ~SequentialReadFile() override { delete file_; }

  Status Read(uint64_t offset, size_t n, Slice* result,
              char* scratch) const override {
    if (offset < position_) {
      return fallback_->Read(offset, n, result, scratch);
    }
    if (offset > position_) {
      Status s = file_->Skip(offset - position_);
      if (!s.ok()) {
        return s;
      }
      position_ = offset;
    }
    size_t total = 0;
    while (total < n) {
      Slice chunk;
      Status s = file_->Read(n - total, &chunk, scratch + total);
      if (!s.ok()) {
        position_ += total;
        *result = Slice();
        return s;
      }
      if (chunk.empty()) {
        break;
      }
      if (chunk.data() != scratch + total) {
        std::memmove(scratch + total, chunk.data(), chunk.size());
      }
      total += chunk.size();
    }
    position_ += total;
    *result = Slice(scratch, total);
    return Status::OK();
  }

  std::string GetName() const override { return fallback_->GetName(); }

 private:
  SequentialFile* const file_;
  const RandomAccessFile* const fallback_;
  mutable uint64_t position_ = 0;
};

void DeleteSequentialReadFile(void* arg, void*) {
  delete reinterpret_cast<SequentialReadFile*>(arg);
}

}  // namespace

TableCache::TableCache(const std::string& dbname, const Options& options,
                       int entries)
    : env_(options.env),
      dbname_(dbname),
      options_(options),
      cache_(NewLRUCache(entries)) {}

TableCache::~TableCache() { delete cache_; }

Status TableCache::FindTable(uint64_t file_number, uint64_t file_size,
                             Cache::Handle** handle) {
  Status s;
  char buf[sizeof(file_number)];
  EncodeFixed64(buf, file_number);
  Slice key(buf, sizeof(buf));
  *handle = cache_->Lookup(key);
  if (*handle == nullptr) {
    std::string fname = TableFileName(dbname_, file_number);
    RandomAccessFile* file = nullptr;
    Table* table = nullptr;
    s = env_->NewRandomAccessFile(fname, &file);
    if (!s.ok()) {
      std::string old_fname = SSTTableFileName(dbname_, file_number);
      if (env_->NewRandomAccessFile(old_fname, &file).ok()) {
        s = Status::OK();
      }
    }
    if (s.ok()) {
      s = Table::Open(options_, file, file_size, &table);
    }

    if (!s.ok()) {
      assert(table == nullptr);
      delete file;
      // We do not cache error results so that if the error is transient,
      // or somebody repairs the file, we recover automatically.
    } else {
      TableAndFile* tf = new TableAndFile;
      tf->file = file;
      tf->table = table;
      *handle = cache_->Insert(key, tf, 1, &DeleteEntry);
    }
  }
  return s;
}

Iterator* TableCache::NewIterator(const ReadOptions& options,
                                  uint64_t file_number, uint64_t file_size,
                                  Table** tableptr) {
  if (tableptr != nullptr) {
    *tableptr = nullptr;
  }

  Cache::Handle* handle = nullptr;
  Status s = FindTable(file_number, file_size, &handle);
  if (!s.ok()) {
    return NewErrorIterator(s);
  }

  Table* table = reinterpret_cast<TableAndFile*>(cache_->Value(handle))->table;
  Iterator* result = table->NewIterator(options);
  result->RegisterCleanup(&UnrefEntry, cache_, handle);
  if (tableptr != nullptr) {
    *tableptr = table;
  }
  return result;
}

Iterator* TableCache::NewSequentialIterator(const ReadOptions& options,
                                            uint64_t file_number,
                                            uint64_t file_size) {
  Cache::Handle* handle = nullptr;
  Status s = FindTable(file_number, file_size, &handle);
  if (!s.ok()) {
    return NewErrorIterator(s);
  }

  TableAndFile* tf = reinterpret_cast<TableAndFile*>(cache_->Value(handle));
  SequentialFile* sequential_file = nullptr;
  if (tf->file->AdvisesRandomAccess() &&
      (env_->NewSequentialFile(TableFileName(dbname_, file_number),
                               &sequential_file)
           .ok() ||
       env_->NewSequentialFile(SSTTableFileName(dbname_, file_number),
                               &sequential_file)
           .ok())) {
    SequentialReadFile* data_file =
        new SequentialReadFile(sequential_file, tf->file);
    Iterator* result = tf->table->NewIterator(options, data_file);
    result->RegisterCleanup(&UnrefEntry, cache_, handle);
    result->RegisterCleanup(&DeleteSequentialReadFile, data_file, nullptr);
    return result;
  }

  Iterator* result = tf->table->NewIterator(options);
  result->RegisterCleanup(&UnrefEntry, cache_, handle);
  return result;
}

Status TableCache::Get(const ReadOptions& options, uint64_t file_number,
                       uint64_t file_size, const Slice& k, void* arg,
                       void (*handle_result)(void*, const Slice&,
                                             const Slice&)) {
  Cache::Handle* handle = nullptr;
  Status s = FindTable(file_number, file_size, &handle);
  if (s.ok()) {
    Table* t = reinterpret_cast<TableAndFile*>(cache_->Value(handle))->table;
    s = t->InternalGet(options, k, arg, handle_result);
    cache_->Release(handle);
  }
  return s;
}

void TableCache::Evict(uint64_t file_number) {
  char buf[sizeof(file_number)];
  EncodeFixed64(buf, file_number);
  cache_->Erase(Slice(buf, sizeof(buf)));
}

}  // namespace leveldb
