// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// The comparison engine, one case for each promise that was once broken.

#include "contract_support.hpp"

#include <algorithm>
#include <cstdint>

using namespace contract;

PATHOBS_TEST(engine, a_redelivered_record_is_one_record) {
  synthetic::LabOptions lab;
  lab.evidence_count = 2;
  Bench bench(lab);
  ObservedPathEvidence between = bench.evidence(1);
  between.received_at = after(base_time(), 2);
  ObservedPathEvidence again = bench.evidence(0);
  again.received_at = after(base_time(), 4);
  bench.context.now = after(base_time(), 5);
  const ComparisonResult result = bench.compare_group({bench.evidence(0), between, again});
  CHECK_EQ(result.evidence_considered, 2u);
  CHECK_EQ(result.duplicate_evidence, 1u);
}

PATHOBS_TEST(engine, a_redelivery_does_not_make_a_record_younger) {
  Bench bench;
  ObservedPathEvidence again = bench.evidence();
  again.received_at = after(base_time(), 35);
  bench.context.now = after(base_time(), 40);
  const ComparisonResult result = bench.compare_group({bench.evidence(), again});
  CHECK_EQ(result.freshness, Freshness::Stale);
  CHECK(!result.is_compliance());
}

PATHOBS_TEST(engine, records_without_an_identity_are_told_apart) {
  synthetic::LabOptions lab;
  lab.evidence_count = 2;
  Bench bench(lab);
  bench.evidence(0).id = EvidenceId{};
  bench.evidence(1).id = EvidenceId{};
  const ComparisonResult result = bench.compare_group({bench.evidence(0), bench.evidence(1)});
  CHECK_EQ(result.evidence_considered, 2u);
  CHECK_EQ(result.duplicate_evidence, 0u);
}

PATHOBS_TEST(engine, the_order_of_the_evidence_does_not_choose_the_subject) {
  synthetic::LabOptions lab;
  lab.multipath_members = 2;
  Bench bench(lab);
  split_groups(bench);
  const ObservedPathEvidence first = following(bench, 0, 1);
  const ObservedPathEvidence second = following(bench, 1, 2);
  const ComparisonResult forward = bench.compare({first, second});
  const ComparisonResult backward = bench.compare({second, first});
  CHECK_EQ(forward.id.str(), backward.id.str());
  CHECK_EQ(forward.group.value().value(), backward.group.value().value());
}

PATHOBS_TEST(engine, endpoints_that_fit_two_groups_name_neither) {
  synthetic::LabOptions lab;
  lab.multipath_members = 2;
  Bench bench(lab);
  split_groups(bench);
  ObservedPathEvidence evidence = following(bench, 1, 1);
  evidence.group = {};
  evidence.path = {};
  evidence.seal();
  const ComparisonResult result = bench.compare({evidence});
  CHECK_EQ(result.outcome, MatchOutcome::NoExpectedState);
}

PATHOBS_TEST(engine, evidence_about_another_group_is_no_divergence_of_this_one) {
  synthetic::LabOptions lab;
  lab.multipath_members = 2;
  Bench bench(lab);
  split_groups(bench);
  const ComparisonResult result = bench.compare_group({following(bench, 1, 1)});
  CHECK_EQ(result.outcome, MatchOutcome::Indeterminate);
  CHECK_EQ(result.evidence_considered, 0u);
  CHECK_EQ(result.evidence_rejected, 1u);
}

PATHOBS_TEST(engine, one_contradicting_record_is_divergence_beside_a_matching_one) {
  Bench bench;
  ObservedPathEvidence other = bench.evidence();
  other.path = {};
  other.hops[1].device = synthetic::divergent_device_id();
  other = renumbered(other, 2);
  const ComparisonResult result = bench.compare_group({bench.evidence(), other});
  CHECK_EQ(result.outcome, MatchOutcome::Divergent);
  CHECK_EQ(result.primary, DivergenceClass::DeviceMismatch);
  REQUIRE(result.differences.size() == 1u);
  CHECK_EQ(result.differences.front().index, 1u);
}

PATHOBS_TEST(engine, the_order_of_the_evidence_does_not_choose_the_reference_path) {
  synthetic::LabOptions lab;
  lab.multipath_members = 2;
  Bench bench(lab);
  ObservedPathEvidence first = following(bench, 0, 1);
  first.hops[1].device = synthetic::divergent_device_id();
  first.seal();
  ObservedPathEvidence second = following(bench, 1, 2);
  second.hops[1].device = synthetic::divergent_device_id();
  second.seal();
  const ComparisonResult forward = bench.compare_group({first, second});
  const ComparisonResult backward = bench.compare_group({second, first});
  CHECK_EQ(forward.id.str(), backward.id.str());
  CHECK_EQ(forward.differences.size(), backward.differences.size());
}

PATHOBS_TEST(engine, links_are_not_correlated_with_another_topology) {
  synthetic::LabOptions lab;
  lab.omit_links = true;
  Bench bench(lab);
  bench.fabric.topology.id = TopologyGenerationId::from_value(99);
  bench.bind();
  bench.policy.require_topology_for_match = false;
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK(result.has_class(DivergenceClass::LinkUnresolved));
  CHECK(!result.is_compliance());
}

PATHOBS_TEST(engine, evidence_that_names_no_generation_is_no_compliance) {
  Bench bench;
  bench.evidence().route_generation = {};
  bench.evidence().seal();
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK_EQ(result.outcome, MatchOutcome::Indeterminate);
  CHECK(result.has_class(DivergenceClass::EvidenceIncomplete));
}

PATHOBS_TEST(engine, a_synthetic_source_does_not_produce_real_evidence) {
  Bench bench;
  SourceRegistry registry;
  REQUIRE(registry.register_source(bench.fabric.sources[1]).has_value());
  bench.context.sources = &registry;
  bench.evidence().surface = ProofSurface::Real;
  bench.evidence().seal();
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK_EQ(result.evidence_considered, 0u);
  CHECK(result.surface != ProofSurface::Real);
  CHECK(!result.is_compliance());
}

PATHOBS_TEST(engine, a_source_that_does_not_observe_supports_nothing) {
  Bench bench;
  SourceRegistry registry;
  REQUIRE(registry.register_source(bench.fabric.sources[0]).has_value());
  bench.context.sources = &registry;
  bench.evidence().source = bench.fabric.sources[0].id;
  bench.evidence().seal();
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK_EQ(result.evidence_considered, 0u);
  CHECK_EQ(result.primary, DivergenceClass::AuthorityInsufficient);
}

PATHOBS_TEST(engine, a_hop_behind_the_end_of_the_plan_is_unexpected) {
  Bench bench;
  ObservedHop extra;
  extra.index = 4;
  extra.device = DeviceId::from_value(77);
  bench.evidence().hops.push_back(extra);
  bench.evidence().seal();
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK_EQ(result.outcome, MatchOutcome::Divergent);
  CHECK_EQ(result.primary, DivergenceClass::HopUnexpected);
  REQUIRE(result.differences.size() == 1u);
  CHECK_EQ(result.differences.front().index, 4u);
}

PATHOBS_TEST(engine, a_trace_with_a_gap_is_incomplete_and_not_divergent) {
  Bench bench;
  bench.evidence().hops.erase(bench.evidence().hops.begin() + 1);
  bench.evidence().seal();
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK_EQ(result.outcome, MatchOutcome::Indeterminate);
  CHECK_EQ(result.completeness, EvidenceCompleteness::Partial);
  CHECK(!result.has_class(DivergenceClass::DeviceMismatch));
}

PATHOBS_TEST(engine, a_trace_with_a_gap_does_not_conflict_with_the_whole_one) {
  Bench bench;
  ObservedPathEvidence gapped = bench.evidence();
  gapped.hops.erase(gapped.hops.begin() + 1);
  gapped = renumbered(gapped, 2);
  const ComparisonResult result = bench.compare_group({bench.evidence(), gapped});
  CHECK(result.consistency != ObservationConsistency::Conflicting);
  CHECK(!result.has_class(DivergenceClass::EvidenceConflicting));
}

PATHOBS_TEST(engine, a_truncated_trace_has_no_missing_hops) {
  synthetic::LabOptions lab;
  lab.partial = true;
  lab.diverge = true;
  Bench bench(lab);
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK_EQ(result.outcome, MatchOutcome::Divergent);
  CHECK_EQ(result.primary, DivergenceClass::DeviceMismatch);
  CHECK(!result.has_class(DivergenceClass::HopMissing));
}

PATHOBS_TEST(engine, a_whole_path_is_not_the_beginning_of_a_longer_one) {
  Bench bench;
  RouteGeneration& routes = bench.fabric.routes;
  ExpectedPath whole = routes.paths.front();
  whole.id = PathId::from_value(101);
  ExpectedHop further = whole.hops.back();
  further.id = HopId::from_value(5000);
  further.index = 4;
  further.device = DeviceId::from_value(77);
  routes.paths.front().hops.push_back(further);
  routes.paths.push_back(whole);
  routes.groups.front().members.push_back(whole.id);
  bench.bind();
  bench.evidence().path = {};
  bench.evidence().seal();
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK_EQ(result.outcome, MatchOutcome::Match);
  CHECK_EQ(result.matched_path.value().value(), 101u);
  CHECK(!result.multipath_ambiguous);
}

PATHOBS_TEST(engine, a_record_follows_the_member_it_claims_when_its_trace_allows_that) {
  synthetic::LabOptions lab;
  lab.multipath_members = 2;
  lab.hop_count = 2;
  Bench bench(lab);
  ObservedPathEvidence evidence = following(bench, 1, 1);
  for (auto& hop : evidence.hops) {
    hop.ingress = PortId{};
    hop.egress = PortId{};
    hop.link = LinkId{};
    hop.link_provenance = HopLinkProvenance::Absent;
  }
  evidence.seal();
  const ComparisonResult result = bench.compare_group({evidence});
  REQUIRE(result.matched_path.present());
  CHECK_EQ(result.matched_path.value().value(), 101u);
}

PATHOBS_TEST(engine, every_record_has_to_show_its_links) {
  Bench bench;
  ObservedPathEvidence blind = bench.evidence();
  for (auto& hop : blind.hops) {
    hop.egress = PortId{};
    hop.link = LinkId{};
    hop.link_provenance = HopLinkProvenance::Absent;
  }
  blind.seal();
  const ComparisonResult result = bench.compare_group({renumbered(bench.evidence(), 9), blind});
  CHECK(result.has_class(DivergenceClass::LinkUnresolved));
  CHECK_EQ(result.outcome, MatchOutcome::Indeterminate);
}

PATHOBS_TEST(engine, a_path_the_plan_does_not_have_is_no_compliance) {
  Bench bench;
  bench.evidence().path = MaybeId<PathId>(PathId::from_value(9999));
  bench.evidence().seal();
  const ComparisonResult result = bench.compare_group({bench.evidence()});
  CHECK_EQ(result.outcome, MatchOutcome::Divergent);
  CHECK_EQ(result.primary, DivergenceClass::PathUnknownToPlan);
}

PATHOBS_TEST(engine, a_named_path_outside_the_named_group_has_no_expected_state) {
  Bench bench;
  const ComparisonResult result =
      bench.compare({bench.evidence()}, MaybeId<PathGroupId>(bench.fabric.group),
                    MaybeId<PathId>(PathId::from_value(9999)));
  CHECK_EQ(result.outcome, MatchOutcome::NoExpectedState);
}

PATHOBS_TEST(engine, a_match_over_several_members_reports_no_problem) {
  synthetic::LabOptions lab;
  lab.multipath_members = 2;
  Bench bench(lab);
  const ComparisonResult result =
      bench.compare_group({following(bench, 0, 1), following(bench, 1, 2)});
  CHECK_EQ(result.outcome, MatchOutcome::Match);
  CHECK(result.multipath_ambiguous);
  CHECK_EQ(result.consistency, ObservationConsistency::Ambiguous);
  CHECK_EQ(result.primary, DivergenceClass::None);
}

PATHOBS_TEST(engine, the_oldest_receipt_there_can_be_is_expired) {
  Bench bench;
  bench.evidence().observed_at = TimePoint::from_unix_nanos(INT64_MIN + 1);
  bench.evidence().received_at = bench.evidence().observed_at;
  CHECK_EQ(assess_evidence(bench.evidence(), base_time(), FreshnessPolicy{}).state,
           Freshness::Expired);
}

PATHOBS_TEST(engine, a_year_the_clock_cannot_hold_is_refused) {
  CHECK(!TimePoint::parse_rfc3339("9999-12-31T23:59:59Z").has_value());
  CHECK(!TimePoint::parse_rfc3339("1500-01-01T00:00:00Z").has_value());
  CHECK(TimePoint::parse_rfc3339("2261-12-31T23:59:59Z").has_value());
}

PATHOBS_TEST(engine, the_history_window_has_a_ceiling) {
  Limits limits;
  limits.history_window_nanos = Limits::hard_ceiling().history_window_nanos + 1;
  CHECK(!limits.validate().has_value());
}
