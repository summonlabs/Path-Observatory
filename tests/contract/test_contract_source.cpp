// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// Sequences, findings and history, one case for each promise that was once
// broken.

#include "contract_support.hpp"

#include "pathobs/finding.hpp"
#include "pathobs/history.hpp"

#include <algorithm>
#include <cstdint>

using namespace contract;

namespace {

ComparisonResult result_at(TimePoint evaluated_at, std::uint64_t group = 1) {
  ComparisonResult result;
  result.generation = RouteGenerationId::from_value(7);
  result.group = MaybeId<PathGroupId>(PathGroupId::from_value(group));
  result.outcome = MatchOutcome::Match;
  result.evaluated_at = evaluated_at;
  result.seal();
  return result;
}

Finding finding_about(std::uint64_t group, FindingStatus status) {
  Finding finding;
  finding.cls = DivergenceClass::DeviceMismatch;
  finding.group = MaybeId<PathGroupId>(PathGroupId::from_value(group));
  finding.generation = RouteGenerationId::from_value(7);
  finding.occurrences = 1;
  finding.first_seen = base_time();
  finding.last_seen = base_time();
  finding.status = status;
  finding.seal();
  return finding;
}

} // namespace

PATHOBS_TEST(source, a_superseded_incarnation_does_not_come_back) {
  SourceSequenceLedger ledger;
  const SourceId source = SourceId::from_value(2);
  const auto first = SourceIncarnationId::from_value(7);
  const auto second = SourceIncarnationId::from_value(8);
  const auto at = [](std::uint64_t value) { return SourceSequence::from_value(value); };
  CHECK(ledger.observe(source, first, at(5)).verdict == SourceSequenceLedger::Verdict::InOrder);
  CHECK(ledger.observe(source, second, at(1)).verdict ==
        SourceSequenceLedger::Verdict::NewIncarnation);
  CHECK(ledger.observe(source, first, at(5)).verdict == SourceSequenceLedger::Verdict::Replay);
  CHECK(ledger.observe(source, second, at(2)).verdict == SourceSequenceLedger::Verdict::InOrder);
}

PATHOBS_TEST(source, a_finding_lists_its_evidence_in_ascending_order) {
  synthetic::LabOptions lab;
  lab.diverge = true;
  lab.evidence_count = 8;
  Bench bench(lab);
  FindingRegistry registry(default_limits());
  const auto recorded = registry.record(bench.compare_group(bench.fabric.evidence), base_time());
  REQUIRE(recorded.has_value());
  const auto finding = registry.find(recorded.value());
  REQUIRE(finding.has_value());
  CHECK_EQ(finding.value().evidence.size(), 8u);
  CHECK(std::is_sorted(finding.value().evidence.begin(), finding.value().evidence.end()));
}

PATHOBS_TEST(source, findings_that_were_evicted_do_not_block_a_restart) {
  Limits limits;
  limits.max_findings = 1;
  FindingRegistry registry(limits);
  REQUIRE(registry.restore(finding_about(1, FindingStatus::Resolved)).has_value());
  const Finding later = finding_about(2, FindingStatus::Open);
  CHECK(registry.restore(later).has_value());
  CHECK(registry.contains(later.id));
}

PATHOBS_TEST(source, the_last_stored_state_of_a_finding_is_the_one_restored) {
  FindingRegistry registry(default_limits());
  const Finding open = finding_about(1, FindingStatus::Open);
  REQUIRE(registry.restore(open).has_value());
  REQUIRE(registry.restore(finding_about(1, FindingStatus::Acknowledged)).has_value());
  const auto restored = registry.find(open.id);
  REQUIRE(restored.has_value());
  CHECK_EQ(restored.value().status, FindingStatus::Acknowledged);
}

PATHOBS_TEST(source, pruning_finds_an_old_record_behind_a_younger_one) {
  HistoryStore history(default_limits());
  const TimePoint now = after(base_time(), 2 * 3600);
  REQUIRE(history.append(result_at(now)).has_value());
  REQUIRE(history.append(result_at(base_time())).has_value());
  const auto pruned = history.prune(now);
  REQUIRE(pruned.has_value());
  CHECK_EQ(pruned.value(), 1u);
  CHECK_EQ(history.size(), 1u);
}

PATHOBS_TEST(source, the_oldest_record_there_can_be_is_outside_the_window) {
  HistoryStore history(default_limits());
  REQUIRE(history.append(result_at(TimePoint::from_unix_nanos(INT64_MIN + 1))).has_value());
  HistoryQuery query;
  query.now = base_time();
  query.apply_window = true;
  const HistoryQueryResult answer = history.query(query);
  CHECK_EQ(answer.records.size(), 0u);
  CHECK_EQ(answer.excluded_by_window, 1u);
}

PATHOBS_TEST(source, a_long_history_takes_the_next_record_at_once) {
  // Far below the default bound of records, with a subject for each.
  constexpr std::uint64_t kSubjects = 8000;
  HistoryStore history(default_limits());
  for (std::uint64_t subject = 1; subject <= kSubjects; ++subject) {
    REQUIRE(history.append(result_at(base_time(), subject)).has_value());
  }
  CHECK_EQ(history.size(), kSubjects);
}
