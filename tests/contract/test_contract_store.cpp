// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// The store, one case for each promise that was once broken.

#include "contract_support.hpp"

#include "pathobs/digest.hpp"
#include "pathobs/persistence.hpp"

#include <array>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <span>
#include <string_view>
#include <thread>

using namespace contract;

namespace {

std::span<const std::byte> bytes_of(std::string_view text) {
  return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

Result<PersistentStore> open(const std::filesystem::path& path, const Limits& limits = {},
                             bool read_only = false) {
  StoreOptions options;
  options.limits = limits;
  options.read_only = read_only;
  return PersistentStore::open(path, options, base_time());
}

/// A store with these records that was shut down in order.
bool write_store(const std::filesystem::path& path, const std::vector<std::string>& records) {
  Result<PersistentStore> store = open(path);
  if (!store.has_value()) {
    return false;
  }
  for (const auto& record : records) {
    if (!store.value().append(RecordType::Marker, bytes_of(record)).has_value()) {
      return false;
    }
  }
  return store.value().mark_clean(base_time()).has_value();
}

std::string content_of(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void put_content(const std::filesystem::path& path, const std::string& content) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << content;
}

} // namespace

PATHOBS_TEST(store, a_store_that_is_busy_is_never_created_anew) {
  const Directory directory;
  const std::filesystem::path path = directory.file("busy.pob");
  REQUIRE(write_store(path, {"kept"}));
  std::atomic<bool> done{false};
  std::thread reader([&path, &done]() {
    while (!done.load(std::memory_order_acquire)) {
      static_cast<void>(open(path, {}, true));
    }
  });
  bool kept = true;
  for (int round = 0; round < 4000 && kept; ++round) {
    const Result<PersistentStore> store = open(path);
    kept = !store.has_value() || store.value().record_count() == 1;
  }
  done.store(true, std::memory_order_release);
  reader.join();
  CHECK(kept);
}

PATHOBS_TEST(store, a_short_file_that_is_no_store_is_left_alone) {
  const Directory directory;
  const std::filesystem::path path = directory.file("notes.txt");
  put_content(path, "somebody's notes");
  const Result<PersistentStore> store = open(path);
  CHECK(!store.has_value());
  CHECK_EQ(content_of(path), std::string("somebody's notes"));
}

PATHOBS_TEST(store, a_creation_that_was_interrupted_can_be_repeated) {
  const Directory directory;
  const std::filesystem::path path = directory.file("unfinished.pob");
  put_content(path, std::string(kStoreHeaderBytes, '\0'));
  const Result<PersistentStore> store = open(path);
  REQUIRE(store.has_value());
  CHECK(store.value().recovery().created);
}

PATHOBS_TEST(store, a_record_above_the_bound_is_refused_and_kept) {
  const Directory directory;
  const std::filesystem::path path = directory.file("large.pob");
  REQUIRE(write_store(path, {"small", std::string(200, 'x'), "small"}));
  Limits limits;
  limits.max_store_record_bytes = 100;
  const Result<PersistentStore> refused = open(path, limits);
  CHECK(!refused.has_value());
  const Result<PersistentStore> store = open(path);
  REQUIRE(store.has_value());
  CHECK_EQ(store.value().record_count(), 3u);
}

PATHOBS_TEST(store, a_record_of_a_later_version_is_refused_and_kept) {
  const Directory directory;
  const std::filesystem::path path = directory.file("later.pob");
  REQUIRE(write_store(path, {"first", "second"}));
  std::string content = content_of(path);
  content[kStoreHeaderBytes + 4] = static_cast<char>(99);
  const std::uint32_t checksum =
      crc32c(bytes_of(std::string_view(content).substr(kStoreHeaderBytes, 20)));
  for (std::size_t i = 0; i < 4; ++i) {
    content[kStoreHeaderBytes + 20 + i] = static_cast<char>((checksum >> (i * 8)) & 0xffu);
  }
  put_content(path, content);
  CHECK(!open(path).has_value());
  CHECK_EQ(content_of(path).size(), content.size());
}

PATHOBS_TEST(store, a_refused_open_is_no_restart) {
  const Directory directory;
  const std::filesystem::path path = directory.file("refused.pob");
  REQUIRE(write_store(path, {"first", "second"}));
  Limits limits;
  limits.max_store_records = 1;
  CHECK(!open(path, limits).has_value());
  const Result<PersistentStore> store = open(path);
  REQUIRE(store.has_value());
  CHECK_EQ(store.value().recovery().restart_count, 1u);
  CHECK(!store.value().recovery().unclean_previous_shutdown);
}

PATHOBS_TEST(store, a_store_in_use_after_its_clean_mark_was_not_shut_down) {
  const Directory directory;
  const std::filesystem::path path = directory.file("reused.pob");
  {
    Result<PersistentStore> store = open(path);
    REQUIRE(store.has_value());
    REQUIRE(store.value().mark_clean(base_time()).has_value());
    REQUIRE(store.value().append(RecordType::Marker, bytes_of("late")).has_value());
  }
  const Result<PersistentStore> store = open(path);
  REQUIRE(store.has_value());
  CHECK_EQ(store.value().record_count(), 1u);
  CHECK(store.value().recovery().unclean_previous_shutdown);
}

PATHOBS_TEST(store, compaction_is_neither_a_restart_nor_a_crash) {
  const Directory directory;
  const std::filesystem::path path = directory.file("compact.pob");
  {
    Result<PersistentStore> store = open(path);
    REQUIRE(store.has_value());
    REQUIRE(store.value().append(RecordType::Marker, bytes_of("old")).has_value());
    REQUIRE(store.value().append(RecordType::Marker, bytes_of("new")).has_value());
    REQUIRE(store.value().compact(1).has_value());
    CHECK_EQ(store.value().recovery().restart_count, 0u);
    CHECK(!store.value().recovery().unclean_previous_shutdown);
    CHECK_EQ(store.value().size_bytes(), kStoreHeaderBytes + kStoreRecordHeaderBytes + 3);
    REQUIRE(store.value().append(RecordType::Marker, bytes_of("next")).has_value());
    REQUIRE(store.value().mark_clean(base_time()).has_value());
  }
  const Result<PersistentStore> store = open(path);
  REQUIRE(store.has_value());
  CHECK_EQ(store.value().recovery().restart_count, 1u);
  CHECK(!store.value().recovery().unclean_previous_shutdown);
  const auto records = store.value().read_all();
  REQUIRE(records.has_value());
  REQUIRE(records.value().size() == 2u);
  CHECK_EQ(records.value()[1].sequence, 2u);
}

PATHOBS_TEST(store, a_store_can_have_any_name) {
  const Directory directory;
  const std::filesystem::path path = directory.file("") / std::filesystem::path(u"\u89b3\u6e2c.pob");
  CHECK(write_store(path, {"first"}));
  CHECK(std::filesystem::exists(path));
}

PATHOBS_TEST(store, a_truncated_record_is_counted_in_the_report) {
  const Directory directory;
  const std::filesystem::path path = directory.file("debris.pob");
  REQUIRE(write_store(path, {"first"}));
  put_content(path, content_of(path) + "debris that is long enough to be a header");
  const Result<PersistentStore> store = open(path);
  REQUIRE(store.has_value());
  CHECK(store.value().recovery().corrupt_tail_truncated);
  CHECK_EQ(store.value().recovery().invalid_records, 1u);
}
