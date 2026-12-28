// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// Documents and stored records, one case for each promise that was once broken.

#include "contract_support.hpp"

#include "pathobs/codec.hpp"
#include "pathobs/documents.hpp"

#include <span>

using namespace contract;

namespace {

/// The document with one text replaced, which has to be in there.
std::string with(std::string document, const std::string& from, const std::string& to) {
  const std::size_t position = document.find(from);
  if (position == std::string::npos) {
    FAIL_WITH("the document does not contain " + from);
    return document;
  }
  return document.replace(position, from.size(), to);
}

std::span<const std::byte> bytes_of(const std::string& text) {
  return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

} // namespace

PATHOBS_TEST(documents, a_hop_position_above_32_bits_is_refused) {
  const synthetic::LabFabric fabric = fabric_of({});
  const std::string document = documents::to_json(fabric.evidence.front(), false);
  CHECK(documents::parse_evidence(document, default_limits()).has_value());
  CHECK(!documents::parse_evidence(with(document, "\"index\":0,", "\"index\":4294967296,"),
                                   default_limits())
             .has_value());
}

PATHOBS_TEST(documents, a_plan_position_above_32_bits_is_refused) {
  const synthetic::LabFabric fabric = fabric_of({});
  CHECK(!documents::parse_route_generation(
             with(documents::to_json(fabric.routes, false), "\"index\":0,",
                  "\"index\":4294967296,"),
             default_limits())
             .has_value());
  CHECK(!documents::parse_topology_generation(
             with(documents::to_json(fabric.topology, false), "\"index\":1}",
                  "\"index\":4294967297}"),
             default_limits())
             .has_value());
}

PATHOBS_TEST(documents, evidence_without_an_observation_time_round_trips) {
  synthetic::LabFabric fabric = fabric_of({});
  ObservedPathEvidence& evidence = fabric.evidence.front();
  evidence.observed_at = TimePoint::unset();
  evidence.seal();
  const auto parsed =
      documents::parse_evidence(documents::to_json(evidence, false), default_limits());
  REQUIRE(parsed.has_value());
  CHECK_EQ(parsed.value().id.str(), evidence.id.str());
  CHECK(!parsed.value().observed_at.is_set());
}

PATHOBS_TEST(documents, evidence_without_a_receive_time_round_trips) {
  synthetic::LabFabric fabric = fabric_of({});
  ObservedPathEvidence& evidence = fabric.evidence.front();
  evidence.received_at = TimePoint::unset();
  const auto parsed =
      documents::parse_evidence(documents::to_json(evidence, false), default_limits());
  REQUIRE(parsed.has_value());
  CHECK(!parsed.value().received_at.is_set());
}

PATHOBS_TEST(documents, a_stored_comparison_holds_known_classes_only) {
  ComparisonResult result;
  result.generation = RouteGenerationId::from_value(7);
  result.evaluated_at = base_time();
  result.primary = static_cast<DivergenceClass>(200);
  result.seal();
  CHECK(!codec::decode_exact<ComparisonResult>(bytes_of(codec::encode(result)), default_limits())
             .has_value());
  result.primary = DivergenceClass::None;
  result.freshness = static_cast<Freshness>(200);
  result.seal();
  CHECK(!codec::decode_exact<ComparisonResult>(bytes_of(codec::encode(result)), default_limits())
             .has_value());
}

PATHOBS_TEST(documents, a_stored_finding_holds_a_known_class_only) {
  Finding finding;
  finding.generation = RouteGenerationId::from_value(7);
  finding.cls = static_cast<DivergenceClass>(200);
  finding.seal();
  CHECK(!codec::decode_exact<Finding>(bytes_of(codec::encode(finding)), default_limits())
             .has_value());
}
