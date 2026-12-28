// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.

#include "pathobs/persistence.hpp"

#include "pathobs/digest.hpp"
#include "pathobs/version.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#include <io.h>
#else
#include <sys/file.h>
#include <unistd.h>
#endif

namespace pathobs {
namespace {

constexpr std::array<std::uint8_t, 8> kMagic = {'P', 'A', 'T', 'H', 'O', 'B', 'S', 0x01u};
constexpr std::uint32_t kEndianMarker = 0x01020304u;
constexpr std::uint32_t kFlagCleanShutdown = 0x00000001u;

struct HeaderSlot {
  std::uint32_t format_version{0};
  std::uint32_t flags{0};
  std::int64_t created_unix_nanos{0};
  std::int64_t opened_unix_nanos{0};
  std::uint32_t restart_count{0};
  std::uint64_t generation{0};
  bool valid{false};
};

void put_u32(std::uint8_t* out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xffu);
  }
}

void put_u64(std::uint8_t* out, std::uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xffu);
  }
}

void put_i64(std::uint8_t* out, std::int64_t value) {
  put_u64(out, static_cast<std::uint64_t>(value));
}

std::uint32_t get_u32(const std::uint8_t* in) {
  std::uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value |= static_cast<std::uint32_t>(in[i]) << (i * 8);
  }
  return value;
}

std::uint64_t get_u64(const std::uint8_t* in) {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(in[i]) << (i * 8);
  }
  return value;
}

std::int64_t get_i64(const std::uint8_t* in) { return static_cast<std::int64_t>(get_u64(in)); }

std::string io_error(const char* what, const std::filesystem::path& path) {
  // The narrow form of a path cannot hold every name a file can have.
  const std::u8string name = path.u8string();
  return std::string(what) + " failed for " + std::string(name.begin(), name.end());
}

/// Portable file open. On Windows the wide checked variant is used: it keeps
/// this translation unit free of warning suppressions and takes every name a
/// file can have. It also refuses a file that is already open. Elsewhere a lock
/// does that, because one store file has one owner.
std::FILE* open_file(const std::filesystem::path& path, const char* mode) {
#if defined(_WIN32)
  std::FILE* handle = nullptr;
  const std::wstring wide_mode(mode, mode + std::strlen(mode));
  if (::_wfopen_s(&handle, path.c_str(), wide_mode.c_str()) != 0) {
    return nullptr;
  }
  return handle;
#else
  std::FILE* handle = std::fopen(path.c_str(), mode);
  const bool reads_only = std::strcmp(mode, "rb") == 0;
  if (handle != nullptr &&
      ::flock(::fileno(handle), (reads_only ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
    std::fclose(handle);
    return nullptr;
  }
  return handle;
#endif
}

bool truncate_file(std::FILE* handle, std::uint64_t bytes) {
#if defined(_WIN32)
  return ::_chsize_s(::_fileno(handle), static_cast<long long>(bytes)) == 0;
#else
  return ::ftruncate(::fileno(handle), static_cast<off_t>(bytes)) == 0;
#endif
}

/// True when the file holds nothing but the zeros a store starts with: it is
/// empty, or its creation was interrupted before the first header was written.
Result<bool> creation_was_unfinished(std::FILE* handle) {
  std::array<std::uint8_t, kStoreHeaderBytes + 1> head{};
  if (std::fseek(handle, 0, SEEK_SET) != 0) {
    return Error{ErrorCode::IoFailure, "fseek failed while reading the store header"};
  }
  const std::size_t read = std::fread(head.data(), 1, head.size(), handle);
  if (std::ferror(handle) != 0) {
    return Error{ErrorCode::IoFailure, "fread failed while reading the store header"};
  }
  return read <= kStoreHeaderBytes &&
         std::all_of(head.begin(), head.end(), [](std::uint8_t byte) { return byte == 0; });
}

Result<HeaderSlot> read_header_slot(std::FILE* handle, std::uint64_t slot_index) {
  std::array<std::uint8_t, kStoreHeaderSlotBytes> slot{};
  if (std::fseek(handle, static_cast<long>(slot_index * kStoreHeaderSlotBytes), SEEK_SET) != 0) {
    return Error{ErrorCode::IoFailure, "fseek failed while reading a header slot"};
  }
  const std::size_t read = std::fread(slot.data(), 1, slot.size(), handle);
  HeaderSlot out;
  if (std::ferror(handle) != 0) {
    return Error{ErrorCode::IoFailure, "fread failed while reading a header slot"};
  }
  if (read != slot.size()) {
    return out;
  }
  if (std::memcmp(slot.data(), kMagic.data(), kMagic.size()) != 0) {
    return out;
  }
  if (get_u32(slot.data() + 12) != kStoreHeaderSlotBytes) {
    return out;
  }
  if (get_u32(slot.data() + 16) != kEndianMarker) {
    return out;
  }
  const std::uint32_t stored_checksum = get_u32(slot.data() + 56);
  const std::uint32_t computed =
      crc32c(std::span<const std::byte>(reinterpret_cast<const std::byte*>(slot.data()), 56));
  if (stored_checksum != computed) {
    return out;
  }
  out.format_version = get_u32(slot.data() + 8);
  out.flags = get_u32(slot.data() + 20);
  out.created_unix_nanos = get_i64(slot.data() + 24);
  out.opened_unix_nanos = get_i64(slot.data() + 32);
  out.restart_count = get_u32(slot.data() + 40);
  out.generation = get_u64(slot.data() + 48);
  out.valid = true;
  return out;
}

void write_record_header(std::uint8_t* header, std::size_t payload_bytes, RecordType type,
                         std::uint64_t sequence, std::uint32_t payload_checksum) {
  put_u32(header + 0, static_cast<std::uint32_t>(payload_bytes));
  const auto type_raw = static_cast<std::uint16_t>(type);
  header[4] = static_cast<std::uint8_t>(type_raw & 0xffu);
  header[5] = static_cast<std::uint8_t>((type_raw >> 8) & 0xffu);
  header[6] = 0;
  header[7] = 0;
  put_u64(header + 8, sequence);
  put_u32(header + 16, payload_checksum);
  put_u32(header + 20,
          crc32c(std::span<const std::byte>(reinterpret_cast<const std::byte*>(header), 20)));
  put_u64(header + 24, 0);
}

} // namespace

const char* to_string(RecordType type) noexcept {
  switch (type) {
    case RecordType::Source:
      return "source";
    case RecordType::TopologyGeneration:
      return "topology_generation";
    case RecordType::RouteGeneration:
      return "route_generation";
    case RecordType::Evidence:
      return "evidence";
    case RecordType::Comparison:
      return "comparison";
    case RecordType::Finding:
      return "finding";
    case RecordType::Marker:
      return "marker";
  }
  return "marker";
}

Result<RecordType> parse_record_type(std::uint16_t raw) {
  switch (raw) {
    case 1:
      return RecordType::Source;
    case 2:
      return RecordType::TopologyGeneration;
    case 3:
      return RecordType::RouteGeneration;
    case 4:
      return RecordType::Evidence;
    case 5:
      return RecordType::Comparison;
    case 6:
      return RecordType::Finding;
    case 7:
      return RecordType::Marker;
    default:
      return Error{ErrorCode::InvalidFormat, "unknown record type", std::to_string(raw)};
  }
}

PersistentStore::~PersistentStore() { close(); }

PersistentStore::PersistentStore(PersistentStore&& other) noexcept
    : path_(std::move(other.path_)),
      options_(other.options_),
      handle_(other.handle_),
      recovery_(other.recovery_),
      record_count_(other.record_count_),
      size_bytes_(other.size_bytes_),
      next_sequence_(other.next_sequence_),
      active_slot_(other.active_slot_),
      marked_clean_(other.marked_clean_) {
  other.handle_ = nullptr;
}

PersistentStore& PersistentStore::operator=(PersistentStore&& other) noexcept {
  if (this != &other) {
    close();
    path_ = std::move(other.path_);
    options_ = other.options_;
    handle_ = other.handle_;
    recovery_ = other.recovery_;
    record_count_ = other.record_count_;
    size_bytes_ = other.size_bytes_;
    next_sequence_ = other.next_sequence_;
    active_slot_ = other.active_slot_;
    marked_clean_ = other.marked_clean_;
    other.handle_ = nullptr;
  }
  return *this;
}

void PersistentStore::close() {
  if (handle_ != nullptr) {
    std::fflush(handle_);
    std::fclose(handle_);
    handle_ = nullptr;
  }
}

namespace {

/// Write one header slot into an arbitrary handle. Shared by the live store and
/// by compaction, so a rewritten store is indistinguishable from a store that
/// was closed and reopened.
bool write_slot(std::FILE* handle, std::uint64_t slot_index, std::uint64_t generation,
                std::uint32_t restart_count, bool clean, TimePoint created, TimePoint opened) {
  std::array<std::uint8_t, kStoreHeaderSlotBytes> slot{};
  std::memcpy(slot.data(), kMagic.data(), kMagic.size());
  put_u32(slot.data() + 8, PATHOBS_STORE_FORMAT_VERSION);
  put_u32(slot.data() + 12, static_cast<std::uint32_t>(kStoreHeaderSlotBytes));
  put_u32(slot.data() + 16, kEndianMarker);
  put_u32(slot.data() + 20, clean ? kFlagCleanShutdown : 0u);
  put_i64(slot.data() + 24, created.unix_nanos());
  put_i64(slot.data() + 32, opened.unix_nanos());
  put_u32(slot.data() + 40, restart_count);
  put_u32(slot.data() + 44, 0u);
  put_u64(slot.data() + 48, generation);
  put_u32(slot.data() + 56,
          crc32c(std::span<const std::byte>(reinterpret_cast<const std::byte*>(slot.data()), 56)));
  put_u32(slot.data() + 60, 0u);
  return std::fseek(handle, static_cast<long>(slot_index * kStoreHeaderSlotBytes), SEEK_SET) ==
             0 &&
         std::fwrite(slot.data(), 1, slot.size(), handle) == slot.size() &&
         std::fflush(handle) == 0;
}

} // namespace

Status PersistentStore::write_header_slot(std::uint64_t generation, std::uint32_t restart_count,
                                          bool clean, TimePoint created, TimePoint opened) {
  if (!write_slot(handle_, active_slot_, generation, restart_count, clean, created, opened)) {
    return Error{ErrorCode::IoFailure, io_error("writing the header", path_)};
  }
  return ok();
}

Status PersistentStore::write_next_header(bool clean, TimePoint opened) {
  const std::uint64_t previous_slot = active_slot_;
  active_slot_ = active_slot_ == 0 ? 1 : 0;
  const Status status = write_header_slot(recovery_.header_generation + 1, recovery_.restart_count,
                                          clean, recovery_.created_at, opened);
  if (!status.has_value()) {
    active_slot_ = previous_slot;
    return status;
  }
  recovery_.header_generation += 1;
  recovery_.incarnation = StoreIncarnationId::from_value(recovery_.header_generation);
  marked_clean_ = clean;
  return ok();
}

Result<PersistentStore> PersistentStore::open(const std::filesystem::path& path,
                                              const StoreOptions& options, TimePoint now) {
  const Status limits_valid = options.limits.validate();
  if (!limits_valid.has_value()) {
    return limits_valid.error();
  }
  if (!now.is_set()) {
    return Error{ErrorCode::InvalidArgument, "opening a store requires an evaluation time"};
  }

  PersistentStore store;
  store.path_ = path;
  store.options_ = options;
  store.recovery_.opened_at = now;

  store.handle_ = open_file(path, options.read_only ? "rb" : "r+b");
  if (store.handle_ == nullptr && !options.read_only) {
    // Only a file that does not exist is created. One that exists and could not
    // be opened belongs to somebody, and stays as it is.
    store.handle_ = open_file(path, "w+bx");
  }
  if (store.handle_ == nullptr) {
    return Error{ErrorCode::IoFailure, io_error("fopen", path)};
  }

  PATHOBS_TRY(unfinished, creation_was_unfinished(store.handle_));
  bool header_pending = false;
  if (unfinished) {
    if (options.read_only) {
      return Error{ErrorCode::CorruptStore, "store is too short to contain a header"};
    }
    const std::array<std::uint8_t, kStoreHeaderBytes> zero{};
    if (std::fseek(store.handle_, 0, SEEK_SET) != 0 ||
        std::fwrite(zero.data(), 1, zero.size(), store.handle_) != zero.size()) {
      return Error{ErrorCode::IoFailure, io_error("fwrite", path)};
    }
    store.active_slot_ = 0;
    const Status written = store.write_header_slot(1, 0, false, now, now);
    if (!written.has_value()) {
      return written.error();
    }
    store.recovery_.created = true;
    store.recovery_.created_at = now;
    store.recovery_.header_generation = 1;
    store.recovery_.restart_count = 0;
  } else {
    PATHOBS_TRY(primary, read_header_slot(store.handle_, 0));
    PATHOBS_TRY(secondary, read_header_slot(store.handle_, 1));
    const HeaderSlot* chosen = nullptr;
    std::uint64_t chosen_slot = 0;
    if (primary.valid && secondary.valid) {
      if (secondary.generation >= primary.generation) {
        chosen = &secondary;
        chosen_slot = 1;
      } else {
        chosen = &primary;
        chosen_slot = 0;
      }
    } else if (primary.valid) {
      chosen = &primary;
      chosen_slot = 0;
    } else if (secondary.valid) {
      chosen = &secondary;
      chosen_slot = 1;
      store.recovery_.used_secondary_header_slot = true;
    } else {
      return Error{ErrorCode::CorruptStore,
                   "neither header slot is valid; refusing to guess at the store contents"};
    }
    if (chosen->format_version != PATHOBS_STORE_FORMAT_VERSION) {
      return Error{ErrorCode::UnsupportedVersion, "store format version is not supported",
                   std::to_string(chosen->format_version)};
    }
    store.recovery_.created_at = TimePoint::from_unix_nanos(chosen->created_unix_nanos);
    store.recovery_.restart_count = chosen->restart_count;
    store.recovery_.header_generation = chosen->generation;
    store.recovery_.unclean_previous_shutdown = (chosen->flags & kFlagCleanShutdown) == 0u;
    if (options.read_only) {
      store.active_slot_ = chosen_slot;
    } else {
      store.active_slot_ = chosen_slot == 0 ? 1 : 0;
      header_pending = true;
    }
  }

  PATHOBS_TRY(valid_records, store.scan(!options.read_only));
  store.recovery_.valid_records = valid_records;
  store.record_count_ = valid_records;
  store.next_sequence_ = valid_records + 1;
  store.recovery_.bytes = store.size_bytes_;

  if (header_pending) {
    // Written last: a store that is refused has not been opened, so it counts
    // no restart and keeps the mark of its last shutdown.
    const Status written = store.write_header_slot(store.recovery_.header_generation + 1,
                                                   store.recovery_.restart_count + 1, false,
                                                   store.recovery_.created_at, now);
    if (!written.has_value()) {
      return written.error();
    }
    ++store.recovery_.header_generation;
    ++store.recovery_.restart_count;
  }
  store.recovery_.incarnation = StoreIncarnationId::from_value(
      store.recovery_.header_generation == 0 ? 1 : store.recovery_.header_generation);
  return store;
}

Result<std::uint64_t> PersistentStore::scan(bool truncate_corrupt_tail) {
  if (std::fseek(handle_, static_cast<long>(kStoreHeaderBytes), SEEK_SET) != 0) {
    return Error{ErrorCode::IoFailure, io_error("fseek", path_)};
  }

  std::uint64_t valid = 0;
  std::uint64_t offset = kStoreHeaderBytes;
  std::array<std::uint8_t, kStoreRecordHeaderBytes> header{};

  for (;;) {
    const std::size_t read = std::fread(header.data(), 1, header.size(), handle_);
    if (std::ferror(handle_) != 0) {
      return Error{ErrorCode::IoFailure, io_error("fread", path_)};
    }
    if (read == 0) {
      break;
    }
    if (read != header.size()) {
      if (!truncate_corrupt_tail) {
        recovery_.invalid_records = 1;
        return Error{ErrorCode::TruncatedInput, "store ends inside a record header"};
      }
      recovery_.corrupt_tail_truncated = true;
      recovery_.invalid_records = 1;
      recovery_.truncate_offset = offset;
      recovery_.truncate_detail = "store ends inside a record header";
      break;
    }

    const std::uint32_t payload_bytes = get_u32(header.data() + 0);
    const auto type_raw =
        static_cast<std::uint16_t>(header.data()[4] | (header.data()[5] << 8));
    const std::uint32_t payload_crc = get_u32(header.data() + 16);
    const std::uint32_t header_crc = get_u32(header.data() + 20);
    const std::uint32_t computed_header_crc = crc32c(std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(header.data()), 20));

    bool record_valid = header_crc == computed_header_crc;
    if (record_valid) {
      // An intact header describes a record somebody wrote on purpose. A record
      // this configuration or this version cannot take is not debris.
      if (payload_bytes > options_.limits.max_store_record_bytes) {
        return Error{ErrorCode::CapacityExceeded,
                     "store holds a record above the configured record bound",
                     "offset " + std::to_string(offset)};
      }
      const Result<RecordType> type = parse_record_type(type_raw);
      if (!type.has_value()) {
        return type.error();
      }
      std::vector<std::byte> payload(payload_bytes);
      if (payload_bytes > 0 &&
          std::fread(payload.data(), 1, payload_bytes, handle_) != payload_bytes) {
        if (std::ferror(handle_) != 0) {
          return Error{ErrorCode::IoFailure, io_error("fread", path_)};
        }
        record_valid = false;
      } else if (crc32c(std::span<const std::byte>(payload.data(), payload.size())) != payload_crc) {
        record_valid = false;
      }
    }

    if (!record_valid) {
      if (!truncate_corrupt_tail) {
        recovery_.invalid_records = 1;
        return Error{ErrorCode::CorruptStore, "store contains an invalid record",
                     "offset " + std::to_string(offset)};
      }
      recovery_.corrupt_tail_truncated = true;
      recovery_.invalid_records = 1;
      recovery_.truncate_offset = offset;
      recovery_.truncate_detail = "record failed its integrity check";
      break;
    }

    ++valid;
    offset += kStoreRecordHeaderBytes + payload_bytes;
    if (valid > options_.limits.max_store_records) {
      return Error{ErrorCode::CapacityExceeded,
                   "store holds more records than the configured bound"};
    }
  }

  if (recovery_.corrupt_tail_truncated && truncate_corrupt_tail) {
    if (std::fflush(handle_) != 0) {
      return Error{ErrorCode::IoFailure, io_error("fflush", path_)};
    }
    if (!truncate_file(handle_, recovery_.truncate_offset)) {
      return Error{ErrorCode::IoFailure, io_error("truncating the tail", path_)};
    }
  }

  // Every byte up to here has been read, which holds for any size of file.
  size_bytes_ = offset;
  return valid;
}

Status PersistentStore::append(RecordType type, std::span<const std::byte> payload) {
  if (handle_ == nullptr) {
    return Error{ErrorCode::InvalidState, "append on a closed store"};
  }
  if (options_.read_only) {
    return Error{ErrorCode::ReadOnlyStore, "append on a read only store"};
  }
  if (payload.size() > options_.limits.max_store_record_bytes) {
    return Error{ErrorCode::CapacityExceeded, "record exceeds the configured record bound"};
  }
  if (record_count_ + 1 > options_.limits.max_store_records) {
    return Error{ErrorCode::CapacityExceeded, "store has reached its configured record bound"};
  }

  const std::uint64_t record_bytes = kStoreRecordHeaderBytes + payload.size();
  if (size_bytes_ > options_.limits.max_store_bytes ||
      record_bytes > options_.limits.max_store_bytes - size_bytes_) {
    return Error{ErrorCode::CapacityExceeded, "store has reached its configured byte bound"};
  }

  if (marked_clean_) {
    // The store is in use again, so a crash from here on is a crash.
    const Status reopened = write_next_header(false, recovery_.opened_at);
    if (!reopened.has_value()) {
      return reopened;
    }
  }

  std::array<std::uint8_t, kStoreRecordHeaderBytes> header{};
  write_record_header(header.data(), payload.size(), type, next_sequence_, crc32c(payload));

  if (std::fseek(handle_, 0, SEEK_END) != 0) {
    return Error{ErrorCode::IoFailure, io_error("fseek", path_)};
  }
  if (std::fwrite(header.data(), 1, header.size(), handle_) != header.size()) {
    return append_failed("fwrite");
  }
  if (!payload.empty() &&
      std::fwrite(payload.data(), 1, payload.size(), handle_) != payload.size()) {
    return append_failed("fwrite");
  }
  if (std::fflush(handle_) != 0) {
    return append_failed("fflush");
  }

  ++record_count_;
  size_bytes_ += record_bytes;
  ++next_sequence_;
  return ok();
}

/// Take back what a failed append left in the file. Recovery stops at the first
/// partial record, so it would hide every record that is appended after it.
Error PersistentStore::append_failed(const char* what) {
  std::clearerr(handle_);
  const bool flushed = std::fflush(handle_) == 0;
  std::clearerr(handle_);
  if (!truncate_file(handle_, size_bytes_) || !flushed) {
    close();
  }
  return Error{ErrorCode::IoFailure, io_error(what, path_)};
}

Result<std::vector<StoredRecord>> PersistentStore::read_all() const {
  std::vector<StoredRecord> records;
  if (handle_ == nullptr) {
    return Error{ErrorCode::InvalidState, "read_all on a closed store"};
  }
  // The store's own handle is used on purpose. Opening the file a second time
  // while this instance holds it open is refused by Windows for read/write
  // modes, and a store that cannot read itself back would be useless.
  std::FILE* handle = handle_;
  if (std::fseek(handle, static_cast<long>(kStoreHeaderBytes), SEEK_SET) != 0) {
    return Error{ErrorCode::IoFailure, io_error("fseek", path_)};
  }

  std::array<std::uint8_t, kStoreRecordHeaderBytes> header{};
  for (;;) {
    const std::size_t read = std::fread(header.data(), 1, header.size(), handle);
    if (std::ferror(handle) != 0) {
      std::clearerr(handle);
      return Error{ErrorCode::IoFailure, io_error("fread", path_)};
    }
    if (read == 0) {
      break;
    }
    if (read != header.size()) {
      return Error{ErrorCode::TruncatedInput, "store ends inside a record header"};
    }
    const std::uint32_t payload_bytes = get_u32(header.data() + 0);
    const auto type_raw =
        static_cast<std::uint16_t>(header.data()[4] | (header.data()[5] << 8));
    const std::uint64_t sequence = get_u64(header.data() + 8);
    const std::uint32_t payload_crc = get_u32(header.data() + 16);
    const std::uint32_t header_crc = get_u32(header.data() + 20);
    if (crc32c(std::span<const std::byte>(reinterpret_cast<const std::byte*>(header.data()), 20)) !=
        header_crc) {
      return Error{ErrorCode::CorruptStore, "record header failed its integrity check"};
    }
    if (payload_bytes > options_.limits.max_store_record_bytes) {
      return Error{ErrorCode::CapacityExceeded, "record exceeds the configured record bound"};
    }
    const Result<RecordType> type = parse_record_type(type_raw);
    if (!type.has_value()) {
      return type.error();
    }
    StoredRecord record;
    record.type = type.value();
    record.sequence = sequence;
    record.payload.resize(payload_bytes);
    if (payload_bytes > 0 &&
        std::fread(record.payload.data(), 1, payload_bytes, handle) != payload_bytes) {
      return Error{ErrorCode::TruncatedInput, "store ends inside a record payload"};
    }
    if (crc32c(std::span<const std::byte>(record.payload.data(), record.payload.size())) !=
        payload_crc) {
      return Error{ErrorCode::CorruptStore, "record payload failed its integrity check"};
    }
    records.push_back(std::move(record));
    if (records.size() > options_.limits.max_store_records) {
      return Error{ErrorCode::CapacityExceeded, "store holds more records than the bound"};
    }
  }
  if (std::fseek(handle, 0, SEEK_END) != 0) {
    return Error{ErrorCode::IoFailure, io_error("fseek", path_)};
  }
  return records;
}

Result<std::size_t> PersistentStore::compact(std::size_t keep_newest) {
  if (options_.read_only) {
    return Error{ErrorCode::ReadOnlyStore, "compaction of a read only store"};
  }
  PATHOBS_TRY(records, read_all());
  const std::size_t keep = keep_newest == 0 ? 0 : std::min<std::size_t>(keep_newest, records.size());
  const std::size_t first = records.size() - keep;

  const std::filesystem::path temporary = std::filesystem::path(path_.string() + ".compact");
  std::FILE* out = open_file(temporary, "w+b");
  if (out == nullptr) {
    return Error{ErrorCode::IoFailure, io_error("fopen", temporary)};
  }

  const auto abandon = [&temporary](std::FILE* handle, const char* what) {
    std::fclose(handle);
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    return Error{ErrorCode::IoFailure, io_error(what, temporary)};
  };

  const std::array<std::uint8_t, kStoreHeaderBytes> zero{};
  if (std::fwrite(zero.data(), 1, zero.size(), out) != zero.size()) {
    return abandon(out, "fwrite");
  }

  std::uint64_t written = 0;
  std::uint64_t written_bytes = kStoreHeaderBytes;
  for (std::size_t i = first; i < records.size(); ++i) {
    const StoredRecord& record = records[i];
    std::array<std::uint8_t, kStoreRecordHeaderBytes> header{};
    write_record_header(header.data(), record.payload.size(), record.type, written + 1,
                        crc32c(std::span<const std::byte>(record.payload.data(),
                                                         record.payload.size())));
    if (std::fwrite(header.data(), 1, header.size(), out) != header.size() ||
        (!record.payload.empty() &&
         std::fwrite(record.payload.data(), 1, record.payload.size(), out) !=
             record.payload.size())) {
      return abandon(out, "fwrite");
    }
    ++written;
    written_bytes += kStoreRecordHeaderBytes + record.payload.size();
  }
  // The rewritten file carries a real header before it replaces the original, so
  // a crash between the rename and the reopen still leaves a store that opens.
  if (!write_slot(out, 0, recovery_.header_generation + 1, recovery_.restart_count, false,
                  recovery_.created_at, recovery_.opened_at)) {
    return abandon(out, "writing the header");
  }
  if (std::fclose(out) != 0) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    return Error{ErrorCode::IoFailure, io_error("fclose", temporary)};
  }

  close();
  std::error_code rename_error;
  std::filesystem::rename(temporary, path_, rename_error);
  // Either way the store goes on with the file that now has its name: the
  // compacted one, or the original when it could not be replaced. Compaction is
  // neither a restart nor a shutdown, so nothing is recovered here.
  handle_ = open_file(path_, "r+b");
  if (rename_error) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    return Error{ErrorCode::IoFailure, "compaction could not replace the store",
                 rename_error.message()};
  }
  if (handle_ == nullptr) {
    return Error{ErrorCode::IoFailure, io_error("fopen", path_)};
  }
  record_count_ = written;
  size_bytes_ = written_bytes;
  next_sequence_ = written + 1;
  active_slot_ = 0;
  marked_clean_ = false;
  recovery_.header_generation += 1;
  recovery_.incarnation = StoreIncarnationId::from_value(recovery_.header_generation);
  return keep;
}

Status PersistentStore::mark_clean(TimePoint now) {
  if (options_.read_only) {
    return ok();
  }
  if (handle_ == nullptr) {
    return Error{ErrorCode::InvalidState, "mark_clean on a closed store"};
  }
  return write_next_header(true, now);
}

} // namespace pathobs
