// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// The runtime, one case for each promise that was once broken.

#include "contract_support.hpp"

#include <algorithm>
#include <cstdint>

using namespace contract;

namespace {

/// A plan of generation 8 behind that of generation 7, and evidence that
/// follows it.
synthetic::LabFabric next_plan() {
  synthetic::LabOptions lab;
  lab.route_generation = 8;
  lab.first_sequence = 2;
  return fabric_of(lab);
}

/// Divergent evidence about generation 7 and a finding for it. Returns the
/// identity of the finding.
FindingId find_divergence(ObservatoryRuntime& runtime) {
  synthetic::LabOptions lab;
  lab.diverge = true;
  const synthetic::LabFabric fabric = fabric_of(lab);
  CHECK(publish(runtime, fabric));
  CHECK(ingest(runtime, fabric.evidence.front()));
  CHECK(runtime.compare_group(fabric.group).has_value());
  const std::vector<Finding> findings = runtime.findings();
  CHECK_EQ(findings.size(), 1u);
  return findings.empty() ? FindingId{} : findings.front().id;
}

std::size_t stored(const std::filesystem::path& path, RecordType type) {
  StoreOptions options;
  options.read_only = true;
  const Result<PersistentStore> store = PersistentStore::open(path, options, base_time());
  if (!store.has_value()) {
    FAIL_WITH(describe(store.error()));
    return 0;
  }
  const auto records = store.value().read_all();
  if (!records.has_value()) {
    FAIL_WITH(describe(records.error()));
    return 0;
  }
  return static_cast<std::size_t>(
      std::count_if(records.value().begin(), records.value().end(),
                    [type](const StoredRecord& record) { return record.type == type; }));
}

} // namespace

PATHOBS_TEST(runtime, a_refused_registration_does_not_block_the_next_start) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("sources.pob");
  const synthetic::LabFabric fabric = fabric_of({});
  {
    const auto runtime = make_runtime(setup);
    REQUIRE(runtime != nullptr);
    REQUIRE(register_sources(*runtime, fabric));
    SourceDescriptor other = fabric.sources.front();
    other.name = "somebody else";
    CHECK(!runtime->register_source(other).has_value());
    REQUIRE(runtime->stop().has_value());
  }
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  CHECK_EQ(runtime->sources().size(), 2u);
}

PATHOBS_TEST(runtime, a_repeated_registration_is_stored_once) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("repeated.pob");
  {
    const auto runtime = make_runtime(setup);
    REQUIRE(runtime != nullptr);
    const synthetic::LabFabric fabric = fabric_of({});
    for (int round = 0; round < 3; ++round) {
      REQUIRE(register_sources(*runtime, fabric));
    }
    REQUIRE(runtime->stop().has_value());
  }
  CHECK_EQ(stored(setup.store, RecordType::Source), 2u);
}

PATHOBS_TEST(runtime, a_replay_is_still_a_replay_after_a_restart) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("replay.pob");
  synthetic::LabOptions lab;
  lab.evidence_count = 3;
  const synthetic::LabFabric fabric = fabric_of(lab);
  {
    const auto runtime = make_runtime(setup);
    REQUIRE(runtime != nullptr);
    REQUIRE(publish(*runtime, fabric));
    for (const auto& evidence : fabric.evidence) {
      REQUIRE(ingest(*runtime, evidence));
    }
    REQUIRE(runtime->stop().has_value());
  }
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  ObservedPathEvidence rewritten = fabric.evidence[1];
  rewritten.note = "the same sequence with another content";
  rewritten.seal();
  const auto result = runtime->ingest_evidence(rewritten);
  REQUIRE(result.has_value());
  CHECK(!result.value().accepted);
  CHECK(result.value().replay);
}

PATHOBS_TEST(runtime, a_gap_is_still_a_gap_after_a_restart) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("gap.pob");
  synthetic::LabOptions lab;
  lab.evidence_count = 3;
  const synthetic::LabFabric fabric = fabric_of(lab);
  {
    const auto runtime = make_runtime(setup);
    REQUIRE(runtime != nullptr);
    REQUIRE(publish(*runtime, fabric));
    REQUIRE(ingest(*runtime, fabric.evidence[0]));
    REQUIRE(ingest(*runtime, fabric.evidence[2]));
    REQUIRE(runtime->stop().has_value());
  }
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  REQUIRE(publish(*runtime, fabric));
  const auto result = runtime->compare_group(fabric.group);
  REQUIRE(result.has_value());
  CHECK(result.value().has_class(DivergenceClass::ObservationGap));
  CHECK(!result.value().is_compliance());
}

PATHOBS_TEST(runtime, a_stopped_runtime_starts_again_with_what_it_had) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("again.pob");
  const synthetic::LabFabric fabric = fabric_of({});
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  REQUIRE(publish(*runtime, fabric));
  REQUIRE(ingest(*runtime, fabric.evidence.front()));
  REQUIRE(runtime->compare_all().has_value());
  REQUIRE(runtime->stop().has_value());
  REQUIRE(runtime->start().has_value());
  const RuntimeStats stats = runtime->stats();
  CHECK_EQ(stats.evidence_records, 1u);
  CHECK_EQ(stats.history, 1u);
  CHECK_EQ(runtime->sources().size(), 2u);
}

PATHOBS_TEST(runtime, a_group_is_compared_with_the_current_plan) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric first = fabric_of({});
  REQUIRE(publish(*runtime, first));
  REQUIRE(ingest(*runtime, first.evidence.front()));
  const synthetic::LabFabric second = next_plan();
  REQUIRE(publish(*runtime, second));
  REQUIRE(ingest(*runtime, second.evidence.front()));
  const auto result = runtime->compare_group(second.group);
  REQUIRE(result.has_value());
  CHECK_EQ(result.value().generation.value(), 8u);
  CHECK_EQ(result.value().outcome, MatchOutcome::Match);
}

PATHOBS_TEST(runtime, a_resolved_finding_is_resolved_after_a_restart) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("resolved.pob");
  FindingId id;
  {
    const auto runtime = make_runtime(setup);
    REQUIRE(runtime != nullptr);
    id = find_divergence(*runtime);
    const synthetic::LabFabric second = next_plan();
    REQUIRE(publish(*runtime, second));
    REQUIRE(ingest(*runtime, second.evidence.front()));
    REQUIRE(runtime->compare_group(second.group).has_value());
    REQUIRE(runtime->stop().has_value());
  }
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  const auto finding = runtime->finding(id);
  REQUIRE(finding.has_value());
  CHECK_EQ(finding.value().status, FindingStatus::Resolved);
}

PATHOBS_TEST(runtime, an_acknowledged_finding_is_acknowledged_after_a_restart) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("acknowledged.pob");
  FindingId id;
  {
    const auto runtime = make_runtime(setup);
    REQUIRE(runtime != nullptr);
    id = find_divergence(*runtime);
    REQUIRE(runtime->acknowledge_finding(id).has_value());
    REQUIRE(runtime->stop().has_value());
  }
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  const auto finding = runtime->finding(id);
  REQUIRE(finding.has_value());
  CHECK_EQ(finding.value().status, FindingStatus::Acknowledged);
}

PATHOBS_TEST(runtime, a_match_beside_a_fenced_record_settles_older_findings) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const FindingId id = find_divergence(*runtime);
  const synthetic::LabFabric second = next_plan();
  REQUIRE(publish(*runtime, second));
  REQUIRE(ingest(*runtime, second.evidence.front()));
  ObservedPathEvidence behind = second.evidence.front();
  behind.revision = RevisionId::from_value(behind.revision.value() - 1);
  REQUIRE(ingest(*runtime, renumbered(behind, 3)));
  const auto result = runtime->compare_group(second.group);
  REQUIRE(result.has_value());
  CHECK_EQ(result.value().outcome, MatchOutcome::Match);
  CHECK(result.value().has_class(DivergenceClass::RevisionFenced));
  const auto finding = runtime->finding(id);
  REQUIRE(finding.has_value());
  CHECK_EQ(finding.value().status, FindingStatus::Resolved);
}

PATHOBS_TEST(runtime, only_an_authority_publishes_expected_state) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(register_sources(*runtime, fabric));
  TopologyGeneration topology = fabric.topology;
  topology.source = fabric.sources[1].id;
  CHECK(!runtime->publish_topology(topology).has_value());
  REQUIRE(runtime->publish_topology(fabric.topology).has_value());
  RouteGeneration routes = fabric.routes;
  routes.source = fabric.sources[1].id;
  CHECK(!runtime->publish_routes(routes).has_value());
  CHECK(!runtime->has_routes());
}

PATHOBS_TEST(runtime, only_an_observer_supplies_evidence) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(publish(*runtime, fabric));
  ObservedPathEvidence evidence = fabric.evidence.front();
  evidence.source = fabric.sources[0].id;
  evidence.seal();
  const auto result = runtime->ingest_evidence(evidence);
  REQUIRE(result.has_value());
  CHECK(!result.value().accepted);
  CHECK_EQ(result.value().reason, DivergenceClass::AuthorityInsufficient);
}

PATHOBS_TEST(runtime, another_plan_under_the_same_revision_is_refused) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(publish(*runtime, fabric));
  RouteGeneration routes = fabric.routes;
  routes.paths.front().hops[1].device = DeviceId::from_value(77);
  CHECK(!runtime->publish_routes(routes).has_value());
  TopologyGeneration topology = fabric.topology;
  topology.devices.front().name = "renamed";
  CHECK(!runtime->publish_topology(topology).has_value());
  CHECK(runtime->publish_topology(fabric.topology).has_value());
  CHECK(runtime->publish_routes(fabric.routes).has_value());
}

PATHOBS_TEST(runtime, the_same_generation_in_a_new_epoch_is_a_publication) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(publish(*runtime, fabric));
  fabric.topology.epoch = EpochId::from_value(2);
  fabric.routes.epoch = EpochId::from_value(2);
  REQUIRE(runtime->publish_topology(fabric.topology).has_value());
  REQUIRE(runtime->publish_routes(fabric.routes).has_value());
  CHECK_EQ(runtime->authority_state().epoch.value(), 2u);
  ObservedPathEvidence evidence = fabric.evidence.front();
  evidence.epoch = EpochId::from_value(2);
  evidence.seal();
  REQUIRE(ingest(*runtime, evidence));
  const auto result = runtime->compare_group(fabric.group);
  REQUIRE(result.has_value());
  CHECK_EQ(result.value().outcome, MatchOutcome::Match);
}

PATHOBS_TEST(runtime, a_refused_record_can_be_delivered_again) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(register_sources(*runtime, fabric));
  ObservedPathEvidence evidence = fabric.evidence.front();
  evidence.route_generation = {};
  evidence.seal();
  // No plan is current that the record could belong to.
  CHECK(!ingest(*runtime, evidence));
  REQUIRE(publish(*runtime, fabric));
  CHECK(ingest(*runtime, evidence));
}

PATHOBS_TEST(runtime, evidence_before_its_plan_is_placed_when_the_plan_comes) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(register_sources(*runtime, fabric));
  ObservedPathEvidence evidence = fabric.evidence.front();
  evidence.group = {};
  evidence.seal();
  REQUIRE(ingest(*runtime, evidence));
  REQUIRE(publish(*runtime, fabric));
  const auto result = runtime->compare_group(fabric.group);
  REQUIRE(result.has_value());
  CHECK_EQ(result.value().outcome, MatchOutcome::Match);
  CHECK_EQ(runtime->stats().evidence_buckets, 1u);
}

PATHOBS_TEST(runtime, evidence_that_names_no_generation_survives_a_restart) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("unnamed.pob");
  const synthetic::LabFabric fabric = fabric_of({});
  {
    const auto runtime = make_runtime(setup);
    REQUIRE(runtime != nullptr);
    REQUIRE(publish(*runtime, fabric));
    ObservedPathEvidence evidence = fabric.evidence.front();
    evidence.route_generation = {};
    evidence.seal();
    REQUIRE(ingest(*runtime, evidence));
    REQUIRE(runtime->stop().has_value());
  }
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  CHECK_EQ(runtime->stats().evidence_records, 1u);
  REQUIRE(publish(*runtime, fabric));
  const auto result = runtime->compare_group(fabric.group);
  REQUIRE(result.has_value());
  CHECK_EQ(result.value().evidence_considered, 1u);
}

PATHOBS_TEST(runtime, no_evidence_is_dropped_while_the_plan_is_missing) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("groups.pob");
  setup.limits.max_evidence_per_comparison = 1;
  synthetic::LabOptions lab;
  lab.multipath_members = 2;
  Bench bench(lab);
  split_groups(bench);
  {
    const auto runtime = make_runtime(setup);
    REQUIRE(runtime != nullptr);
    REQUIRE(publish(*runtime, bench.fabric));
    for (std::size_t path = 0; path < 2; ++path) {
      // Only the plan can tell which group a path belongs to.
      ObservedPathEvidence evidence = following(bench, path, path + 1);
      evidence.group = {};
      evidence.seal();
      REQUIRE(ingest(*runtime, evidence));
    }
    REQUIRE(runtime->stop().has_value());
  }
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  CHECK_EQ(runtime->stats().evidence_records, 2u);
  REQUIRE(publish(*runtime, bench.fabric));
  for (std::uint64_t group = 1; group <= 2; ++group) {
    const auto result = runtime->compare_group(PathGroupId::from_value(group));
    REQUIRE(result.has_value());
    CHECK_EQ(result.value().outcome, MatchOutcome::Match);
  }
}

PATHOBS_TEST(runtime, the_comparison_of_a_path_is_about_that_path) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(publish(*runtime, fabric));
  REQUIRE(ingest(*runtime, fabric.evidence.front()));
  const auto result = runtime->compare_path(fabric.primary_path);
  REQUIRE(result.has_value());
  CHECK(result.value().path.present());
  HistoryQuery query;
  query.path = MaybeId<PathId>(fabric.primary_path);
  const auto history = runtime->history(query);
  REQUIRE(history.has_value());
  CHECK_EQ(history.value().records.size(), 1u);
}

PATHOBS_TEST(runtime, a_batch_above_the_bound_is_refused_to_its_caller) {
  RuntimeSetup setup;
  setup.limits.max_evidence_per_ingest_batch = 2;
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  synthetic::LabOptions lab;
  lab.evidence_count = 3;
  const synthetic::LabFabric fabric = fabric_of(lab);
  REQUIRE(publish(*runtime, fabric));
  const Status submitted = runtime->submit_batch(fabric.evidence);
  CHECK(!submitted.has_value());
  REQUIRE(runtime->drain().has_value());
}

PATHOBS_TEST(runtime, nothing_is_accepted_before_the_store_is_open) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("early.pob");
  setup.start = false;
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  CHECK(!runtime->register_source(fabric.sources.front()).has_value());
  REQUIRE(runtime->start().has_value());
  REQUIRE(register_sources(*runtime, fabric));
  REQUIRE(runtime->stop().has_value());
}

PATHOBS_TEST(runtime, evidence_without_a_store_is_not_called_persisted) {
  const auto runtime = make_runtime();
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(publish(*runtime, fabric));
  const auto result = runtime->ingest_evidence(fabric.evidence.front());
  REQUIRE(result.has_value());
  CHECK(result.value().accepted);
  CHECK(!result.value().persisted);
}

PATHOBS_TEST(runtime, a_comparison_that_could_not_be_stored_did_not_happen) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("full.pob");
  // Two sources, the topology, the routes and one record of evidence.
  setup.limits.max_store_records = 5;
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  synthetic::LabOptions lab;
  lab.diverge = true;
  const synthetic::LabFabric fabric = fabric_of(lab);
  REQUIRE(publish(*runtime, fabric));
  REQUIRE(ingest(*runtime, fabric.evidence.front()));
  CHECK(!runtime->compare_all().has_value());
  CHECK_EQ(runtime->stats().history, 0u);
  CHECK_EQ(runtime->stats().findings, 0u);
}

PATHOBS_TEST(runtime, a_publication_that_could_not_be_stored_did_not_happen) {
  const Directory directory;
  RuntimeSetup setup;
  setup.store = directory.file("tight.pob");
  setup.limits.max_store_records = 2;
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  const synthetic::LabFabric fabric = fabric_of({});
  REQUIRE(register_sources(*runtime, fabric));
  CHECK(!runtime->publish_topology(fabric.topology).has_value());
  CHECK(!runtime->has_topology());
  CHECK(!runtime->authority_state().epoch.valid());
}

PATHOBS_TEST(runtime, an_evicted_finding_is_counted) {
  RuntimeSetup setup;
  setup.limits.max_findings = 1;
  const auto runtime = make_runtime(setup);
  REQUIRE(runtime != nullptr);
  static_cast<void>(find_divergence(*runtime));
  const synthetic::LabFabric second = next_plan();
  REQUIRE(publish(*runtime, second));
  REQUIRE(ingest(*runtime, second.evidence.front()));
  REQUIRE(runtime->compare_group(second.group).has_value());
  ObservedPathEvidence astray = second.evidence.front();
  astray.hops[1].device = synthetic::divergent_device_id();
  astray.path = {};
  REQUIRE(ingest(*runtime, renumbered(astray, 3)));
  REQUIRE(runtime->compare_group(second.group).has_value());
  CHECK_EQ(runtime->stats().metrics.findings_evicted, 1u);
}
