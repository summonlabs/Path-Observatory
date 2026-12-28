// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.

#include "pathobs/runtime.hpp"

#include "pathobs/codec.hpp"

#include <algorithm>
#include <iterator>
#include <set>
#include <thread>

namespace pathobs {
namespace {

constexpr std::size_t kMaxPendingBatches = 256;

} // namespace

const char* to_string(RuntimeState state) noexcept {
  switch (state) {
    case RuntimeState::Created:
      return "created";
    case RuntimeState::Running:
      return "running";
    case RuntimeState::Stopping:
      return "stopping";
    case RuntimeState::Stopped:
      return "stopped";
    case RuntimeState::Failed:
      return "failed";
  }
  return "created";
}

ObservatoryRuntime::ObservatoryRuntime(RuntimeConfig config, std::unique_ptr<Clock> clock)
    : config_(std::move(config)),
      clock_(std::move(clock)),
      history_(config_.limits),
      findings_(config_.limits) {}

ObservatoryRuntime::~ObservatoryRuntime() {
  if (pool_) {
    pool_->shutdown();
  }
}

Result<std::unique_ptr<ObservatoryRuntime>> ObservatoryRuntime::create(RuntimeConfig config,
                                                                       std::unique_ptr<Clock> clock) {
  const Status limits_valid = config.limits.validate();
  if (!limits_valid.has_value()) {
    return limits_valid.error();
  }
  const Status policy_valid = config.comparison.validate();
  if (!policy_valid.has_value()) {
    return policy_valid.error();
  }
  if (clock == nullptr) {
    return Error{ErrorCode::InvalidArgument, "the runtime requires a clock"};
  }
  if (config.persist && config.store_path.empty()) {
    return Error{ErrorCode::InvalidArgument, "persistence was requested without a store path"};
  }
  auto runtime =
      std::unique_ptr<ObservatoryRuntime>(new ObservatoryRuntime(std::move(config), std::move(clock)));
  return runtime;
}

Status ObservatoryRuntime::start() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (state_ == RuntimeState::Running) {
    return Error{ErrorCode::InvalidState, "runtime is already running"};
  }
  if (state_ == RuntimeState::Stopping) {
    return Error{ErrorCode::InvalidState, "runtime is stopping"};
  }

  const std::uint32_t threads =
      config_.worker_threads == 0 ? config_.limits.worker_threads : config_.worker_threads;
  if (threads == 0 || threads > config_.limits.max_worker_threads) {
    return Error{ErrorCode::OutOfRange, "worker thread count is outside the configured bounds"};
  }
  pool_ = std::make_unique<WorkerPool>(threads, config_.limits.max_queue_depth);
  const Status started = pool_->start();
  if (!started.has_value()) {
    state_ = RuntimeState::Failed;
    return started.error();
  }

  if (config_.persist) {
    // A store file has one owner, and after a stop that is still this runtime.
    store_.reset();
    const Status opened = open_store();
    if (!opened.has_value()) {
      state_ = RuntimeState::Failed;
      return opened.error();
    }
    if (config_.load_evidence_on_start) {
      // Everything below comes back from the store, once.
      evidence_.clear();
      unplaced_.clear();
      ledger_.clear();
      history_.clear();
      findings_.clear();
      const Status restored = restore_from_store();
      if (!restored.has_value()) {
        state_ = RuntimeState::Failed;
        return restored.error();
      }
    }
  }

  // Every epoch, incarnation and revision starts empty: nothing published by a
  // previous process is assumed to still be current.
  epoch_ = EpochId{};
  incarnation_ = IncarnationId{};
  route_revision_ = RevisionId{};
  topology_revision_ = RevisionId{};
  topology_.reset();
  topology_index_.reset();
  routes_.reset();

  state_ = RuntimeState::Running;
  return ok();
}

Status ObservatoryRuntime::stop() {
  RuntimeState previous = RuntimeState::Created;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == RuntimeState::Stopped) {
      return ok();
    }
    previous = state_;
    state_ = RuntimeState::Stopping;
  }
  if (pool_) {
    pool_->shutdown();
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (store_.has_value()) {
    if (config_.mark_store_clean_on_stop) {
      const Status marked = store_->mark_clean(now());
      if (!marked.has_value()) {
        state_ = RuntimeState::Failed;
        return marked.error();
      }
    }
  }
  static_cast<void>(previous);
  state_ = RuntimeState::Stopped;
  return ok();
}

RuntimeState ObservatoryRuntime::state() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_;
}

TimePoint ObservatoryRuntime::now() const { return clock_ == nullptr ? TimePoint{} : clock_->now(); }

Status ObservatoryRuntime::open_store() {
  StoreOptions options;
  options.limits = config_.limits;
  Result<PersistentStore> opened = PersistentStore::open(config_.store_path, options, now());
  if (!opened.has_value()) {
    return opened.error();
  }
  store_.emplace(std::move(opened).value());
  metrics_.add_store_records_recovered(store_->recovery().valid_records);
  if (store_->recovery().corrupt_tail_truncated) {
    metrics_.add_store_corrupt_tail_truncation();
  }
  return ok();
}

Status ObservatoryRuntime::restore_from_store() {
  if (!store_.has_value()) {
    return Error{ErrorCode::InvalidState, "no store is open"};
  }
  PATHOBS_TRY(records, store_->read_all());
  // Expected state is deliberately NOT restored. Only observation records, the
  // comparison history and findings come back.
  //
  // A record that cannot be decoded is a hard failure, and the report says
  // exactly which record it was: a store that silently drops an unreadable
  // record would lose evidence without saying so.
  const auto decode_failure = [](const StoredRecord& record, const Error& error) {
    return Error{error.code, "stored record could not be decoded",
                 std::string(to_string(record.type)) + " #" + std::to_string(record.sequence) +
                     ": " + error.message};
  };
  std::set<EvidenceId> restored_evidence;
  std::map<SourceId, SourceDescriptor> restored_sources;
  for (const auto& record : records) {
    switch (record.type) {
      case RecordType::Evidence: {
        Result<ObservedPathEvidence> evidence = codec::decode_exact<ObservedPathEvidence>(
            std::span<const std::byte>(record.payload.data(), record.payload.size()),
            config_.limits);
        if (!evidence.has_value()) {
          return decode_failure(record, evidence.error());
        }
        if (restored_evidence.insert(evidence.value().id).second) {
          restore_evidence(std::move(evidence).value());
        }
        break;
      }
      case RecordType::Comparison: {
        Result<ComparisonResult> comparison = codec::decode_exact<ComparisonResult>(
            std::span<const std::byte>(record.payload.data(), record.payload.size()),
            config_.limits);
        if (!comparison.has_value()) {
          return decode_failure(record, comparison.error());
        }
        const Status appended = history_.append(comparison.value());
        if (!appended.has_value()) {
          return appended.error();
        }
        break;
      }
      case RecordType::Finding: {
        Result<Finding> finding = codec::decode_exact<Finding>(
            std::span<const std::byte>(record.payload.data(), record.payload.size()),
            config_.limits);
        if (!finding.has_value()) {
          return decode_failure(record, finding.error());
        }
        const Status restored = findings_.restore(finding.value());
        if (!restored.has_value()) {
          return restored.error();
        }
        break;
      }
      case RecordType::Source: {
        Result<SourceDescriptor> descriptor = codec::decode_exact<SourceDescriptor>(
            std::span<const std::byte>(record.payload.data(), record.payload.size()),
            config_.limits);
        if (!descriptor.has_value()) {
          return decode_failure(record, descriptor.error());
        }
        // The last registration is the one that was in force.
        const SourceId id = descriptor.value().id;
        restored_sources.insert_or_assign(id, std::move(descriptor).value());
        break;
      }
      case RecordType::TopologyGeneration:
      case RecordType::RouteGeneration:
      case RecordType::Marker:
        // Expected state is never resurrected from disk.
        break;
    }
  }
  for (auto& entry : restored_sources) {
    if (sources_.contains(entry.first)) {
      continue;
    }
    const Status registered = sources_.register_source(std::move(entry.second));
    if (!registered.has_value()) {
      return registered.error();
    }
  }
  return ok();
}

void ObservatoryRuntime::restore_evidence(ObservedPathEvidence evidence) {
  // The sequence ledger comes back with the evidence. Without it a replay would
  // be accepted again and a gap would be forgotten.
  static_cast<void>(ledger_.observe(evidence.source, evidence.incarnation, evidence.sequence));

  const Result<SubjectKey> key = resolve_subject(evidence);
  auto& bucket = key.has_value() ? evidence_[key.value()] : unplaced_;
  // Without a plan the evidence of several groups can share one bucket. What
  // does not fit waits for the plan.
  (bucket.size() < config_.limits.max_evidence_per_comparison ? bucket : unplaced_)
      .push_back(std::move(evidence));
}

/// What is accepted has to be stored. A runtime that was told to persist and
/// has no store open yet cannot promise that.
Status ObservatoryRuntime::require_store() const {
  if (config_.persist && !store_.has_value()) {
    return Error{ErrorCode::InvalidState, "the store is not open: the runtime is not running"};
  }
  return ok();
}

Status ObservatoryRuntime::persist(RecordType type, const std::string& payload) {
  if (!store_.has_value()) {
    return ok();
  }
  const Status appended = store_->append(
      type,
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(payload.data()), payload.size()));
  if (!appended.has_value()) {
    return appended.error();
  }
  metrics_.add_store_append();
  return ok();
}

Status ObservatoryRuntime::persist_evidence(const ObservedPathEvidence& evidence) {
  return persist(RecordType::Evidence, codec::encode(evidence));
}

Status ObservatoryRuntime::persist_comparison(const ComparisonResult& result) {
  return persist(RecordType::Comparison, codec::encode(result));
}

Status ObservatoryRuntime::register_source(SourceDescriptor descriptor) {
  std::lock_guard<std::mutex> lock(mutex_);
  const Status storable = require_store();
  if (!storable.has_value()) {
    return storable;
  }
  // Only a registration that will be accepted, and says something new, goes
  // into the store: whatever is in there has to register again at a restart.
  const Status valid = descriptor.validate();
  if (!valid.has_value()) {
    return valid.error();
  }
  if (!sources_.contains(descriptor.id)) {
    const Status persisted = persist(RecordType::Source, codec::encode(descriptor));
    if (!persisted.has_value()) {
      return persisted;
    }
  }
  return sources_.register_source(std::move(descriptor));
}

Result<SourceDescriptor> ObservatoryRuntime::source(SourceId id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sources_.find(id);
}

std::vector<SourceDescriptor> ObservatoryRuntime::sources() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sources_.all();
}

Status ObservatoryRuntime::publish_topology(TopologyGeneration generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  const Status finalized = generation.finalize(config_.limits);
  if (!finalized.has_value()) {
    return finalized.error();
  }
  const Status storable = require_store();
  if (!storable.has_value()) {
    return storable;
  }
  const Result<SourceDescriptor> publisher = sources_.find(generation.source);
  if (!publisher.has_value()) {
    return Error{ErrorCode::UnknownIdentity,
                 "topology generation names a source that is not registered",
                 generation.source.str()};
  }
  if (!publisher.value().capabilities.topology) {
    return Error{ErrorCode::InvalidArgument,
                 "topology generation names a source that is not registered to publish topology",
                 generation.source.str()};
  }
  if (epoch_.valid() && generation.epoch < epoch_) {
    return Error{ErrorCode::FencedEvidence,
                 "topology generation belongs to a superseded epoch", generation.epoch.str()};
  }
  // A revision is only comparable inside the epoch and incarnation that
  // produced it: a new epoch restarts the revision space, so an older epoch's
  // numbering must not fence a newer epoch's first publication.
  if (topology_.has_value() && topology_->epoch == generation.epoch &&
      topology_->incarnation == generation.incarnation &&
      generation.revision < topology_->revision) {
    return Error{ErrorCode::FencedEvidence, "topology generation is an older revision",
                 generation.revision.str()};
  }
  if (topology_.has_value() && topology_->id == generation.id &&
      topology_->epoch == generation.epoch && topology_->incarnation == generation.incarnation &&
      topology_->revision == generation.revision) {
    if (topology_->digest != generation.digest) {
      return Error{ErrorCode::DuplicateIdentity,
                   "a different topology generation was published with this identity and revision",
                   generation.id.str()};
    }
    // Idempotent republication of the same generation.
    return ok();
  }

  // Stored first: a publication that is reported as failed changes nothing.
  const Status persisted = persist(RecordType::TopologyGeneration, codec::encode(generation));
  if (!persisted.has_value()) {
    return persisted;
  }
  epoch_ = generation.epoch;
  incarnation_ = generation.incarnation;
  topology_revision_ = generation.revision;
  topology_ = std::move(generation);
  // The index points into the generation it was built from.
  PATHOBS_TRY(index, TopologyIndex::build(*topology_, config_.limits));
  topology_index_ = std::move(index);
  return ok();
}

Status ObservatoryRuntime::publish_routes(RouteGeneration generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  const Status finalized = generation.finalize(config_.limits);
  if (!finalized.has_value()) {
    return finalized.error();
  }
  const Status storable = require_store();
  if (!storable.has_value()) {
    return storable;
  }
  const Result<SourceDescriptor> publisher = sources_.find(generation.source);
  if (!publisher.has_value()) {
    return Error{ErrorCode::UnknownIdentity,
                 "route generation names a source that is not registered", generation.source.str()};
  }
  if (!publisher.value().capabilities.expected_state) {
    return Error{ErrorCode::InvalidArgument,
                 "route generation names a source that is not registered to publish expected state",
                 generation.source.str()};
  }
  if (!topology_.has_value()) {
    return Error{ErrorCode::InvalidState,
                 "route generation references topology generation " + generation.topology.str() +
                     " which has not been published"};
  }
  if (generation.topology != topology_->id) {
    return Error{ErrorCode::UnknownGeneration,
                 "route generation references a topology generation that is not current",
                 generation.topology.str()};
  }
  if (epoch_.valid() && generation.epoch < epoch_) {
    return Error{ErrorCode::FencedEvidence,
                 "route generation belongs to a superseded epoch", generation.epoch.str()};
  }
  if (routes_.has_value() && routes_->epoch == generation.epoch &&
      routes_->incarnation == generation.incarnation &&
      generation.revision < routes_->revision) {
    return Error{ErrorCode::FencedEvidence, "route generation is an older revision",
                 generation.revision.str()};
  }
  if (routes_.has_value() && routes_->id == generation.id &&
      routes_->epoch == generation.epoch && routes_->incarnation == generation.incarnation &&
      routes_->revision == generation.revision) {
    if (routes_->digest != generation.digest) {
      return Error{ErrorCode::DuplicateIdentity,
                   "a different route generation was published with this identity and revision",
                   generation.id.str()};
    }
    return ok();
  }

  const Status persisted = persist(RecordType::RouteGeneration, codec::encode(generation));
  if (!persisted.has_value()) {
    return persisted;
  }
  epoch_ = generation.epoch;
  incarnation_ = generation.incarnation;
  route_revision_ = generation.revision;
  routes_ = std::move(generation);
  place_evidence();
  return ok();
}

bool ObservatoryRuntime::has_topology() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return topology_.has_value();
}

bool ObservatoryRuntime::has_routes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return routes_.has_value();
}

AuthorityState ObservatoryRuntime::authority_state() const {
  std::lock_guard<std::mutex> lock(mutex_);
  AuthorityState state;
  state.epoch = epoch_;
  state.incarnation = incarnation_;
  state.route_revision = route_revision_;
  state.topology_revision = topology_revision_;
  if (routes_.has_value()) {
    state.route_source = routes_->source;
  }
  if (topology_.has_value()) {
    state.topology_source = topology_->source;
  }
  return state;
}

Result<TopologyGeneration> ObservatoryRuntime::topology() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!topology_.has_value()) {
    return Error{ErrorCode::UnknownGeneration, "no topology generation is current"};
  }
  return *topology_;
}

Result<RouteGeneration> ObservatoryRuntime::routes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!routes_.has_value()) {
    return Error{ErrorCode::UnknownGeneration, "no route generation is current"};
  }
  return *routes_;
}

Result<SubjectKey> ObservatoryRuntime::resolve_subject(const ObservedPathEvidence& evidence) const {
  SubjectKey key;
  if (evidence.route_generation.present()) {
    key.generation = evidence.route_generation.value();
  } else if (routes_.has_value()) {
    key.generation = routes_->id;
  } else {
    return Error{ErrorCode::UnknownGeneration,
                 "evidence names no route generation and no generation is current"};
  }

  if (evidence.group.present()) {
    key.group = evidence.group;
    return key;
  }
  if (!routes_.has_value() || routes_->id != key.generation) {
    return key;
  }
  if (evidence.path.present()) {
    const ExpectedPath* path = routes_->find_path(evidence.path.value());
    if (path != nullptr) {
      key.group = MaybeId<PathGroupId>(path->group);
      return key;
    }
  }
  if (evidence.origin.present() && evidence.destination.present()) {
    bool ambiguous = false;
    const PathGroup* group =
        routes_->find_group_by_endpoints(evidence.origin.value(), evidence.destination.value(),
                                         &ambiguous);
    if (group != nullptr && !ambiguous) {
      key.group = MaybeId<PathGroupId>(group->id);
    }
  }
  return key;
}

/// Put every record under the subject the current plan gives it. Evidence can
/// arrive, or be restored, before the plan that says which group it belongs to.
void ObservatoryRuntime::place_evidence() {
  std::vector<ObservedPathEvidence> moving = std::move(unplaced_);
  unplaced_.clear();
  for (auto entry = evidence_.begin(); entry != evidence_.end();) {
    if (entry->first.generation != routes_->id) {
      ++entry;
      continue;
    }
    std::vector<ObservedPathEvidence> staying;
    for (auto& item : entry->second) {
      const Result<SubjectKey> key = resolve_subject(item);
      const bool stays = !key.has_value() || key.value() == entry->first;
      (stays ? staying : moving).push_back(std::move(item));
    }
    entry->second = std::move(staying);
    entry = entry->second.empty() ? evidence_.erase(entry) : std::next(entry);
  }
  for (auto& item : moving) {
    const Result<SubjectKey> key = resolve_subject(item);
    if (!key.has_value()) {
      unplaced_.push_back(std::move(item));
      continue;
    }
    auto& bucket = evidence_[key.value()];
    // Beyond the bound of one comparison a record waits, it is not dropped.
    (bucket.size() < config_.limits.max_evidence_per_comparison ? bucket : unplaced_)
        .push_back(std::move(item));
  }
}

Result<IngestResult> ObservatoryRuntime::ingest_evidence(ObservedPathEvidence evidence) {
  std::lock_guard<std::mutex> lock(mutex_);
  IngestResult result;
  const Status storable = require_store();
  if (!storable.has_value()) {
    return storable.error();
  }

  const Status shape = evidence.validate(config_.limits);
  if (!shape.has_value()) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    result.reason = DivergenceClass::EvidenceUnknown;
    result.detail = shape.error().message;
    return result;
  }

  const Result<SourceDescriptor> descriptor = sources_.find(evidence.source);
  if (!descriptor.has_value()) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    metrics_.add_evidence_unregistered_source(1);
    result.reason = DivergenceClass::AuthorityInsufficient;
    result.detail = "evidence was produced by an unregistered source";
    return result;
  }
  if (evidence.authority > descriptor.value().authority) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    result.reason = DivergenceClass::AuthorityInsufficient;
    result.detail = "evidence claims more authority than its source is registered with";
    return result;
  }
  if (!descriptor.value().capabilities.observed_evidence) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    result.reason = DivergenceClass::AuthorityInsufficient;
    result.detail = "evidence was produced by a source that is not registered to observe";
    return result;
  }
  if (descriptor.value().surface != evidence.surface) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    result.reason = DivergenceClass::EvidenceUnknown;
    result.detail = "evidence proof surface does not match the registered source";
    return result;
  }

  // Only looked up here. The sequence is used up when the record has been taken:
  // a record that is refused below can be delivered again.
  const SourceSequenceLedger::Outcome sequence =
      ledger_.check(evidence.source, evidence.incarnation, evidence.sequence);
  if (sequence.verdict == SourceSequenceLedger::Verdict::Replay) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    metrics_.add_evidence_replayed(1);
    result.reason = DivergenceClass::SourceSequenceReplay;
    result.replay = true;
    result.detail = "source sequence has already been accepted for this incarnation";
    return result;
  }
  evidence.seal();
  result.id = evidence.id;

  const Result<SubjectKey> key = resolve_subject(evidence);
  if (!key.has_value()) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    result.reason = DivergenceClass::EvidenceUnknown;
    result.detail = key.error().message;
    return result;
  }

  static const std::vector<ObservedPathEvidence> kNothingHeld;
  const auto held = evidence_.find(key.value());
  const std::vector<ObservedPathEvidence>& bucket =
      held == evidence_.end() ? kNothingHeld : held->second;
  if (bucket.size() >= config_.limits.max_evidence_per_comparison) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    result.reason = DivergenceClass::EvidenceIncomplete;
    result.detail = "evidence bucket has reached the configured bound";
    return result;
  }
  for (const auto& existing : bucket) {
    if (existing.id == evidence.id) {
      // The same observation delivered twice is one observation.
      metrics_.add_evidence_offered(1);
      result.accepted = true;
      result.detail = "duplicate evidence identity: already recorded";
      return result;
    }
  }

  const Status persisted = persist_evidence(evidence);
  if (!persisted.has_value()) {
    metrics_.add_evidence_offered(1);
    metrics_.add_evidence_rejected(1);
    result.reason = DivergenceClass::EvidenceUnknown;
    result.detail = persisted.error().message;
    return result;
  }
  result.persisted = store_.has_value();

  // A new incarnation clears a gap: the missing range belonged to the
  // incarnation that ended. The ledger keeps both.
  static_cast<void>(ledger_.observe(evidence.source, evidence.incarnation, evidence.sequence));
  if (sequence.verdict == SourceSequenceLedger::Verdict::Gap) {
    metrics_.add_evidence_gap_events(1);
    result.sequence_gap = true;
  }

  evidence_[key.value()].push_back(std::move(evidence));
  metrics_.add_evidence_offered(1);
  metrics_.add_evidence_accepted(1);
  result.accepted = true;
  return result;
}

Result<std::size_t> ObservatoryRuntime::ingest_batch(
    const std::vector<ObservedPathEvidence>& batch) {
  if (batch.size() > config_.limits.max_evidence_per_ingest_batch) {
    return Error{ErrorCode::CapacityExceeded, "batch exceeds the configured ingest bound"};
  }
  std::size_t accepted = 0;
  for (const auto& evidence : batch) {
    const Result<IngestResult> result = ingest_evidence(evidence);
    if (!result.has_value()) {
      return result.error();
    }
    if (result.value().accepted) {
      ++accepted;
    }
  }
  return accepted;
}

std::size_t ObservatoryRuntime::pending_batches() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pool_ == nullptr ? 0 : pool_->pending();
}

Status ObservatoryRuntime::submit_batch(std::vector<ObservedPathEvidence> batch) {
  if (batch.size() > config_.limits.max_evidence_per_ingest_batch) {
    // Nobody hears about it any more once a worker has the batch.
    return Error{ErrorCode::CapacityExceeded, "batch exceeds the configured ingest bound"};
  }
  WorkerPool* pool = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != RuntimeState::Running) {
      return Error{ErrorCode::InvalidState, "runtime is not running"};
    }
    pool = pool_.get();
    if (pool_ != nullptr && pool_->pending() >= kMaxPendingBatches) {
      return Error{ErrorCode::CapacityExceeded, "too many batches are already queued"};
    }
  }
  if (pool == nullptr) {
    return Error{ErrorCode::InvalidState, "runtime has no worker pool"};
  }
  return pool->submit([this, batch = std::move(batch)](const CancellationToken& token) {
    if (token.cancelled()) {
      metrics_.add_task_cancelled();
      return;
    }
    const Result<std::size_t> ingested = ingest_batch(batch);
    static_cast<void>(ingested);
    if (token.cancelled()) {
      metrics_.add_task_cancelled();
      return;
    }
    const Result<std::vector<ComparisonResult>> results = compare_all();
    static_cast<void>(results);
    metrics_.add_task_completed();
  });
}

Status ObservatoryRuntime::drain() {
  // The lock is taken only to read the pool pointer. Holding it while waiting
  // would deadlock against the worker, which needs the same lock to ingest.
  WorkerPool* pool = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    pool = pool_.get();
  }
  if (pool == nullptr) {
    return ok();
  }
  for (;;) {
    if (pool->unfinished() == 0) {
      break;
    }
    std::this_thread::yield();
  }
  return ok();
}

ComparisonContext ObservatoryRuntime::make_context() const {
  ComparisonContext context;
  context.routes = routes_.has_value() ? &*routes_ : nullptr;
  context.topology = topology_.has_value() ? &*topology_ : nullptr;
  context.topology_index = topology_index_.has_value() ? &*topology_index_ : nullptr;
  context.sources = &sources_;
  context.authority = AuthorityState{};
  context.authority.epoch = epoch_;
  context.authority.incarnation = incarnation_;
  context.authority.route_revision = route_revision_;
  context.authority.topology_revision = topology_revision_;
  context.now = now();
  return context;
}

Result<ComparisonResult> ObservatoryRuntime::compare_bucket(const SubjectKey& key,
                                                            MaybeId<PathId> path, bool record) {
  const Status storable = require_store();
  if (!storable.has_value()) {
    return storable.error();
  }
  ComparisonRequest request;
  request.generation = key.generation;
  request.group = key.group;
  request.path = path;
  const auto it = evidence_.find(key);
  if (it != evidence_.end()) {
    request.evidence = it->second;
    for (const auto& item : it->second) {
      if (ledger_.has_gap(item.source)) {
        request.source_sequence_gap = true;
      }
    }
  }

  const ComparisonEngine engine(config_.limits, config_.comparison);
  const Result<ComparisonResult> compared = engine.compare(request, make_context());
  if (!compared.has_value()) {
    return compared.error();
  }
  ComparisonResult result = compared.value();
  metrics_.add_comparison(result.outcome);

  if (!record) {
    return result;
  }

  // Stored first, so that a comparison that is reported as failed has left no
  // trace in the history or in the findings.
  const Status persisted = persist_comparison(result);
  if (!persisted.has_value()) {
    return persisted.error();
  }
  const Status appended = history_.append(result);
  if (!appended.has_value()) {
    return appended.error();
  }
  const std::uint64_t evicted_before = findings_.evicted();
  const Result<FindingId> finding = findings_.record(result, now());
  if (!finding.has_value()) {
    return finding.error();
  }
  metrics_.add_finding_evicted(findings_.evicted() - evicted_before);
  if (finding.value().valid()) {
    metrics_.add_finding_recorded();
  }
  // A match settles the older findings of its subject even when it has something
  // to report itself, such as a record it had to exclude.
  const Result<std::size_t> resolved = findings_.resolve_from_match(result, now());
  if (!resolved.has_value()) {
    return resolved.error();
  }
  metrics_.add_finding_resolved(resolved.value());
  if (store_.has_value()) {
    for (const auto& item : findings_.all()) {
      if (item.last_comparison == result.id) {
        const Status stored = persist(RecordType::Finding, codec::encode(item));
        if (!stored.has_value()) {
          return stored.error();
        }
      }
    }
  }
  return result;
}

/// The evidence about a group: that of the current plan when there is any, else
/// that of the latest generation.
const SubjectKey* ObservatoryRuntime::find_subject(PathGroupId group) const {
  const SubjectKey* found = nullptr;
  for (const auto& entry : evidence_) {
    if (!entry.first.group.present() || entry.first.group.value() != group) {
      continue;
    }
    found = &entry.first;
    if (routes_.has_value() && entry.first.generation == routes_->id) {
      break;
    }
  }
  return found;
}

Result<ComparisonResult> ObservatoryRuntime::compare_group(PathGroupId group) {
  std::lock_guard<std::mutex> lock(mutex_);
  const SubjectKey* subject = find_subject(group);
  if (subject != nullptr) {
    return compare_bucket(*subject, {}, true);
  }
  return Error{ErrorCode::UnknownIdentity, "no evidence is held for this path group", group.str()};
}

Result<ComparisonResult> ObservatoryRuntime::compare_path(PathId path) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!routes_.has_value()) {
    return Error{ErrorCode::UnknownGeneration, "no route generation is current"};
  }
  const ExpectedPath* expected = routes_->find_path(path);
  if (expected == nullptr) {
    return Error{ErrorCode::UnknownIdentity, "no expected path with this identity", path.str()};
  }
  const SubjectKey* subject = find_subject(expected->group);
  if (subject != nullptr) {
    return compare_bucket(*subject, MaybeId<PathId>(path), true);
  }
  return Error{ErrorCode::UnknownIdentity, "no evidence is held for this path", path.str()};
}

Result<std::vector<ComparisonResult>> ObservatoryRuntime::compare_all() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<ComparisonResult> results;
  results.reserve(evidence_.size());
  for (const auto& entry : evidence_) {
    PATHOBS_TRY(result, compare_bucket(entry.first, {}, true));
    results.push_back(std::move(result));
  }
  return results;
}

Result<HistoryQueryResult> ObservatoryRuntime::history(const HistoryQuery& request) const {
  std::lock_guard<std::mutex> lock(mutex_);
  HistoryQuery effective = request;
  if (!effective.now.is_set()) {
    effective.now = clock_->now();
    effective.apply_window = true;
  }
  return history_.query(effective);
}

std::vector<Finding> ObservatoryRuntime::findings() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return findings_.all();
}

Result<Finding> ObservatoryRuntime::finding(FindingId id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return findings_.find(id);
}

Status ObservatoryRuntime::acknowledge_finding(FindingId id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const Status acknowledged = findings_.acknowledge(id, now());
  if (!acknowledged.has_value()) {
    return acknowledged;
  }
  // A finding that was acknowledged before a restart is still acknowledged.
  PATHOBS_TRY(finding, findings_.find(id));
  return persist(RecordType::Finding, codec::encode(finding));
}

Result<std::size_t> ObservatoryRuntime::prune_history() {
  std::lock_guard<std::mutex> lock(mutex_);
  return history_.prune(now());
}

Status ObservatoryRuntime::flush() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!store_.has_value()) {
    return ok();
  }
  const std::vector<Finding> all = findings_.all();
  for (const auto& item : all) {
    const Status stored = persist(RecordType::Finding, codec::encode(item));
    if (!stored.has_value()) {
      return stored;
    }
  }
  return ok();
}

bool ObservatoryRuntime::persistent() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return store_.has_value();
}

RecoveryReport ObservatoryRuntime::recovery() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return store_.has_value() ? store_->recovery() : RecoveryReport{};
}

RuntimeStats ObservatoryRuntime::stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  RuntimeStats stats;
  stats.state = state_;
  stats.metrics = metrics_.snapshot();
  stats.evidence_buckets = evidence_.size();
  stats.evidence_records = unplaced_.size();
  for (const auto& entry : evidence_) {
    stats.evidence_records += entry.second.size();
  }
  stats.findings = findings_.size();
  stats.findings_open = findings_.open_count();
  stats.history = history_.size();
  stats.queue_pending = pool_ == nullptr ? 0 : pool_->pending();
  stats.epoch = epoch_;
  stats.incarnation = incarnation_;
  stats.route_revision = route_revision_;
  stats.has_route_generation = routes_.has_value();
  stats.has_topology_generation = topology_.has_value();
  if (routes_.has_value()) {
    stats.route_generation = routes_->id;
    stats.topology_generation = routes_->topology;
  } else if (topology_.has_value()) {
    stats.topology_generation = topology_->id;
  }
  if (store_.has_value()) {
    stats.recovery = store_->recovery();
  }
  return stats;
}

} // namespace pathobs
