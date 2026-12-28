// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// What the contract cases share: a laboratory plan the engine can be asked
// about, a runtime that has that plan, and a directory of their own.

#ifndef PATHOBS_CONTRACT_SUPPORT_HPP
#define PATHOBS_CONTRACT_SUPPORT_HPP

#include "pathobs/compare.hpp"
#include "pathobs/runtime.hpp"
#include "pathobs/synthetic.hpp"
#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace contract {

using namespace pathobs;

inline TimePoint base_time() { return TimePoint::from_unix_nanos(1767225600000000000LL); }

inline TimePoint after(TimePoint start, std::int64_t seconds) {
  return TimePoint::from_unix_nanos(start.unix_nanos() + seconds * 1000000000LL);
}

inline synthetic::LabFabric fabric_of(const synthetic::LabOptions& options) {
  Result<synthetic::LabFabric> built = synthetic::build_lab_fabric(options, default_limits());
  if (!built.has_value()) {
    FAIL_WITH(describe(built.error()));
    return {};
  }
  return std::move(built).value();
}

/// A plan and everything the engine needs to judge evidence against it.
struct Bench {
  explicit Bench(const synthetic::LabOptions& options = {}) : fabric(fabric_of(options)) { bind(); }
  Bench(const Bench&) = delete;
  Bench& operator=(const Bench&) = delete;

  /// Call again after changing the plan or the topology.
  void bind() {
    CHECK(fabric.topology.finalize(default_limits()).has_value());
    CHECK(fabric.routes.finalize(default_limits()).has_value());
    Result<TopologyIndex> built = TopologyIndex::build(fabric.topology, default_limits());
    CHECK(built.has_value());
    index = std::move(built).value();
    context.routes = &fabric.routes;
    context.topology = &fabric.topology;
    context.topology_index = &index;
    context.authority.epoch = fabric.routes.epoch;
    context.authority.incarnation = fabric.routes.incarnation;
    context.authority.route_revision = fabric.routes.revision;
    context.authority.topology_revision = fabric.topology.revision;
    context.now = fabric.routes.received;
  }

  ObservedPathEvidence& evidence(std::size_t position = 0) { return fabric.evidence[position]; }

  ComparisonResult compare(std::vector<ObservedPathEvidence> records,
                           MaybeId<PathGroupId> group = {}, MaybeId<PathId> path = {}) {
    ComparisonRequest request;
    request.generation = fabric.routes.id;
    request.group = group;
    request.path = path;
    request.evidence = std::move(records);
    const ComparisonEngine engine(default_limits(), policy);
    Result<ComparisonResult> compared = engine.compare(request, context);
    if (!compared.has_value()) {
      FAIL_WITH(describe(compared.error()));
      return {};
    }
    return std::move(compared).value();
  }

  ComparisonResult compare_group(std::vector<ObservedPathEvidence> records) {
    return compare(std::move(records), MaybeId<PathGroupId>(fabric.group));
  }

  synthetic::LabFabric fabric;
  TopologyIndex index;
  ComparisonContext context;
  ComparisonPolicy policy;
};

/// The trace a member of the plan would leave behind.
inline std::vector<ObservedHop> trace_of(const ExpectedPath& path) {
  std::vector<ObservedHop> hops;
  for (const auto& expected : path.hops) {
    ObservedHop hop;
    hop.index = expected.index;
    hop.device = expected.device;
    hop.ingress = expected.ingress;
    hop.egress = expected.egress;
    if (expected.has_egress_link) {
      hop.link = expected.egress_link;
      hop.link_provenance = HopLinkProvenance::Observed;
    }
    hops.push_back(hop);
  }
  return hops;
}

/// The same record under another sequence.
inline ObservedPathEvidence renumbered(ObservedPathEvidence evidence, std::uint64_t sequence) {
  evidence.sequence = SourceSequence::from_value(sequence);
  evidence.seal();
  return evidence;
}

/// Two members become two groups between the same two devices.
inline void split_groups(Bench& bench) {
  RouteGeneration& routes = bench.fabric.routes;
  PathGroup second = routes.groups.front();
  second.id = PathGroupId::from_value(2);
  second.members = {routes.paths[1].id};
  routes.groups.front().members = {routes.paths[0].id};
  routes.paths[1].group = second.id;
  routes.groups.push_back(second);
  bench.bind();
}

/// Evidence that follows one path of the plan and names it and its group.
inline ObservedPathEvidence following(const Bench& bench, std::size_t path,
                                      std::uint64_t sequence) {
  ObservedPathEvidence evidence = bench.fabric.evidence.front();
  const ExpectedPath& expected = bench.fabric.routes.paths[path];
  evidence.path = MaybeId<PathId>(expected.id);
  evidence.group = MaybeId<PathGroupId>(expected.group);
  evidence.hops = trace_of(expected);
  return renumbered(std::move(evidence), sequence);
}

/// A directory of this case, gone when the case is.
class Directory {
 public:
  Directory() {
    static std::atomic<unsigned> count{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("pathobs-contract-" + std::to_string(now) + "-" + std::to_string(++count));
    std::filesystem::create_directories(path_);
  }
  ~Directory() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  Directory(const Directory&) = delete;
  Directory& operator=(const Directory&) = delete;

  std::filesystem::path file(const char* name) const { return path_ / name; }

 private:
  std::filesystem::path path_;
};

struct RuntimeSetup {
  std::filesystem::path store{};
  TimePoint now{base_time()};
  Limits limits{};
  bool start{true};
};

inline std::unique_ptr<ObservatoryRuntime> make_runtime(const RuntimeSetup& setup = {}) {
  RuntimeConfig config;
  config.limits = setup.limits;
  config.worker_threads = 1;
  config.persist = !setup.store.empty();
  config.store_path = setup.store;
  Result<std::unique_ptr<ObservatoryRuntime>> created =
      ObservatoryRuntime::create(config, std::make_unique<ManualClock>(setup.now));
  if (!created.has_value()) {
    FAIL_WITH(describe(created.error()));
    return nullptr;
  }
  std::unique_ptr<ObservatoryRuntime> runtime = std::move(created).value();
  if (setup.start) {
    const Status started = runtime->start();
    if (!started.has_value()) {
      FAIL_WITH(describe(started.error()));
      return nullptr;
    }
  }
  return runtime;
}

inline bool register_sources(ObservatoryRuntime& runtime, const synthetic::LabFabric& fabric) {
  for (const auto& descriptor : fabric.sources) {
    if (!runtime.register_source(descriptor).has_value()) {
      return false;
    }
  }
  return true;
}

inline bool publish(ObservatoryRuntime& runtime, const synthetic::LabFabric& fabric) {
  return register_sources(runtime, fabric) &&
         runtime.publish_topology(fabric.topology).has_value() &&
         runtime.publish_routes(fabric.routes).has_value();
}

inline bool ingest(ObservatoryRuntime& runtime, const ObservedPathEvidence& evidence) {
  const Result<IngestResult> result = runtime.ingest_evidence(evidence);
  return result.has_value() && result.value().accepted;
}

} // namespace contract

#endif // PATHOBS_CONTRACT_SUPPORT_HPP
