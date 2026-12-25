#include "oversub/governor.hpp"

#include <algorithm>
#include <limits>
#include <utility>

#include "oversub/clock.hpp"

namespace oversub {
namespace {

Status fail(StatusCode code, ReasonCode reason, std::string detail = {}) {
  return Status::failure(code, reason, std::move(detail));
}

std::pair<u64, u32> slot_key(OversubscriptionDomainId domain, EvidenceKind kind) {
  return {domain.value(), static_cast<u32>(kind)};
}

Digest policy_content_digest(const OversubscriptionPolicy& policy) {
  OversubscriptionPolicy copy = policy;
  copy.generation = PolicyGeneration(1);
  for (auto& domain : copy.domains) domain.generation = DomainGeneration(1);
  return compute_policy_digest(copy);
}

Digest decision_digest(const Decision& decision) {
  CanonicalHasher h;
  h.add_string("oversub.decision.v1");
  h.add_u64(decision.id.value());
  h.add_digest(decision.evaluation.result_digest);
  h.add_u32(static_cast<u32>(decision.raw_outcome));
  h.add_u32(static_cast<u32>(decision.effective_outcome));
  h.add_bool(decision.new_oversubscription_authorized);
  h.add_u64(decision.authorized_increment_units);
  h.add_bool(decision.fenced);
  h.add_u64(decision.issued_tick);
  h.add_u64(decision.incarnation.value());
  h.add_u64(decision.epoch.value());
  return h.digest();
}

bool fence_worthy(Outcome outcome) {
  return outcome == Outcome::EmergencyReduction || outcome == Outcome::PolicyRejected ||
         outcome == Outcome::ConflictingInput;
}

// Accepted evidence ids remembered for each domain and evidence kind.
constexpr std::size_t kAcceptedEvidenceIds = 256;

// A digest that comes with a policy must belong to its contents. Without one the
// runtime computes it.
Status check_supplied_digest(const OversubscriptionPolicy& policy) {
  if (policy.digest.is_zero() || policy_digest(policy) == policy.digest) return Status::success();
  return fail(StatusCode::IntegrityFailure, ReasonCode::PolicyDigestMismatch,
              "policy digest does not match its contents");
}

// The explanation of a decision within `limits` and the budget of the caller,
// which both cover the decision lines too. A budget too small for these lines
// goes to the evaluation alone.
std::string bounded_explanation(const PolicyLimits& limits, const Decision& decision,
                                const ExplainOptions& options) {
  std::string tail = "decision: id=" + decision.id.to_string() + " raw=" + to_string(decision.raw_outcome) +
                     " effective=" + to_string(decision.effective_outcome) +
                     " authorized=" + (decision.new_oversubscription_authorized ? "true" : "false") +
                     " increment=" + std::to_string(decision.authorized_increment_units) +
                     " fenced=" + (decision.fenced ? "true" : "false") +
                     " confirmations=" + std::to_string(decision.confirmations) + "\n";
  tail += "decision_digest: " + decision.decision_digest.to_hex() + "\n";
  constexpr u32 kTailLines = 2;
  // The policy that justified the decision, which may have been replaced since.
  OversubscriptionPolicy policy;
  policy.id = decision.evaluation.authority.policy;
  policy.generation = decision.evaluation.authority.policy_generation;
  policy.limits = limits;
  ExplainOptions body = options;
  body.max_lines = std::min({options.max_lines, limits.max_explanation_lines, kHardMaxExplanationLines});
  body.max_bytes = std::min({options.max_bytes, limits.max_explanation_bytes, kHardMaxExplanationBytes});
  if (body.max_lines <= kTailLines || body.max_bytes <= tail.size()) {
    return explain_evaluation(policy, decision.evaluation, body);
  }
  body.max_lines -= kTailLines;
  body.max_bytes -= static_cast<u32>(tail.size());
  return explain_evaluation(policy, decision.evaluation, body) + tail;
}

}  // namespace

// -------------------------------------------------------------- EvaluationJob --

bool EvaluationJob::ready() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return done_;
}

bool EvaluationJob::cancelled() const { return cancel_flag_.load(); }

bool EvaluationJob::cancel() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (done_ || committed_) return false;
  cancel_requested_ = true;
  cancel_flag_.store(true);
  return true;
}

bool EvaluationJob::begin_commit() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (cancel_requested_) return false;
  committed_ = true;
  return true;
}

Status EvaluationJob::get(Decision& out) {
  std::unique_lock<std::mutex> lock(mutex_);
  cv_.wait(lock, [this] { return done_; });
  if (status_.ok()) out = decision_;
  return status_;
}

void EvaluationJob::finish(const Status& status, const Decision& decision) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    status_ = status;
    decision_ = decision;
    done_ = true;
  }
  cv_.notify_all();
}

// ------------------------------------------------------------------ Governor --

Governor::Governor() = default;

Governor::~Governor() { (void)close(); }

u64 Governor::tick() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return clock_.tick();
}

OversubscriptionPolicy Governor::policy() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_.policy;
}

PolicyGeneration Governor::policy_generation() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_.policy.generation;
}

FabricEpoch Governor::epoch() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_.epoch;
}

IncarnationId Governor::incarnation() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_.incarnation;
}

Status Governor::open(const GovernorOptions& options, OversubscriptionPolicy initial_policy) {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (open_) return fail(StatusCode::AlreadyExists, ReasonCode::None, "governor is already open");
  }
  if (options.state_directory.empty()) {
    return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized,
                "state_directory is required");
  }
  if (options.worker_threads > 64) {
    return fail(StatusCode::OutOfRange, ReasonCode::LimitExceeded, "worker_threads out of bound");
  }
  if (options.max_pending_jobs == 0) {
    return fail(StatusCode::OutOfRange, ReasonCode::LimitExceeded, "max_pending_jobs must be non-zero");
  }
  options_ = options;

  StoreOptions store_options;
  store_options.directory = options_.state_directory;
  store_options.max_state_bytes = options_.max_state_bytes;
  store_options.max_journal_bytes = options_.max_journal_bytes;
  store_options.max_journal_records = options_.max_journal_records;
  store_options.max_audit_records = options_.max_audit_records;
  store_options.sync_writes = options_.sync_writes;
  Status status = store_.open(store_options);
  if (!status.ok()) return status;

  DurableState loaded;
  LoadReport report;
  status = store_.load(loaded, report);
  if (!status.ok()) {
    store_.close();
    return status;
  }

  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    shutting_down_ = false;   // a runtime that was closed can be opened again
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    issued_authority_.clear();
    if (report.outcome == LoadOutcome::Fresh) {
      status = initialize_locked(options_, std::move(initial_policy));
      if (!status.ok()) {
        store_.close();
        return status;
      }
    } else {
      state_ = std::move(loaded);
      if (state_.incarnation.value() == std::numeric_limits<u64>::max()) {
        store_.close();
        return fail(StatusCode::Overflow, ReasonCode::ArithmeticOverflow, "incarnation overflow");
      }
      state_.incarnation = IncarnationId(state_.incarnation.value() + 1);
      if (!state_.epoch.valid()) state_.epoch = FabricEpoch(1);
      clock_.restore(state_.tick);
      slots_.clear();
      slot_index_.clear();
      for (auto& slot_state : state_.evidence) {
        // Durable evidence bookkeeping survives; evidence content does not.
        slot_state.revalidation_required = true;
        EvidenceSlot slot;
        slot.state = slot_state;
        slot.has_content = false;
        slot_index_.emplace(slot_key(slot.state.domain, slot.state.kind), slots_.size());
        slots_.push_back(std::move(slot));
      }
      index_.rebuild(state_.policy);
      state_dirty_ = true;
      status = persist_state_locked(true);
      if (!status.ok()) {
        store_.close();
        return status;
      }
    }
    open_ = true;
    accepting_ = true;
  }

  workers_.reserve(options_.worker_threads);
  for (u32 i = 0; i < options_.worker_threads; ++i) {
    workers_.emplace_back([this] { worker_loop(); });
  }
  return Status::success();
}

Status Governor::initialize_locked(const GovernorOptions& options, OversubscriptionPolicy initial_policy) {
  (void)options;
  Status status = check_supplied_digest(initial_policy);
  if (!status.ok()) return status;
  if (!initial_policy.id.valid()) initial_policy.id = OversubscriptionPolicyId(1);
  initial_policy.generation = PolicyGeneration(1);
  for (auto& domain : initial_policy.domains) {
    if (!domain.generation.valid()) domain.generation = DomainGeneration(1);
  }
  compute_policy_digest(initial_policy);
  status = validate_policy(initial_policy);
  if (!status.ok()) return status;

  DurableState fresh;
  fresh.schema_version = kStateSchemaVersion;
  fresh.revision = 1;
  fresh.incarnation = IncarnationId(1);
  fresh.epoch = FabricEpoch(1);
  fresh.policy = std::move(initial_policy);
  fresh.policy_generation = fresh.policy.generation;
  fresh.policy_digest = fresh.policy.digest;
  state_ = std::move(fresh);
  index_.rebuild(state_.policy);
  slots_.clear();
  slot_index_.clear();
  clock_.restore(state_.tick);
  ++stats_.policy_installs;
  state_dirty_ = true;
  return persist_state_locked(true);
}

Status Governor::close() {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  Status status = shutdown_serialized();
  std::lock_guard<std::mutex> lock(mutex_);
  if (open_) {
    store_.close();
    open_ = false;
  }
  return status;
}

Status Governor::shutdown() {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  return shutdown_serialized();
}

Status Governor::shutdown_serialized() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    accepting_ = false;
  }
  u64 cancelled = 0;
  std::vector<std::shared_ptr<EvaluationJob>> abandoned;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    shutting_down_ = true;
    for (auto& pending : queue_) {
      if (pending.job && pending.job->cancel()) ++cancelled;
      if (pending.job) abandoned.push_back(pending.job);
    }
    queue_.clear();
  }
  // Queued work is cancelled, and every cancelled job is completed with a
  // Cancelled status so a waiter never blocks forever on work that will not run.
  for (auto& job : abandoned) {
    job->finish(fail(StatusCode::Cancelled, ReasonCode::DecisionCancelled,
                     "job was cancelled by runtime shutdown"),
                Decision{});
  }
  queue_cv_.notify_all();
  for (auto& worker : workers_) {
    if (worker.joinable()) worker.join();
  }
  workers_.clear();
  std::lock_guard<std::mutex> lock(mutex_);
  stats_.cancellations += cancelled;
  if (!open_) return Status::success();
  return persist_state_locked(true);
}

// ------------------------------------------------------------- configuration --

Governor::Checkpoint Governor::checkpoint_locked() const {
  Checkpoint before;
  before.policy = state_.policy;
  before.policy_generation = state_.policy_generation;
  before.policy_digest = state_.policy_digest;
  before.epoch = state_.epoch;
  before.publishers = state_.publishers;
  before.domains = state_.domains;
  before.slots = slots_;
  before.clock = clock_;
  return before;
}

Status Governor::save_or_restore_locked(Checkpoint before) {
  state_dirty_ = true;
  Status status = persist_state_locked(true);
  if (status.ok()) return status;
  state_.policy = std::move(before.policy);
  state_.policy_generation = before.policy_generation;
  state_.policy_digest = before.policy_digest;
  state_.epoch = before.epoch;
  state_.publishers = std::move(before.publishers);
  state_.domains = std::move(before.domains);
  slots_ = std::move(before.slots);
  clock_ = before.clock;
  index_.rebuild(state_.policy);
  return status;
}

Status Governor::install_policy(const OversubscriptionPolicy& policy, u64 tick_value) {
  Status status = check_supplied_digest(policy);
  if (!status.ok()) return status;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  if (!accepting_) return fail(StatusCode::ShuttingDown, ReasonCode::ShuttingDown, "runtime is shutting down");

  OversubscriptionPolicy next = policy;
  const u64 next_policy_generation = state_.policy.generation.valid() ? state_.policy.generation.value() + 1 : 1;
  if (next_policy_generation == 0) {
    return fail(StatusCode::Overflow, ReasonCode::ArithmeticOverflow, "policy generation overflow");
  }
  if (!next.id.valid()) next.id = state_.policy.id.valid() ? state_.policy.id : OversubscriptionPolicyId(1);
  next.generation = PolicyGeneration(next_policy_generation);
  for (auto& domain : next.domains) {
    const DomainConfig* previous = find_domain(state_.policy, domain.id);
    if (previous == nullptr) {
      if (!domain.generation.valid()) domain.generation = DomainGeneration(1);
      continue;
    }
    if (domain_config_digest(*previous) == domain_config_digest(domain)) {
      domain.generation = previous->generation;   // unchanged content keeps its generation
    } else {
      u64 next_domain_generation = 0;
      if (!add_checked(previous->generation.value(), 1, next_domain_generation)) {
        return fail(StatusCode::Overflow, ReasonCode::ArithmeticOverflow, "domain generation overflow");
      }
      if (next_domain_generation > domain.generation.value()) {
        domain.generation = DomainGeneration(next_domain_generation);
      }
    }
    if (!domain.generation.valid()) domain.generation = DomainGeneration(1);
  }
  compute_policy_digest(next);

  if (state_.policy.generation.valid() &&
      policy_content_digest(state_.policy) == policy_content_digest(next)) {
    if (tick_value != 0) clock_.observe(tick_value);
    return Status::success();  // idempotent reinstall of identical content
  }
  status = validate_policy(next);
  if (!status.ok()) return status;

  Checkpoint before = checkpoint_locked();
  if (tick_value != 0) clock_.observe(tick_value);
  drop_evidence_content_locked(ReasonCode::PolicyGenerationMismatch);
  state_.policy = std::move(next);
  state_.policy_generation = state_.policy.generation;
  state_.policy_digest = state_.policy.digest;
  index_.rebuild(state_.policy);
  status = save_or_restore_locked(std::move(before));
  if (status.ok()) ++stats_.policy_installs;
  return status;
}

Status Governor::advance_epoch(FabricEpoch next) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  if (!next.valid() || next.value() <= state_.epoch.value()) {
    return fail(StatusCode::InvalidArgument, ReasonCode::EpochNotAdvanced,
                "the fabric epoch must strictly advance");
  }
  Checkpoint before = checkpoint_locked();
  state_.epoch = next;
  drop_evidence_content_locked(ReasonCode::EpochMismatch);
  for (auto& slot : slots_) {
    // Evidence of the old epoch is refused for its epoch. Its ids are free again:
    // a publisher that registers anew also starts its sequence anew.
    slot.accepted.clear();
    slot.state.evidence_id = EvidenceId(0);
    slot.state.payload_digest = Digest::zero();
  }
  for (auto& registration : state_.publishers) {
    if (registration.fenced) continue;   // keeps the reason it was fenced for
    registration.fenced = true;
    registration.fence_reason = ReasonCode::EpochNotAdvanced;
  }
  // Every governed domain is fenced, also one that was never evaluated.
  for (const auto& domain : state_.policy.domains) {
    if (state_.domains.size() >= kMaxDomainsState) break;
    if (find_domain_state_locked(domain.id) != nullptr) continue;
    DomainRuntimeState governed;
    governed.domain = domain.id;
    governed.generation = domain.generation;
    state_.domains.push_back(governed);
  }
  for (auto& domain : state_.domains) {
    domain.fenced = true;
    domain.fence_reason = ReasonCode::EpochMismatch;
    domain.fence_epoch = next;
    domain.sticky_outcome = Outcome::Stale;
    domain.confirmations = 0;
    domain.last_escalation_tick = clock_.tick();
  }
  const Status status = save_or_restore_locked(std::move(before));
  if (status.ok()) ++stats_.epoch_advances;
  return status;
}

Status Governor::advance_tick(u64 delta) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  if (!clock_.advance(delta)) {
    return fail(StatusCode::Overflow, ReasonCode::ArithmeticOverflow, "tick overflow");
  }
  state_.tick = clock_.tick();
  state_dirty_ = true;
  return Status::success();
}

Status Governor::save() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  return persist_state_locked(true);
}

// --------------------------------------------------------------- publishers --

Status Governor::register_publisher(PublisherId publisher, IncarnationId incarnation, FabricEpoch epoch,
                                    u64 tick_value) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  if (!accepting_) return fail(StatusCode::ShuttingDown, ReasonCode::ShuttingDown, "runtime is shutting down");
  if (!publisher.valid() || !incarnation.valid()) {
    return fail(StatusCode::InvalidArgument, ReasonCode::InvalidIdentity, "publisher identity unset");
  }
  if (!epoch.valid() || epoch.value() != state_.epoch.value()) {
    return fail(StatusCode::Stale, ReasonCode::EpochMismatch, "publisher epoch does not match the fabric epoch");
  }
  for (auto& registration : state_.publishers) {
    if (!(registration.publisher == publisher)) continue;
    if (registration.incarnation == incarnation) {
      if (registration.fenced) {
        // Registering in the new epoch lifts the fence the epoch advance raised.
        // A publisher that was fenced itself cannot lift that fence by returning.
        if (registration.fence_reason != ReasonCode::EpochNotAdvanced ||
            registration.epoch.value() == epoch.value()) {
          return fail(StatusCode::Fenced, ReasonCode::PublisherFenced,
                      "publisher is fenced; adopt_incarnation is required to lift the fence");
        }
        Checkpoint before = checkpoint_locked();
        if (tick_value != 0) clock_.observe(tick_value);
        registration.fenced = false;
        registration.fence_reason = ReasonCode::None;
        registration.epoch = epoch;
        registration.last_sequence = 0;
        registration.registered_tick = clock_.tick();
        return save_or_restore_locked(std::move(before));
      }
      if (tick_value != 0) clock_.observe(tick_value);
      return Status::success();
    }
    return fail(StatusCode::Fenced, ReasonCode::PublisherIncarnationStale,
                "a different incarnation is registered; adopt_incarnation is required to fence it");
  }
  if (state_.publishers.size() >= kMaxPublishers) {
    return fail(StatusCode::OutOfRange, ReasonCode::LimitExceeded, "publisher table is full");
  }
  Checkpoint before = checkpoint_locked();
  if (tick_value != 0) clock_.observe(tick_value);
  PublisherRegistration registration;
  registration.publisher = publisher;
  registration.incarnation = incarnation;
  registration.epoch = epoch;
  registration.registered_tick = clock_.tick();
  state_.publishers.push_back(registration);
  return save_or_restore_locked(std::move(before));
}

Status Governor::adopt_incarnation(PublisherId publisher, IncarnationId incarnation, FabricEpoch epoch,
                                   u64 tick_value) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  if (!accepting_) return fail(StatusCode::ShuttingDown, ReasonCode::ShuttingDown, "runtime is shutting down");
  if (!publisher.valid() || !incarnation.valid() || !epoch.valid()) {
    return fail(StatusCode::InvalidArgument, ReasonCode::InvalidIdentity, "publisher identity unset");
  }
  if (epoch.value() != state_.epoch.value()) {
    return fail(StatusCode::Stale, ReasonCode::EpochMismatch, "publisher epoch does not match the fabric epoch");
  }
  for (auto& registration : state_.publishers) {
    if (!(registration.publisher == publisher)) continue;
    if (registration.incarnation == incarnation && !registration.fenced &&
        registration.epoch.value() == epoch.value()) {
      if (tick_value != 0) clock_.observe(tick_value);
      return Status::success();
    }
    Checkpoint before = checkpoint_locked();
    if (tick_value != 0) clock_.observe(tick_value);
    if (registration.incarnation == incarnation) {
      // Re-registration of the same incarnation (for example after an epoch
      // advance) clears the fence and starts a fresh sequence in the new epoch.
      // Within one epoch the sequence goes on, so nothing can be replayed.
      registration.fenced = false;
      registration.fence_reason = ReasonCode::None;
      if (registration.epoch.value() != epoch.value()) registration.last_sequence = 0;
      registration.epoch = epoch;
      registration.registered_tick = clock_.tick();
      for (auto& slot : slots_) {
        if (slot.state.publisher == publisher) slot.state.revalidation_required = true;
      }
      return save_or_restore_locked(std::move(before));
    }
    registration.incarnation = incarnation;
    registration.epoch = epoch;
    registration.last_sequence = 0;   // the new incarnation starts its own sequence
    registration.fenced = false;
    registration.fence_reason = ReasonCode::None;
    registration.registered_tick = clock_.tick();
    for (auto& slot : slots_) {
      if (slot.state.publisher == publisher) slot.state.revalidation_required = true;
    }
    return save_or_restore_locked(std::move(before));
  }
  return fail(StatusCode::NotFound, ReasonCode::PublisherNotRegistered, "publisher is not registered");
}

Status Governor::fence_publisher(PublisherId publisher, ReasonCode reason) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  for (auto& registration : state_.publishers) {
    if (!(registration.publisher == publisher)) continue;
    Checkpoint before = checkpoint_locked();
    registration.fenced = true;
    registration.fence_reason = reason;
    return save_or_restore_locked(std::move(before));
  }
  return fail(StatusCode::NotFound, ReasonCode::PublisherNotRegistered, "publisher is not registered");
}

// ------------------------------------------------------------------ evidence --

Governor::EvidenceSlot* Governor::find_slot(OversubscriptionDomainId domain, EvidenceKind kind) {
  const auto it = slot_index_.find(slot_key(domain, kind));
  if (it == slot_index_.end()) return nullptr;
  return &slots_[it->second];
}

Governor::EvidenceSlot& Governor::ensure_slot(OversubscriptionDomainId domain, EvidenceKind kind) {
  const auto key = slot_key(domain, kind);
  const auto it = slot_index_.find(key);
  if (it != slot_index_.end()) return slots_[it->second];
  EvidenceSlot slot;
  slot.state.domain = domain;
  slot.state.kind = kind;
  slot_index_.emplace(key, slots_.size());
  slots_.push_back(std::move(slot));
  return slots_.back();
}

void Governor::sync_evidence_state_locked() {
  state_.evidence.clear();
  state_.evidence.reserve(slots_.size());
  for (const auto& slot : slots_) state_.evidence.push_back(slot.state);
}

void Governor::drop_evidence_content_locked(ReasonCode reason) {
  (void)reason;
  for (auto& slot : slots_) {
    slot.has_content = false;
    slot.capacity.reset();
    slot.reservations.reset();
    slot.admissions.reset();
    slot.state.revalidation_required = true;
  }
}

DomainRuntimeState* Governor::find_domain_state_locked(OversubscriptionDomainId domain) {
  for (auto& entry : state_.domains) {
    if (entry.domain == domain) return &entry;
  }
  return nullptr;
}

Governor::IngestRollback Governor::capture_rollback_locked(OversubscriptionDomainId domain, EvidenceKind kind,
                                                           PublisherId publisher) {
  IngestRollback rollback;
  if (const EvidenceSlot* slot = find_slot(domain, kind); slot != nullptr) {
    rollback.has_slot = true;
    rollback.slot = *slot;
  }
  for (const auto& registration : state_.publishers) {
    if (registration.publisher == publisher) {
      rollback.has_registration = true;
      rollback.publisher = publisher;
      rollback.sequence = registration.last_sequence;
      break;
    }
  }
  return rollback;
}

void Governor::restore_rollback_locked(const IngestRollback& rollback, OversubscriptionDomainId domain,
                                       EvidenceKind kind) {
  if (rollback.has_slot) {
    ensure_slot(domain, kind) = rollback.slot;
  } else if (slot_index_.erase(slot_key(domain, kind)) != 0) {
    slots_.pop_back();   // the slot was created last, by the publication that failed
  }
  if (rollback.has_registration) {
    for (auto& registration : state_.publishers) {
      if (registration.publisher == rollback.publisher) {
        registration.last_sequence = rollback.sequence;
        break;
      }
    }
  }
}

void Governor::remember_accepted(EvidenceSlot& slot) {
  slot.accepted.push_back(AcceptedEvidence{slot.state.publisher, slot.state.incarnation, slot.state.evidence_id,
                                           slot.state.payload_digest, slot.state.generation});
  if (slot.accepted.size() > kAcceptedEvidenceIds) slot.accepted.pop_front();
}

Status Governor::ingest_locked(EvidenceKind kind, OversubscriptionDomainId domain, u64 claimed_generation,
                               FabricEpoch epoch, u64 observed_tick, const Provenance& provenance,
                               const Digest& payload_digest, u64& out_generation, bool& duplicate) {
  duplicate = false;
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  if (!accepting_) return fail(StatusCode::ShuttingDown, ReasonCode::ShuttingDown, "runtime is shutting down");
  if (index_.domain(domain) == nullptr) {
    return fail(StatusCode::NotFound, ReasonCode::DomainNotInPolicy,
                "evidence was published for a domain the policy does not cover");
  }
  if (epoch.value() != state_.epoch.value() || provenance.epoch.value() != state_.epoch.value()) {
    return fail(StatusCode::Stale, ReasonCode::EpochMismatch, "evidence epoch does not match the fabric epoch");
  }
  PublisherRegistration* registration = nullptr;
  for (auto& entry : state_.publishers) {
    if (entry.publisher == provenance.publisher) {
      registration = &entry;
      break;
    }
  }
  if (registration == nullptr) {
    return fail(StatusCode::Denied, ReasonCode::PublisherNotRegistered, "publisher is not registered");
  }
  if (registration->fenced) {
    return fail(StatusCode::Fenced, ReasonCode::PublisherFenced, "publisher is fenced");
  }
  if (registration->epoch.value() != state_.epoch.value()) {
    return fail(StatusCode::Stale, ReasonCode::WorkerEpochStale,
                "publisher registration belongs to an older epoch");
  }
  if (registration->incarnation != provenance.incarnation) {
    return fail(StatusCode::Fenced, ReasonCode::PublisherIncarnationStale,
                "evidence comes from an incarnation that is not the registered one");
  }
  if (provenance.sequence == 0) {
    return fail(StatusCode::InvalidArgument, ReasonCode::InvalidField, "evidence sequence must be non-zero");
  }

  // A refused publication leaves no trace, so the slot is only created below.
  const EvidenceSlot* known = find_slot(domain, kind);
  if (known == nullptr && slots_.size() >= kMaxEvidenceSlots) {
    // A state file with more slots than this could not be loaded again.
    return fail(StatusCode::OutOfRange, ReasonCode::LimitExceeded, "evidence generation table is full");
  }
  const EvidenceSlotState current = known != nullptr ? known->state : EvidenceSlotState{};
  const auto republished = [&](const Digest& accepted_digest, u64 accepted_generation) {
    if (accepted_digest == payload_digest) {
      duplicate = true;
      out_generation = accepted_generation;
      return Status::success();
    }
    return fail(StatusCode::Conflict, ReasonCode::EvidenceContradictory,
                "evidence id was already published with different content");
  };
  if (current.evidence_id.valid() && current.evidence_id == provenance.evidence_id) {
    return republished(current.payload_digest, current.generation);
  }
  if (known != nullptr) {
    for (const AcceptedEvidence& earlier : known->accepted) {
      if (earlier.evidence_id == provenance.evidence_id && earlier.publisher == provenance.publisher &&
          earlier.incarnation == provenance.incarnation) {
        return republished(earlier.payload_digest, earlier.generation);
      }
    }
  }
  if (provenance.sequence <= registration->last_sequence) {
    return fail(StatusCode::Stale, ReasonCode::PublisherSequenceReplayed,
                "evidence sequence is not ahead of the last accepted sequence");
  }
  const u64 expected = current.generation + 1;
  if (expected == 0) return fail(StatusCode::Overflow, ReasonCode::ArithmeticOverflow, "generation overflow");
  if (claimed_generation == current.generation && current.generation != 0) {
    if (current.payload_digest == payload_digest) {
      duplicate = true;
      out_generation = current.generation;
      return Status::success();
    }
    return fail(StatusCode::Stale, ReasonCode::SnapshotOutOfOrder,
                "generation was already consumed by different content");
  }
  if (claimed_generation == 0) {
    if (!options_.auto_assign_generations) {
      return fail(StatusCode::InvalidArgument, ReasonCode::GenerationUnset, "evidence generation unset");
    }
  } else if (claimed_generation != expected) {
    return fail(StatusCode::Stale, ReasonCode::SnapshotOutOfOrder,
                "evidence generation is not the next generation");
  }
  out_generation = expected;
  EvidenceSlot& slot = ensure_slot(domain, kind);
  registration->last_sequence = provenance.sequence;
  slot.state.generation = expected;
  slot.state.evidence_id = provenance.evidence_id;
  slot.state.publisher = provenance.publisher;
  slot.state.incarnation = provenance.incarnation;
  slot.state.sequence = provenance.sequence;
  slot.state.observed_tick = observed_tick;
  slot.state.payload_digest = payload_digest;
  slot.state.revalidation_required = false;
  slot.has_content = false;
  slot.capacity.reset();
  slot.reservations.reset();
  slot.admissions.reset();
  ++stats_.evidence_accepted;
  state_dirty_ = true;
  return Status::success();
}

IngestOutcome Governor::ingest_capacity(const CapacitySnapshot& snapshot) {
  CapacitySnapshot copy = snapshot;
  if (copy.provenance.payload_digest.is_zero()) {
    copy.provenance.payload_digest = capacity_snapshot_digest(copy);
  }
  Status status = validate_capacity_snapshot(copy);
  if (!status.ok()) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.evidence_rejected;
    return IngestOutcome{status, 0, false};
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const IngestRollback rollback =
      capture_rollback_locked(copy.domain, EvidenceKind::Capacity, copy.provenance.publisher);
  u64 generation = 0;
  bool duplicate = false;
  status = ingest_locked(EvidenceKind::Capacity, copy.domain, copy.generation.value(), copy.epoch,
                         copy.observed_tick, copy.provenance, copy.provenance.payload_digest, generation,
                         duplicate);
  if (!status.ok()) {
    ++stats_.evidence_rejected;
    return IngestOutcome{status, 0, false};
  }
  if (duplicate) {
    ++stats_.evidence_duplicates;
    return IngestOutcome{Status::success(), generation, true};
  }
  EvidenceSlot& slot = ensure_slot(copy.domain, EvidenceKind::Capacity);
  copy.generation = CapacitySnapshotGeneration(generation);
  copy.provenance.payload_digest = capacity_snapshot_digest(copy);
  slot.capacity = std::make_shared<const CapacitySnapshot>(std::move(copy));
  slot.has_content = true;
  sync_evidence_state_locked();
  const Status save_status = persist_state_locked(true);
  if (!save_status.ok()) {
    restore_rollback_locked(rollback, snapshot.domain, EvidenceKind::Capacity);
    --stats_.evidence_accepted;
    ++stats_.evidence_rejected;
    return IngestOutcome{save_status, 0, false};
  }
  remember_accepted(slot);
  return IngestOutcome{Status::success(), generation, false};
}

IngestOutcome Governor::ingest_reservations(const ReservationSnapshot& snapshot) {
  ReservationSnapshot copy = snapshot;
  if (copy.provenance.payload_digest.is_zero()) {
    copy.provenance.payload_digest = reservation_snapshot_digest(copy);
  }
  Status status = validate_reservation_snapshot(copy);
  if (!status.ok()) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.evidence_rejected;
    return IngestOutcome{status, 0, false};
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const IngestRollback rollback =
      capture_rollback_locked(copy.domain, EvidenceKind::Reservation, copy.provenance.publisher);
  u64 generation = 0;
  bool duplicate = false;
  status = ingest_locked(EvidenceKind::Reservation, copy.domain, copy.generation.value(), copy.epoch,
                         copy.observed_tick, copy.provenance, copy.provenance.payload_digest, generation,
                         duplicate);
  if (!status.ok()) {
    ++stats_.evidence_rejected;
    return IngestOutcome{status, 0, false};
  }
  if (duplicate) {
    ++stats_.evidence_duplicates;
    return IngestOutcome{Status::success(), generation, true};
  }
  EvidenceSlot& slot = ensure_slot(copy.domain, EvidenceKind::Reservation);
  copy.generation = ReservationSnapshotGeneration(generation);
  copy.provenance.payload_digest = reservation_snapshot_digest(copy);
  slot.reservations = std::make_shared<const ReservationSnapshot>(std::move(copy));
  slot.has_content = true;
  sync_evidence_state_locked();
  const Status save_status = persist_state_locked(true);
  if (!save_status.ok()) {
    restore_rollback_locked(rollback, snapshot.domain, EvidenceKind::Reservation);
    --stats_.evidence_accepted;
    ++stats_.evidence_rejected;
    return IngestOutcome{save_status, 0, false};
  }
  remember_accepted(slot);
  return IngestOutcome{Status::success(), generation, false};
}

IngestOutcome Governor::ingest_admissions(const AdmissionSnapshot& snapshot) {
  AdmissionSnapshot copy = snapshot;
  if (copy.provenance.payload_digest.is_zero()) {
    copy.provenance.payload_digest = admission_snapshot_digest(copy);
  }
  Status status = validate_admission_snapshot(copy);
  if (!status.ok()) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.evidence_rejected;
    return IngestOutcome{status, 0, false};
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const IngestRollback rollback =
      capture_rollback_locked(copy.domain, EvidenceKind::Admission, copy.provenance.publisher);
  u64 generation = 0;
  bool duplicate = false;
  status = ingest_locked(EvidenceKind::Admission, copy.domain, copy.generation.value(), copy.epoch,
                         copy.observed_tick, copy.provenance, copy.provenance.payload_digest, generation,
                         duplicate);
  if (!status.ok()) {
    ++stats_.evidence_rejected;
    return IngestOutcome{status, 0, false};
  }
  if (duplicate) {
    ++stats_.evidence_duplicates;
    return IngestOutcome{Status::success(), generation, true};
  }
  EvidenceSlot& slot = ensure_slot(copy.domain, EvidenceKind::Admission);
  copy.generation = AdmissionSnapshotGeneration(generation);
  copy.provenance.payload_digest = admission_snapshot_digest(copy);
  slot.admissions = std::make_shared<const AdmissionSnapshot>(std::move(copy));
  slot.has_content = true;
  sync_evidence_state_locked();
  const Status save_status = persist_state_locked(true);
  if (!save_status.ok()) {
    restore_rollback_locked(rollback, snapshot.domain, EvidenceKind::Admission);
    --stats_.evidence_accepted;
    ++stats_.evidence_rejected;
    return IngestOutcome{save_status, 0, false};
  }
  remember_accepted(slot);
  return IngestOutcome{Status::success(), generation, false};
}

// --------------------------------------------------------------- governance --

Status Governor::append_journal_locked(const AuditRecord& record) {
  Status status = store_.append_audit(record);
  if (status.code == StatusCode::Overflow) {
    status = compact_journal_locked();
    if (!status.ok()) return status;
    status = store_.append_audit(record);
  }
  if (!status.ok()) return status;
  state_.audit.push_back(record);
  if (state_.audit.size() > options_.max_audit_records) {
    const std::size_t excess = state_.audit.size() - options_.max_audit_records;
    state_.audit.erase(state_.audit.begin(), state_.audit.begin() + static_cast<std::ptrdiff_t>(excess));
  }
  ++stats_.journal_appends;
  return Status::success();
}

Status Governor::compact_journal_locked() {
  // Compaction drops journal records the state file may not contain yet: a fence,
  // the decision counter. The state file therefore catches up first.
  Status status = persist_state_locked(true);
  if (!status.ok()) return status;
  const u64 keep = std::min<u64>(options_.journal_compaction_records, options_.max_journal_records);
  status = store_.compact_journal(state_.audit, keep);
  if (!status.ok()) return status;
  if (state_.audit.size() > keep) {
    const std::size_t excess = state_.audit.size() - static_cast<std::size_t>(keep);
    state_.audit.erase(state_.audit.begin(), state_.audit.begin() + static_cast<std::ptrdiff_t>(excess));
  }
  ++stats_.journal_compactions;
  state_dirty_ = true;
  return Status::success();
}

Status Governor::persist_state_locked(bool force) {
  if (!open_) {
    // During open() the durable store is live before the runtime is published.
    if (store_.is_open()) {
      sync_evidence_state_locked();
      state_.tick = clock_.tick();
      state_.revision += 1;
      Status status = store_.save(state_);
      if (status.ok()) {
        decisions_since_save_ = 0;
        state_dirty_ = false;
        ++stats_.state_saves;
      }
      return status;
    }
    return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  }
  if (!force && !state_dirty_) return Status::success();
  if (!force && decisions_since_save_ < options_.save_state_every_decisions) return Status::success();
  sync_evidence_state_locked();
  state_.tick = clock_.tick();
  state_.revision += 1;
  Status status = store_.save(state_);
  if (!status.ok()) return status;
  decisions_since_save_ = 0;
  state_dirty_ = false;
  ++stats_.state_saves;
  return Status::success();
}

Status Governor::evaluate_locked(const EvaluationRequest& request, Decision& out, EvaluationJob* job) {
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  // Work that was accepted before shutdown is drained rather than refused: the
  // accepting_ gate is enforced at the public entry points only.
  if (!request.domain.valid()) {
    return fail(StatusCode::InvalidArgument, ReasonCode::InvalidIdentity, "evaluation domain unset");
  }
  u64 next_decision = 0;
  if (!add_checked(state_.decisions_issued, 1, next_decision)) {
    return fail(StatusCode::Overflow, ReasonCode::ArithmeticOverflow, "decision id overflow");
  }
  u64 tick_value = request.tick;
  if (tick_value < clock_.tick()) tick_value = clock_.tick();

  AuthorityExpectation expectation;
  expectation.epoch = state_.epoch;
  expectation.policy_generation = state_.policy.generation;
  expectation.risk_budget_generation = state_.policy.risk_budget.generation;
  const DomainConfig* domain = index_.domain(request.domain);
  expectation.domain_generation = domain != nullptr ? domain->generation : DomainGeneration(0);
  const EvidenceSlot* capacity_slot = find_slot(request.domain, EvidenceKind::Capacity);
  const EvidenceSlot* reservation_slot = find_slot(request.domain, EvidenceKind::Reservation);
  const EvidenceSlot* admission_slot = find_slot(request.domain, EvidenceKind::Admission);
  expectation.capacity_generation =
      CapacitySnapshotGeneration(capacity_slot != nullptr ? capacity_slot->state.generation : 0);
  expectation.reservation_generation =
      ReservationSnapshotGeneration(reservation_slot != nullptr ? reservation_slot->state.generation : 0);
  expectation.admission_generation =
      AdmissionSnapshotGeneration(admission_slot != nullptr ? admission_slot->state.generation : 0);

  // Evidence that requires revalidation (its publisher incarnation was replaced)
  // supports no new decision until it is published again.
  const auto live = [](const EvidenceSlot* slot) {
    return slot != nullptr && slot->has_content && !slot->state.revalidation_required;
  };
  DomainEvidence evidence;
  if (live(capacity_slot)) evidence.capacity = capacity_slot->capacity.get();
  if (live(reservation_slot)) evidence.reservations = reservation_slot->reservations.get();
  if (live(admission_slot)) evidence.admissions = admission_slot->admissions.get();

  EvaluationResult result;
  if (domain == nullptr) {
    result.outcome = Outcome::Unknown;
    result.reason = ReasonCode::DomainNotInPolicy;
    result.detail = "the policy does not cover this domain";
    result.accounting.domain = request.domain;
    result.accounting.binding_constraint = Constraint::DomainNotCovered;
    result.authority.domain = request.domain;
    result.authority.policy = state_.policy.id;
    result.authority.policy_generation = state_.policy.generation;
    result.authority.epoch = state_.epoch;
    result.authority.risk_budget = state_.policy.risk_budget.id;
    result.authority.risk_budget_generation = state_.policy.risk_budget.generation;
    result.authority.capacity_generation = expectation.capacity_generation;
    result.authority.reservation_generation = expectation.reservation_generation;
    result.authority.admission_generation = expectation.admission_generation;
    result.intents.push_back(CorrectiveIntent{CorrectiveKind::RevalidateEvidence, CorrectiveTarget::Domain,
                                              request.domain, ResourceId{}, PoolId{}, ServiceClassId{}, 0,
                                              ReasonCode::DomainNotInPolicy,
                                              "the domain is not covered by policy; no authority exists"});
    finalize_evaluation_result(result);
  } else {
    result = evaluate_domain(state_.policy, index_, *domain, expectation, evidence, tick_value);
  }

  DomainRuntimeState* previous = find_domain_state_locked(request.domain);
  DomainRuntimeState working;
  if (previous != nullptr) {
    working = *previous;
  } else {
    working.domain = request.domain;
  }

  const HysteresisPolicy& hysteresis = state_.policy.hysteresis;
  // The journal holds the announced outcome, so a domain rebuilt from it shows an
  // AT_LIMIT that still awaits its confirmations as WITHIN_POLICY.
  if (working.sticky_outcome == Outcome::WithinPolicy && working.last_raw_outcome == Outcome::AtLimit) {
    working.sticky_outcome = Outcome::AtLimit;
  }
  Outcome effective = result.outcome;
  const u32 raw_severity = outcome_severity(result.outcome);
  const u32 sticky_severity = outcome_severity(working.sticky_outcome);
  // Lower severity is a relaxation. REDUCTION_REQUIRED is one after an outcome that
  // fenced the domain; after STALE or UNKNOWN it is the first restriction that is
  // known again and takes effect at once.
  const bool relaxation =
      raw_severity < sticky_severity &&
      (raw_severity < 2 ||
       (result.outcome == Outcome::ReductionRequired && fence_worthy(working.sticky_outcome)));
  if (relaxation) {
    // Only an unbroken run of the same outcome confirms it: neither the count of
    // AT_LIMIT announcements nor the confirmations of another outcome carry over.
    if (working.last_raw_outcome != result.outcome) working.confirmations = 0;
    const u64 used = std::min<u64>(result.accounting.used_ppm_of_ceiling, kPpmScale);
    // AT_LIMIT has no slack by definition. After STALE or UNKNOWN it grants nothing
    // and only states what is known again, so no slack is demanded there.
    const bool regained = result.outcome == Outcome::AtLimit && !fence_worthy(working.sticky_outcome) &&
                          !outcome_is_authoritative(working.sticky_outcome);
    const bool margin_ok = regained || used + hysteresis.deescalation_margin_ppm <= kPpmScale;
    const bool cooldown_ok = tick_value >= working.last_escalation_tick &&
                             tick_value - working.last_escalation_tick >= hysteresis.cooldown_ticks;
    effective = working.sticky_outcome;
    if (!margin_ok || !cooldown_ok) {
      working.confirmations = 0;
    } else {
      working.confirmations += 1;
      if (working.confirmations >= hysteresis.deescalation_confirmations) {
        working.sticky_outcome = result.outcome;
        // An AT_LIMIT that was confirmed here needs no second confirmation.
        working.confirmations = result.outcome == Outcome::AtLimit
                                    ? static_cast<u32>(hysteresis.escalation_confirmations)
                                    : 0;
        effective = result.outcome;
      }
    }
  } else {
    // Restriction is never delayed by hysteresis. The cooldown counts from here
    // when the severity rises and when the domain becomes fenced.
    if (raw_severity > sticky_severity ||
        (fence_worthy(result.outcome) && !fence_worthy(working.sticky_outcome))) {
      working.last_escalation_tick = tick_value;
    }
    if (result.outcome == Outcome::AtLimit) {
      if (working.sticky_outcome != Outcome::AtLimit) {
        working.sticky_outcome = Outcome::AtLimit;
        working.confirmations = 0;
      } else if (working.last_raw_outcome != Outcome::AtLimit) {
        // It stayed announced while a relaxation was being confirmed.
        working.confirmations = static_cast<u32>(hysteresis.escalation_confirmations);
      }
      if (working.confirmations != std::numeric_limits<u32>::max()) working.confirmations += 1;
      effective = working.confirmations >= hysteresis.escalation_confirmations ? Outcome::AtLimit
                                                                              : Outcome::WithinPolicy;
    } else {
      working.sticky_outcome = result.outcome;
      working.confirmations = 0;
    }
  }
  working.last_raw_outcome = result.outcome;
  if (domain != nullptr) working.generation = domain->generation;

  Decision decision;
  decision.id = DecisionId(next_decision);
  decision.evaluation = result;
  decision.raw_outcome = result.outcome;
  decision.effective_outcome = effective;
  decision.new_oversubscription_authorized =
      effective == Outcome::WithinPolicy && result.new_oversubscription_authorized;
  decision.authorized_increment_units =
      decision.new_oversubscription_authorized ? result.authorized_increment_units : 0;
  // A fence is raised by an outcome that requires fencing and is only cleared by
  // an authoritative result: a fence raised by an epoch advance or a policy
  // change survives every non-authoritative evaluation.
  decision.fenced = fence_worthy(effective) ||
                    (working.fenced && !outcome_is_authoritative(effective));
  decision.confirmations = working.confirmations;
  decision.issued_tick = tick_value;
  decision.incarnation = state_.incarnation;
  decision.epoch = state_.epoch;
  decision.decision_digest = decision_digest(decision);

  AuditRecord record;
  record.id = AuditRecordId(decision.id.value());
  record.tick = tick_value;
  record.wall_millis = wall_clock_millis();
  record.incarnation = state_.incarnation;
  record.epoch = state_.epoch;
  record.domain = request.domain;
  record.domain_generation = expectation.domain_generation;
  record.policy_generation = state_.policy.generation;
  record.raw_outcome = result.outcome;
  record.effective_outcome = effective;
  record.reason = result.reason;
  record.binding_constraint = result.accounting.binding_constraint;
  record.decision = decision.id;
  record.decision_digest = decision.decision_digest;
  record.input_digest = result.authority.input_digest;
  record.authorized = decision.new_oversubscription_authorized;
  record.authorized_increment = decision.authorized_increment_units;
  record.fenced = decision.fenced;
  record.confirmations = working.confirmations;
  record.last_escalation_tick = working.last_escalation_tick;
  record.ceiling_total = result.accounting.ceiling_total;
  record.committed_total = result.accounting.committed_total;
  record.overage = result.accounting.overage;
  record.summary = std::string(to_string(result.outcome));
  if (result.reason != ReasonCode::None) {
    record.summary += ":";
    record.summary += to_string(result.reason);
  }
  if (record.summary.size() > kMaxAuditSummary) record.summary.resize(kMaxAuditSummary);

  // Every precondition that could reject the decision is checked before the
  // durable boundary, so a durable audit record always has matching state.
  if (previous == nullptr && domain != nullptr && state_.domains.size() >= kMaxDomainsState) {
    return fail(StatusCode::OutOfRange, ReasonCode::LimitExceeded, "domain runtime table is full");
  }
  Status status;
  if (decisions_since_save_ != 0 && decisions_since_save_ >= options_.save_state_every_decisions) {
    // An earlier save failed. The state file may only lag by the configured number
    // of decisions, so it catches up before a further one is made.
    status = persist_state_locked(true);
    if (!status.ok()) return status;
  }

  // The completion boundary: from here on the job can no longer be cancelled, so
  // a cancellation that was confirmed never meets a decision.
  if (job != nullptr && !job->begin_commit()) {
    ++stats_.cancellations;
    return fail(StatusCode::Cancelled, ReasonCode::DecisionCancelled,
                "evaluation was cancelled before its authoritative completion boundary");
  }

  // Durable first: the decision is acknowledged only after its audit record is
  // durable on stable storage. Nothing below runs if the append fails.
  status = append_journal_locked(record);
  if (!status.ok()) return status;

  ++stats_.evaluations;
  working.fenced = decision.fenced;
  working.fence_reason = decision.fenced ? result.reason : ReasonCode::None;
  working.fence_epoch = decision.fenced ? state_.epoch : FabricEpoch(0);
  working.last_decision = decision.id;
  working.last_decision_digest = decision.decision_digest;
  if (previous != nullptr) {
    *previous = working;
  } else if (domain != nullptr) {
    // A domain the policy never covered holds no runtime state: requests for
    // foreign domains cannot fill the table.
    state_.domains.push_back(working);
  }
  if (domain != nullptr) issued_authority_[request.domain.value()] = decision.evaluation.authority;
  clock_.observe(tick_value);
  state_.decisions_issued = decision.id.value();
  state_.tick = tick_value;
  ++stats_.decisions;
  ++decisions_since_save_;
  state_dirty_ = true;
  // The decision is durable in the journal and in force. If the state file cannot
  // be replaced now, that is no refusal: the save is repeated before the next
  // decision, which is refused if it fails again.
  (void)persist_state_locked(false);
  out = std::move(decision);
  return Status::success();
}

Status Governor::evaluate(const EvaluationRequest& request, Decision& out) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!accepting_) return fail(StatusCode::ShuttingDown, ReasonCode::ShuttingDown, "runtime is shutting down");
  return evaluate_locked(request, out, nullptr);
}

Status Governor::submit(const EvaluationRequest& request, std::shared_ptr<EvaluationJob>& out) {
  auto job = std::make_shared<EvaluationJob>();
  u32 worker_threads = 0;
  u32 max_pending_jobs = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
    if (!accepting_) return fail(StatusCode::ShuttingDown, ReasonCode::ShuttingDown, "runtime is shutting down");
    worker_threads = options_.worker_threads;
    max_pending_jobs = options_.max_pending_jobs;
  }
  if (worker_threads == 0) {
    Decision decision;
    Status status = evaluate(request, decision);
    job->finish(status, decision);
    out = std::move(job);
    return Status::success();
  }
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (shutting_down_) {
      return fail(StatusCode::ShuttingDown, ReasonCode::ShuttingDown, "runtime is shutting down");
    }
    if (queue_.size() >= max_pending_jobs) {
      return fail(StatusCode::QueueFull, ReasonCode::QueueLimitExceeded, "pending job queue is full");
    }
    queue_.push_back(PendingJob{job, request});
  }
  queue_cv_.notify_one();
  out = std::move(job);
  return Status::success();
}

void Governor::worker_loop() {
  for (;;) {
    PendingJob pending;
    {
      std::unique_lock<std::mutex> lock(queue_mutex_);
      queue_cv_.wait(lock, [this] { return !queue_.empty() || shutting_down_; });
      if (queue_.empty()) {
        if (shutting_down_) return;
        continue;
      }
      pending = std::move(queue_.front());
      queue_.pop_front();
    }
    if (!pending.job) continue;
    if (pending.job->cancelled()) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.cancellations;
      }
      pending.job->finish(
          fail(StatusCode::Cancelled, ReasonCode::DecisionCancelled, "job was cancelled before it started"),
          Decision{});
      continue;
    }
    Decision decision;
    Status status;
    try {
      std::lock_guard<std::mutex> lock(mutex_);
      status = evaluate_locked(pending.request, decision, pending.job.get());
    } catch (const std::exception& error) {
      status = fail(StatusCode::InternalError, ReasonCode::Internal,
                    std::string("evaluation failed: ") + error.what());
    } catch (...) {
      status = fail(StatusCode::InternalError, ReasonCode::Internal, "evaluation failed");
    }
    if (status.ok()) {
      pending.job->finish(status, decision);
    } else {
      pending.job->finish(status, Decision{});
    }
  }
}

Status Governor::revalidate(const Decision& decision, RevalidationReport& report) {
  report = RevalidationReport{};
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  ++stats_.revalidations;
  auto invalid = [&](ReasonCode reason, std::string detail) {
    report.valid = false;
    report.reason = reason;
    report.detail = std::move(detail);
    ++stats_.revalidations_failed;
    return Status::success();
  };
  const AuthorityVector& authority = decision.evaluation.authority;
  if (!authority.complete() || !decision.evaluation.authority_valid) {
    return invalid(ReasonCode::DecisionNotAuthoritative, "the decision never carried authority");
  }
  if (decision.incarnation != state_.incarnation) {
    return invalid(ReasonCode::DecisionStale, "the runtime was restarted; live authority is not restored");
  }
  if (decision.epoch.value() != state_.epoch.value()) {
    return invalid(ReasonCode::DecisionEpochMismatch, "the fabric epoch advanced");
  }
  if (authority.policy_generation.value() != state_.policy.generation.value()) {
    return invalid(ReasonCode::DecisionGenerationMismatch, "the policy generation changed");
  }
  if (authority.risk_budget_generation.value() != state_.policy.risk_budget.generation.value()) {
    return invalid(ReasonCode::DecisionGenerationMismatch, "the risk budget generation changed");
  }
  const DomainConfig* domain = index_.domain(authority.domain);
  if (domain == nullptr) {
    return invalid(ReasonCode::DecisionGenerationMismatch, "the domain is no longer covered by the policy");
  }
  if (authority.domain_generation.value() != domain->generation.value()) {
    return invalid(ReasonCode::DecisionGenerationMismatch, "the domain configuration generation changed");
  }
  const DomainRuntimeState* runtime = nullptr;
  for (const auto& entry : state_.domains) {
    if (entry.domain == authority.domain) {
      runtime = &entry;
      break;
    }
  }
  if (runtime != nullptr && runtime->fenced) {
    return invalid(ReasonCode::DecisionAlreadyFenced, "the domain is fenced");
  }
  if (runtime != nullptr && runtime->last_decision.valid() && runtime->last_decision != decision.id) {
    return invalid(ReasonCode::DecisionSuperseded, "a newer decision supersedes this one");
  }
  struct SlotCheck {
    EvidenceKind kind;
    u64 generation;
    u64 max_age_ticks;
    const char* what;
  };
  const SlotCheck checks[3] = {{EvidenceKind::Capacity, authority.capacity_generation.value(),
                                state_.policy.max_capacity_age_ticks, "capacity"},
                               {EvidenceKind::Reservation, authority.reservation_generation.value(),
                                state_.policy.max_reservation_age_ticks, "reservation"},
                               {EvidenceKind::Admission, authority.admission_generation.value(),
                                state_.policy.max_admission_age_ticks, "admission"}};
  for (const SlotCheck& check : checks) {
    const EvidenceSlot* slot = nullptr;
    const auto it = slot_index_.find(slot_key(authority.domain, check.kind));
    if (it != slot_index_.end()) slot = &slots_[it->second];
    if (slot == nullptr || !slot->has_content || slot->state.revalidation_required ||
        slot->state.generation != check.generation) {
      return invalid(ReasonCode::DecisionStale,
                     std::string("the ") + check.what +
                         " evidence that justified the decision is no longer authoritative");
    }
    if (clock_.tick() > slot->state.observed_tick &&
        clock_.tick() - slot->state.observed_tick > check.max_age_ticks) {
      return invalid(ReasonCode::DecisionStale,
                     std::string("the ") + check.what +
                         " evidence that justified the decision has outlived its freshness budget");
    }
  }
  // The rest of the vector (policy, risk budget, epoch, the fold over the member
  // resources, the evidence digest) must be what this runtime issued.
  const auto issued = issued_authority_.find(authority.domain.value());
  if (runtime == nullptr || issued == issued_authority_.end() || runtime->last_decision != decision.id ||
      runtime->last_decision_digest != decision.decision_digest ||
      issued->second.policy != authority.policy || issued->second.risk_budget != authority.risk_budget ||
      issued->second.epoch != authority.epoch ||
      issued->second.resource_set_fold != authority.resource_set_fold ||
      issued->second.input_digest != authority.input_digest) {
    return invalid(ReasonCode::DecisionStale, "the decision is not the one this runtime issued");
  }
  report.valid = true;
  report.reason = ReasonCode::None;
  report.detail = "decision is still bound to the current authority";
  return Status::success();
}

std::string explain_decision(const Decision& decision, const ExplainOptions& options) {
  PolicyLimits limits;
  limits.max_explanation_lines = kHardMaxExplanationLines;
  limits.max_explanation_bytes = kHardMaxExplanationBytes;
  return bounded_explanation(limits, decision, options);
}

Status Governor::explain(const Decision& decision, const ExplainOptions& options, std::string& out) const {
  std::lock_guard<std::mutex> lock(mutex_);
  out = bounded_explanation(state_.policy.limits, decision, options);
  return Status::success();
}

Status Governor::history(std::vector<AuditRecord>& out, std::size_t limit) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  out.clear();
  const std::size_t count = std::min(limit, state_.audit.size());
  out.reserve(count);
  for (std::size_t i = state_.audit.size() - count; i < state_.audit.size(); ++i) {
    out.push_back(state_.audit[i]);
  }
  return Status::success();
}

Status Governor::evidence_generations(OversubscriptionDomainId domain, u64& capacity_generation,
                                      u64& reservation_generation, u64& admission_generation) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  capacity_generation = 0;
  reservation_generation = 0;
  admission_generation = 0;
  const auto read = [&](EvidenceKind kind) -> u64 {
    const auto it = slot_index_.find(slot_key(domain, kind));
    if (it == slot_index_.end()) return 0;
    return slots_[it->second].state.generation;
  };
  capacity_generation = read(EvidenceKind::Capacity);
  reservation_generation = read(EvidenceKind::Reservation);
  admission_generation = read(EvidenceKind::Admission);
  return Status::success();
}

Status Governor::publisher_sequence(PublisherId publisher, u64& sequence) const {
  std::lock_guard<std::mutex> lock(mutex_);
  sequence = 0;
  for (const auto& registration : state_.publishers) {
    if (registration.publisher == publisher) {
      sequence = registration.last_sequence;
      return Status::success();
    }
  }
  return fail(StatusCode::NotFound, ReasonCode::PublisherNotRegistered, "publisher is not registered");
}

Status Governor::domain_state(OversubscriptionDomainId domain, DomainRuntimeState& out) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!open_) return fail(StatusCode::InvalidArgument, ReasonCode::PersistenceNotInitialized, "not open");
  for (const auto& entry : state_.domains) {
    if (entry.domain == domain) {
      out = entry;
      return Status::success();
    }
  }
  return fail(StatusCode::NotFound, ReasonCode::DomainNotInPolicy, "no runtime state for the domain");
}

GovernorStats Governor::stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_;
}

}  // namespace oversub
