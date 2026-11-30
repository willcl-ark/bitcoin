// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "leveldb/table.h"

#include <algorithm>
#include <limits>

#include "leveldb/cache.h"
#include "leveldb/comparator.h"
#include "leveldb/env.h"
#include "leveldb/filter_policy.h"
#include "leveldb/options.h"
#include "table/block.h"
#include "table/filter_block.h"
#include "table/format.h"
#include "table/two_level_iterator.h"
#include "util/coding.h"

namespace leveldb {

struct Table::Rep {
  ~Rep() {
    delete filter;
    delete[] filter_data;
    delete index_block;
  }

  Options options;
  Status status;
  RandomAccessFile* file;
  uint64_t cache_id;
  FilterBlockReader* filter;
  const char* filter_data;

  BlockHandle metaindex_handle;  // Handle to metaindex_block: saved from footer
  Block* index_block;
};

Status Table::Open(const Options& options, RandomAccessFile* file,
                   uint64_t size, Table** table) {
  *table = nullptr;
  if (size < Footer::kEncodedLength) {
    return Status::Corruption("file is too short to be an sstable");
  }

  char footer_space[Footer::kEncodedLength];
  Slice footer_input;
  Status s = file->Read(size - Footer::kEncodedLength, Footer::kEncodedLength,
                        &footer_input, footer_space);
  if (!s.ok()) return s;

  Footer footer;
  s = footer.DecodeFrom(&footer_input);
  if (!s.ok()) return s;

  // Read the index block
  BlockContents index_block_contents;
  if (s.ok()) {
    ReadOptions opt;
    if (options.paranoid_checks) {
      opt.verify_checksums = true;
    }
    // The metaindex and index blocks sit together at the end of the table and
    // are read immediately, so prefetch them together.
    const uint64_t meta_offset = footer.metaindex_handle().offset();
    const uint64_t index_offset = footer.index_handle().offset();
    const uint64_t prefetch_offset = std::min(meta_offset, index_offset);
    if (prefetch_offset < size) {
      const uint64_t prefetch_len = size - prefetch_offset;
      file->Prefetch(prefetch_offset,
                     static_cast<size_t>(std::min<uint64_t>(
                         prefetch_len, std::numeric_limits<size_t>::max())));
    }
    s = ReadBlock(file, opt, footer.index_handle(), &index_block_contents);
  }

  if (s.ok()) {
    // We've successfully read the footer and the index block: we're
    // ready to serve requests.
    Block* index_block = new Block(index_block_contents);
    Rep* rep = new Table::Rep;
    rep->options = options;
    rep->file = file;
    rep->metaindex_handle = footer.metaindex_handle();
    rep->index_block = index_block;
    rep->cache_id = (options.block_cache ? options.block_cache->NewId() : 0);
    rep->filter_data = nullptr;
    rep->filter = nullptr;
    *table = new Table(rep);
    (*table)->ReadMeta(footer);
  }

  return s;
}

void Table::ReadMeta(const Footer& footer) {
  if (rep_->options.filter_policy == nullptr) {
    return;  // Do not need any metadata
  }

  // TODO(sanjay): Skip this if footer.metaindex_handle() size indicates
  // it is an empty block.
  ReadOptions opt;
  if (rep_->options.paranoid_checks) {
    opt.verify_checksums = true;
  }
  BlockContents contents;
  if (!ReadBlock(rep_->file, opt, footer.metaindex_handle(), &contents).ok()) {
    // Do not propagate errors since meta info is not needed for operation
    return;
  }
  Block* meta = new Block(contents);

  Iterator* iter = meta->NewIterator(BytewiseComparator());
  std::string key = "filter.";
  key.append(rep_->options.filter_policy->Name());
  iter->Seek(key);
  if (iter->Valid() && iter->key() == Slice(key)) {
    ReadFilter(iter->value());
  }
  delete iter;
  delete meta;
}

void Table::ReadFilter(const Slice& filter_handle_value) {
  Slice v = filter_handle_value;
  BlockHandle filter_handle;
  if (!filter_handle.DecodeFrom(&v).ok()) {
    return;
  }

  // We might want to unify with ReadBlock() if we start
  // requiring checksum verification in Table::Open.
  ReadOptions opt;
  if (rep_->options.paranoid_checks) {
    opt.verify_checksums = true;
  }
  BlockContents block;
  if (filter_handle.size() <=
      std::numeric_limits<size_t>::max() - kBlockTrailerSize) {
    rep_->file->Prefetch(
        filter_handle.offset(),
        static_cast<size_t>(filter_handle.size() + kBlockTrailerSize));
  }
  if (!ReadBlock(rep_->file, opt, filter_handle, &block).ok()) {
    return;
  }
  if (block.heap_allocated) {
    rep_->filter_data = block.data.data();  // Will need to delete later
  }
  rep_->filter = new FilterBlockReader(rep_->options.filter_policy, block.data);
}

Table::~Table() { delete rep_; }

static void DeleteBlock(void* arg, void*) {
  delete reinterpret_cast<Block*>(arg);
}

static void DeleteCachedBlock(const Slice&, void* value) {
  Block* block = reinterpret_cast<Block*>(value);
  delete block;
}

static void ReleaseBlock(void* arg, void* h) {
  Cache* cache = reinterpret_cast<Cache*>(arg);
  Cache::Handle* handle = reinterpret_cast<Cache::Handle*>(h);
  cache->Release(handle);
}

namespace {

// Asks the file to read ahead once a table iterator reads data blocks
// sequentially in either direction, starting with a small window and doubling
// it up to a limit. The next window is requested when the reader reaches the
// halfway point of the current one, so reads do not wait for each window in
// turn. This lets the file advise random access for point lookups without
// slowing down forward or reverse scans.
//
// Ported from RocksDB's implicit auto-readahead for user scans (see
// BlockPrefetcher::PrefetchIfNeeded in table/block_based/block_prefetcher.cc,
// and facebook/rocksdb#5431, commit 24b118ad986e). The trigger and window
// sizes are RocksDB's BlockBasedTableOptions defaults.
class BlockPrefetcher {
 public:
  void PrefetchIfNeeded(const RandomAccessFile& file,
                        const BlockHandle& handle) {
    if (handle.size() >
        std::numeric_limits<uint64_t>::max() - kBlockTrailerSize) {
      return;
    }
    const uint64_t offset = handle.offset();
    const uint64_t len = handle.size() + kBlockTrailerSize;
    if (offset > std::numeric_limits<uint64_t>::max() - len) {
      return;
    }
    const uint64_t end = offset + len;

    bool sequential = false;
    if (num_file_reads_ == 0) {
      sequential = true;
    } else if (num_file_reads_ == 1) {
      if (offset == prev_end_) {
        direction_ = Direction::kForward;
        sequential = true;
      } else if (end == prev_offset_) {
        direction_ = Direction::kReverse;
        sequential = true;
      }
    } else {
      sequential = (direction_ == Direction::kForward)
                       ? (offset == prev_end_)
                       : (end == prev_offset_);
    }

    prev_offset_ = offset;
    prev_end_ = end;

    if (!sequential) {
      num_file_reads_ = 1;
      has_window_ = false;
      readahead_size_ = kInitialReadaheadSize;
      readahead_limit_ = 0;
      next_prefetch_offset_ = 0;
      return;
    }
    if (++num_file_reads_ <= kNumFileReadsForReadahead) {
      return;
    }

    uint64_t start = 0;
    uint64_t prefetch_len = 0;
    if (direction_ == Direction::kForward) {
      if (has_window_ && end < next_prefetch_offset_) {
        return;
      }
      start = has_window_ ? std::max(offset, readahead_limit_) : offset;
      const uint64_t base = has_window_ ? std::max(end, readahead_limit_) : end;
      if (base > std::numeric_limits<uint64_t>::max() - readahead_size_) {
        return;
      }
      readahead_limit_ = base + readahead_size_;
      next_prefetch_offset_ = base + readahead_size_ / 2;
      prefetch_len = readahead_limit_ - start;
    } else {
      if (has_window_ && offset > next_prefetch_offset_) {
        return;
      }
      const uint64_t upper =
          has_window_ ? std::min(end, readahead_limit_) : end;
      const uint64_t base =
          has_window_ ? std::min(offset, readahead_limit_) : offset;
      const uint64_t step = std::min(base, readahead_size_);
      start = base - step;
      if (start >= upper) {
        return;
      }
      readahead_limit_ = start;
      next_prefetch_offset_ = base - step / 2;
      prefetch_len = upper - start;
    }

    has_window_ = true;
    file.Prefetch(start, static_cast<size_t>(std::min<uint64_t>(
                             prefetch_len, std::numeric_limits<size_t>::max())));
    readahead_size_ = std::min(kMaxReadaheadSize, readahead_size_ * 2);
  }

 private:
  enum class Direction {
    kForward,
    kReverse,
  };

  static constexpr uint64_t kNumFileReadsForReadahead = 2;
  static constexpr uint64_t kInitialReadaheadSize = 8 * 1024;
  static constexpr uint64_t kMaxReadaheadSize = 256 * 1024;

  Direction direction_ = Direction::kForward;
  bool has_window_ = false;
  uint64_t num_file_reads_ = 0;
  uint64_t prev_offset_ = 0;
  uint64_t prev_end_ = 0;
  uint64_t readahead_size_ = kInitialReadaheadSize;
  uint64_t readahead_limit_ = 0;
  uint64_t next_prefetch_offset_ = 0;
};

}  // namespace

struct Table::IteratorState {
  Table* table;
  RandomAccessFile* file;
  BlockPrefetcher prefetcher;
};

void Table::DeleteIteratorState(void* arg, void*) {
  delete reinterpret_cast<IteratorState*>(arg);
}

// Convert an index iterator value (i.e., an encoded BlockHandle)
// into an iterator over the contents of the corresponding block.
Iterator* Table::BlockReader(Table* table, const ReadOptions& options,
                             const Slice& index_value, RandomAccessFile* file,
                             IteratorState* state) {
  Cache* block_cache = table->rep_->options.block_cache;
  Block* block = nullptr;
  Cache::Handle* cache_handle = nullptr;

  BlockHandle handle;
  Slice input = index_value;
  Status s = handle.DecodeFrom(&input);
  // We intentionally allow extra stuff in index_value so that we
  // can add more features in the future.

  if (s.ok()) {
    BlockContents contents;
    char cache_key_buffer[16];
    Slice cache_key;
    if (block_cache != nullptr) {
      EncodeFixed64(cache_key_buffer, table->rep_->cache_id);
      EncodeFixed64(cache_key_buffer + 8, handle.offset());
      cache_key = Slice(cache_key_buffer, sizeof(cache_key_buffer));
      cache_handle = block_cache->Lookup(cache_key);
      if (cache_handle != nullptr) {
        block = reinterpret_cast<Block*>(block_cache->Value(cache_handle));
      }
    }
    if (block == nullptr) {
      if (state != nullptr) {
        state->prefetcher.PrefetchIfNeeded(*file, handle);
      } else if (handle.size() <=
                 std::numeric_limits<size_t>::max() - kBlockTrailerSize) {
        file->Prefetch(
            handle.offset(),
            static_cast<size_t>(handle.size() + kBlockTrailerSize));
      }
      s = ReadBlock(file, options, handle, &contents);
      if (s.ok()) {
        block = new Block(contents);
        if (block_cache != nullptr && contents.cachable && options.fill_cache) {
          cache_handle = block_cache->Insert(cache_key, block, block->size(),
                                             &DeleteCachedBlock);
        }
      }
    }
  }

  Iterator* iter;
  if (block != nullptr) {
    iter = block->NewIterator(table->rep_->options.comparator);
    if (cache_handle == nullptr) {
      iter->RegisterCleanup(&DeleteBlock, block, nullptr);
    } else {
      iter->RegisterCleanup(&ReleaseBlock, block_cache, cache_handle);
    }
  } else {
    iter = NewErrorIterator(s);
  }
  return iter;
}

Iterator* Table::PrefetchingBlockReader(void* arg, const ReadOptions& options,
                                        const Slice& index_value) {
  IteratorState* state = reinterpret_cast<IteratorState*>(arg);
  return BlockReader(state->table, options, index_value, state->file, state);
}

Iterator* Table::NewIterator(const ReadOptions& options) const {
  return NewIterator(options, rep_->file);
}

Iterator* Table::NewIterator(const ReadOptions& options,
                             RandomAccessFile* data_file) const {
  IteratorState* state =
      new IteratorState{const_cast<Table*>(this), data_file, {}};
  Iterator* iter = NewTwoLevelIterator(
      rep_->index_block->NewIterator(rep_->options.comparator),
      &Table::PrefetchingBlockReader, state, options);
  iter->RegisterCleanup(&DeleteIteratorState, state, nullptr);
  return iter;
}

Status Table::InternalGet(const ReadOptions& options, const Slice& k, void* arg,
                          void (*handle_result)(void*, const Slice&,
                                                const Slice&)) {
  Status s;
  Iterator* iiter = rep_->index_block->NewIterator(rep_->options.comparator);
  iiter->Seek(k);
  if (iiter->Valid()) {
    Slice handle_value = iiter->value();
    FilterBlockReader* filter = rep_->filter;
    BlockHandle handle;
    if (filter != nullptr && handle.DecodeFrom(&handle_value).ok() &&
        !filter->KeyMayMatch(handle.offset(), k)) {
      // Not found
    } else {
      Iterator* block_iter =
          BlockReader(this, options, iiter->value(), rep_->file);
      block_iter->Seek(k);
      if (block_iter->Valid()) {
        (*handle_result)(arg, block_iter->key(), block_iter->value());
      }
      s = block_iter->status();
      delete block_iter;
    }
  }
  if (s.ok()) {
    s = iiter->status();
  }
  delete iiter;
  return s;
}

uint64_t Table::ApproximateOffsetOf(const Slice& key) const {
  Iterator* index_iter =
      rep_->index_block->NewIterator(rep_->options.comparator);
  index_iter->Seek(key);
  uint64_t result;
  if (index_iter->Valid()) {
    BlockHandle handle;
    Slice input = index_iter->value();
    Status s = handle.DecodeFrom(&input);
    if (s.ok()) {
      result = handle.offset();
    } else {
      // Strange: we can't decode the block handle in the index block.
      // We'll just return the offset of the metaindex block, which is
      // close to the whole file size for this case.
      result = rep_->metaindex_handle.offset();
    }
  } else {
    // key is past the last key in the file.  Approximate the offset
    // by returning the offset of the metaindex block (which is
    // right near the end of the file).
    result = rep_->metaindex_handle.offset();
  }
  delete index_iter;
  return result;
}

}  // namespace leveldb
